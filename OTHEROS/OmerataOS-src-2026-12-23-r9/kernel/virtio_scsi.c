/* virtio-scsi legacy PCI driver.
 *
 * QEMU's default virtio-scsi-pci is a transitional device (1af4:1004) with
 * BAR0 as the legacy I/O window.  One request virtqueue is enough for a
 * single LUN: every command is a three descriptor chain
 *   request header -> data buffer (optional) -> response
 * and READ(10)/WRITE(10) are issued one sector at a time.
 */
#include "kstd.h"
#include "blk.h"
#include "virtio_scsi.h"
#include "layout.h"

#define VIO_DEV_FEAT    0x00
#define VIO_GUEST_FEAT  0x04
#define VIO_QUEUE_PFN   0x08
#define VIO_QUEUE_SIZE  0x0C
#define VIO_QUEUE_SEL   0x0E
#define VIO_QUEUE_NOTIFY 0x10
#define VIO_STATUS      0x12

#define ST_ACK       1
#define ST_DRIVER    2
#define ST_DRIVER_OK 4
#define ST_FEAT_OK   8

#define QSIZE 256

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) vq_desc_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[QSIZE];
} __attribute__((packed)) vq_avail_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) vq_used_ent_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    vq_used_ent_t ring[QSIZE];
} __attribute__((packed)) vq_used_t;

typedef struct {
    uint8_t  lun[8];
    uint64_t tag;
    uint8_t  task_attr;
    uint8_t  prio;
    uint8_t  crn;
    uint8_t  cdb[32];
} __attribute__((packed)) vscsi_req_t;

typedef struct {
    uint32_t sense_len;
    uint32_t residual;
    uint16_t status_qualifier;
    uint8_t  status;
    uint8_t  response;
    uint8_t  sense[96];
} __attribute__((packed)) vscsi_resp_t;

/* Keep all rings and I/O buffers in the reserved 64 KiB virtio-scsi arena
   (0x640000..0x650000), clear of the kernel image, stacks and heap. */
#define VSCSI_ARENA  KERNEL_VSCSI_ARENA
#define VSCSI_REQ_A  KERNEL_VSCSI_REQ
#define VSCSI_RESP_A KERNEL_VSCSI_RESP
#define VSCSI_DATA_A KERNEL_VSCSI_DATA

static uint32_t *const arena = (uint32_t *)VSCSI_ARENA;
static vq_desc_t *const descs = (vq_desc_t *)VSCSI_ARENA;
static vscsi_req_t *const req = (vscsi_req_t *)VSCSI_REQ_A;
static vscsi_resp_t *const resp = (vscsi_resp_t *)VSCSI_RESP_A;
static uint8_t *const data = (uint8_t *)VSCSI_DATA_A;

static uint16_t io_base;
static int ready;
static uint32_t capacity;
static uint16_t qsz = QSIZE;
static uint16_t avail_idx, last_used;
static uint64_t next_tag = 1;
static volatile uint32_t lock;

static uint32_t pci_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
           ((uint32_t)func << 8) | (off & 0xFC);
}

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    outl(0xCF8, pci_addr(bus, slot, func, off));
    return inl(0xCFC);
}

static uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return (uint16_t)((pci_read32(bus, slot, func, off & 0xFC) >> ((off & 2) * 8)) & 0xFFFF);
}

static void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint16_t v)
{
    outl(0xCF8, pci_addr(bus, slot, func, off & 0xFC));
    outl(0xCFC, ((uint32_t)v) << ((off & 2) * 8));
}

static int find_scsi(uint8_t *bus, uint8_t *slot)
{
    for (int b = 0; b < 256; b++) {
        for (int s = 0; s < 32; s++) {
            uint32_t id = pci_read32((uint8_t)b, (uint8_t)s, 0, 0);
            uint16_t vendor = (uint16_t)(id & 0xFFFF);
            uint16_t dev = (uint16_t)(id >> 16);
            if (vendor == 0x1AF4 && dev == 0x1004) {
                *bus = (uint8_t)b; *slot = (uint8_t)s;
                return 1;
            }
        }
    }
    return 0;
}

static void lock_acquire(void)
{
    while (__sync_lock_test_and_set(&lock, 1))
        while (lock) __asm__ volatile ("pause");
}

static void lock_release(void)
{
    __sync_lock_release(&lock);
}

static uint8_t *avail_at(void) { return (uint8_t *)arena + (uint32_t)qsz * 16; }
static uint8_t *used_at(void)
{
    uint32_t off = ((uint32_t)qsz * 16 + sizeof(vq_avail_t) + 4095) & ~4095u;
    return (uint8_t *)arena + off;
}

static int submit(const uint8_t *cdb, void *buf, uint32_t bytes, int write)
{
    if (!ready) return -1;
    lock_acquire();
    vq_avail_t *av = (vq_avail_t *)avail_at();
    vq_used_t *us = (vq_used_t *)used_at();

    memset(req, 0, sizeof(*req));
    req->lun[0] = 1;            /* flat LUN space, target in lun[1] */
    req->tag = next_tag++;
    memcpy(req->cdb, cdb, 32);
    memset(resp, 0, sizeof(*resp));

    int n = 0;
    descs[n].addr = (uint64_t)(uint32_t)req;
    descs[n].len = 64;                  /* QEMU reads the full fixed header */
    descs[n].flags = 1;                 /* NEXT */
    descs[n].next = (uint16_t)(n + 1);
    n++;

    /* virtio-scsi order: request, data-out (writes), response, data-in.
       QEMU treats the first device-writeable descriptor as the response,
       so for a read the response must come before the data buffer. */
    if (write && buf && bytes) {
        descs[n].addr = (uint64_t)(uint32_t)buf;
        descs[n].len = bytes;
        descs[n].flags = 1;             /* device reads this buffer */
        descs[n].next = (uint16_t)(n + 1);
        n++;
        descs[n].addr = (uint64_t)(uint32_t)resp;
        descs[n].len = 108;
        descs[n].flags = 2;             /* last, device writes response */
        descs[n].next = 0;
        n++;
    } else if (buf && bytes) {
        descs[n].addr = (uint64_t)(uint32_t)resp;
        descs[n].len = 108;
        descs[n].flags = 1 | 2;         /* NEXT, device writes response */
        descs[n].next = (uint16_t)(n + 1);
        n++;
        descs[n].addr = (uint64_t)(uint32_t)buf;
        descs[n].len = bytes;
        descs[n].flags = 2;             /* device writes data */
        descs[n].next = 0;
        n++;
    } else {
        descs[n].addr = (uint64_t)(uint32_t)resp;
        descs[n].len = 108;
        descs[n].flags = 2;
        descs[n].next = 0;
        n++;
    }

    av->ring[av->idx % qsz] = 0;
    __asm__ volatile ("mfence" ::: "memory");
    av->idx++;
    __asm__ volatile ("mfence" ::: "memory");
    outw(io_base + VIO_QUEUE_NOTIFY, 2);

    for (uint32_t spin = 0; spin < 20000000u; spin++) {
        __asm__ volatile ("pause");
        if (us->idx != last_used) {
            last_used = us->idx;
            int rc = 0;
            if (resp->response != 0 || resp->status != 0) {
                klog("scsi: cdb=%x resp=%u status=%u sense=%u key=%u asc=%x ascq=%x",
                     (unsigned)cdb[0], (unsigned)resp->response,
                     (unsigned)resp->status, (unsigned)resp->sense_len,
                     (unsigned)(resp->sense[2] & 0xF), (unsigned)resp->sense[12],
                     (unsigned)resp->sense[13]);
                rc = -1;
            }
            lock_release();
            return rc;
        }
    }
    klog("scsi: timeout cdb=%x", (unsigned)cdb[0]);
    lock_release();
    return -2;
}

int virtio_scsi_init(void)
{
    uint8_t bus = 0, slot = 0;
    if (!find_scsi(&bus, &slot)) {
        klog("virtio: no scsi device");
        return -1;
    }
    klog("scsi: pci %x:%x", (unsigned)bus, (unsigned)slot);

    uint32_t bar0 = pci_read32(bus, slot, 0, 0x10);
    klog("scsi: bar0=%x", (unsigned)bar0);
    if (!(bar0 & 1)) { klog("scsi: bar0 not io"); return -1; }
    io_base = (uint16_t)(bar0 & 0xFFFE);
    klog("scsi: io=%x", (unsigned)io_base);

    uint16_t cmd = pci_read16(bus, slot, 0, 0x04);
    pci_write16(bus, slot, 0, 0x04, (uint16_t)(cmd | 0x0005));

    outb(io_base + VIO_STATUS, 0);
    while (inb(io_base + VIO_STATUS) != 0) ;
    outb(io_base + VIO_STATUS, ST_ACK | ST_DRIVER);
    outl(io_base + VIO_GUEST_FEAT, 0);

    outw(io_base + VIO_QUEUE_SEL, 2);   /* virtio-scsi request queue is #2 */
    uint16_t dev_qsz = inw(io_base + VIO_QUEUE_SIZE);
    klog("scsi: qsz=%u", (unsigned)dev_qsz);
    if (!dev_qsz || dev_qsz > QSIZE) return -1;
    qsz = dev_qsz;

    memset(arena, 0, 0x10000);
    memset(avail_at(), 0, sizeof(vq_avail_t));
    memset(used_at(), 0, sizeof(vq_used_t));
    outl(io_base + VIO_QUEUE_PFN, VSCSI_ARENA >> 12);
    /* The device refuses to parse a CDB until the driver advertises the
       command and sense sizes in its config window (legacy offset 0x14 +
       0x14 / 0x18).  Leaving them zero makes every command look like a
       zero-length TEST UNIT READY. */
    outl(io_base + 0x28, 96);
    outl(io_base + 0x2C, 32);
    outb(io_base + VIO_STATUS, ST_ACK | ST_DRIVER | ST_FEAT_OK | ST_DRIVER_OK);

    ready = 1;
    avail_idx = 0;
    last_used = 0;
    next_tag = 1;

    /* Clear the power-on UNIT ATTENTION before asking for geometry. */
    uint8_t tur[32];
    memset(tur, 0, sizeof(tur));
    submit(tur, 0, 0, 0);
    submit(tur, 0, 0, 0);

    /* READ CAPACITY(10) */
    uint8_t cdb[32];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x25;
    cdb[7] = 0;
    cdb[8] = 0;
    memset(data, 0, 8);
    int crc = submit(cdb, data, 8, 0);
    if (crc != 0) {
        klog("scsi: read capacity failed");
        ready = 0;
        return -1;
    }
    uint32_t last_lba = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                        ((uint32_t)data[2] << 8) | data[3];
    uint32_t bsize = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) |
                     ((uint32_t)data[6] << 8) | data[7];
    if (bsize != 512) {
        klog("scsi: block size %u not supported", (unsigned)bsize);
        ready = 0;
        return -1;
    }
    capacity = last_lba + 1;
    klog("scsi: virtio-scsi capacity=%u sectors", (unsigned)capacity);
    return 0;
}

static int one_sector(uint32_t lba, void *buf, int write)
{
    uint8_t cdb[32];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = write ? 0x2A : 0x28;               /* WRITE(10) / READ(10) */
    cdb[2] = (uint8_t)(lba >> 24);
    cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);
    cdb[5] = (uint8_t)lba;
    cdb[7] = 0;
    cdb[8] = 1;
    return submit(cdb, buf, 512, write);
}

int virtio_scsi_read(uint32_t lba, uint32_t count, void *buf)
{
    uint8_t *p = (uint8_t *)buf;
    for (uint32_t i = 0; i < count; i++) {
        memset(data, 0, 512);
        if (one_sector(lba + i, data, 0)) return -1;
        memcpy(p, data, 512);
        p += 512;
    }
    return 0;
}

int virtio_scsi_write(uint32_t lba, uint32_t count, const void *buf)
{
    const uint8_t *p = (const uint8_t *)buf;
    for (uint32_t i = 0; i < count; i++) {
        memcpy(data, p, 512);
        if (one_sector(lba + i, data, 1)) return -1;
        p += 512;
    }
    return 0;
}

int virtio_scsi_flush(void)
{
    uint8_t cdb[32];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x35;                  /* SYNCHRONIZE CACHE(10), all LBAs */
    return submit(cdb, 0, 0, 0);
}

uint32_t virtio_scsi_capacity(void) { return capacity; }
