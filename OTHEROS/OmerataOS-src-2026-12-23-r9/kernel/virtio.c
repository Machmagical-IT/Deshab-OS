#include "kstd.h"
#include "blk.h"
#include "gfx.h"
#include "layout.h"

/* ----------------------------------------------------------- PCI access */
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
    uint32_t v = pci_read32(bus, slot, func, off & 0xFC);
    return (uint16_t)((v >> ((off & 2) * 8)) & 0xFFFF);
}

static void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint16_t v)
{
    outl(0xCF8, pci_addr(bus, slot, func, off & 0xFC));
    outl(0xCFC, ((uint32_t)v) << ((off & 2) * 8));
}

static void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v)
{
    outl(0xCF8, pci_addr(bus, slot, func, off & 0xFC));
    outl(0xCFC, v);
}

/* ------------------------------------------------------ legacy virtio io */
#define VIO_DEV_FEAT   0x00
#define VIO_GUEST_FEAT 0x04
#define VIO_QUEUE_PFN  0x08
#define VIO_QUEUE_SIZE 0x0C
#define VIO_QUEUE_SEL  0x0E
#define VIO_QUEUE_NOTIFY 0x10
#define VIO_STATUS     0x12
#define VIO_ISR        0x13

#define ST_ACK      1
#define ST_DRIVER   2
#define ST_DRIVER_OK 4
#define ST_FEAT_OK  8

#define QSIZE 256

/* the virtio descriptor is 16 bytes: 64-bit address, 32-bit length,
   flags and next. A 32-bit address field shifts every entry and makes
   QEMU reject the whole ring as a bogus descriptor. */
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
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed)) vblk_hdr_t;

static uint16_t io_base;
static int ready;
static uint32_t capacity;      /* in 512 byte sectors */

/* Keep both the rings and the DMA bounce buffer at fixed physical addresses
   in the reserved virtio window, above the 1 MiB bss and below the heap. */
#define VQ_ARENA_ADDR KERNEL_VQ_ARENA
#define VQ_IO_ADDR    KERNEL_VQ_IO

static uint32_t *const vq_arena = (uint32_t *)VQ_ARENA_ADDR;
static uint8_t  *const vblk_buf = (uint8_t *)VQ_IO_ADDR;
static uint8_t  *const vblk_status = (uint8_t *)(VQ_IO_ADDR + 32);
static vblk_hdr_t *const vblk_hdr = (vblk_hdr_t *)(VQ_IO_ADDR + 16);
static uint16_t vq_avail_idx, vq_last_used;
static uint16_t vq_qsz = QSIZE;

static vq_desc_t *const descs = (vq_desc_t *)VQ_ARENA_ADDR;

static int find_device(uint8_t *bus, uint8_t *slot)
{
    for (int b = 0; b < 256; b++) {
        for (int s = 0; s < 32; s++) {
            uint32_t id = pci_read32((uint8_t)b, (uint8_t)s, 0, 0);
            uint16_t vendor = (uint16_t)(id & 0xFFFF);
            uint16_t dev = (uint16_t)(id >> 16);
            if (vendor == 0xFFFF) continue;
            if (vendor == 0x1AF4 && (dev == 0x1001 || dev == 0x1042) &&
                dev != 0x1004) {
                *bus = (uint8_t)b; *slot = (uint8_t)s;
                return dev;
            }
        }
    }
    return 0;
}

int virtio_blk_init(void)
{
    uint8_t bus = 0, slot = 0;
    int dev = find_device(&bus, &slot);
    if (dev == 0) klog("virtio: no blk device");
    if (!dev) return -1;

    /* BAR0 is the legacy I/O window for transitional devices */
    uint32_t bar0 = pci_read32(bus, slot, 0, 0x10);
    if (!(bar0 & 1)) return -1;
    io_base = (uint16_t)(bar0 & 0xFFFE);

    /* enable bus master + io space */
    uint16_t cmd = pci_read16(bus, slot, 0, 0x04);
    pci_write16(bus, slot, 0, 0x04, (uint16_t)(cmd | 0x0005));

    outb(io_base + VIO_STATUS, 0);
    while (inb(io_base + VIO_STATUS) != 0) ;
    outb(io_base + VIO_STATUS, ST_ACK | ST_DRIVER);

    /* negotiate no optional features: simplest, most compatible */
    outl(io_base + VIO_GUEST_FEAT, 0);

    outw(io_base + VIO_QUEUE_SEL, 0);
    uint16_t qsz = inw(io_base + VIO_QUEUE_SIZE);
    if (!qsz || qsz > QSIZE) return -1;
    vq_qsz = qsz;

    memset(vq_arena, 0, sizeof(vq_arena));
    /* avail ring sits right after the descriptor table */
    vq_desc_t *d = descs; (void)d;
    uint32_t descs_bytes = qsz * 16;
    vq_avail_t *avail = (vq_avail_t *)((uint8_t *)vq_arena + descs_bytes);
    /* used ring must be 4 KiB aligned relative to the queue base: keep it in
       the second page of the arena */
    uint32_t used_off = (descs_bytes + sizeof(vq_avail_t) + 4095) & ~4095u;
    vq_used_t *used = (vq_used_t *)((uint8_t *)vq_arena + used_off);

    memset(avail, 0, sizeof(vq_avail_t));
    memset(used, 0, sizeof(vq_used_t));
    (void)used;

    outl(io_base + VIO_QUEUE_PFN, (uint32_t)vq_arena >> 12);

    outb(io_base + VIO_STATUS, ST_ACK | ST_DRIVER | ST_FEAT_OK | ST_DRIVER_OK);

    /* capacity lives in the device config window: two 32-bit halves */
    uint32_t lo = inl(io_base + 0x14);
    uint32_t hi = inl(io_base + 0x18);
    capacity = lo;
    if (hi) capacity = 0xFFFFFFFFu;

    ready = 1;
    return 0;
}

static uint32_t used_ptr(void)
{
    uint32_t descs_bytes = (uint32_t)vq_qsz * 16;
    uint32_t used_off = (descs_bytes + sizeof(vq_avail_t) + 4095) & ~4095u;
    return (uint32_t)((uint8_t *)vq_arena + used_off);
}

/* The diskio worker thread, the shell and the GUI all issue requests, so a
   single outstanding request must be serialised or the shared descriptor
   table gets torn between CPUs. */
static volatile uint32_t vq_lock;

static void vq_acquire(void)
{
    while (__sync_lock_test_and_set(&vq_lock, 1))
        while (vq_lock) __asm__ volatile ("pause");
}

static void vq_release(void)
{
    __sync_lock_release(&vq_lock);
}

static int vq_request(uint32_t type, uint32_t sector, void *buf, int write)
{
    if (!ready) return -1;
    vq_acquire();
    vq_avail_t *avail = (vq_avail_t *)((uint8_t *)vq_arena + (uint32_t)vq_qsz * 16);
    vq_used_t *used = (vq_used_t *)(uint32_t)used_ptr();

    vblk_hdr->type = type;
    vblk_hdr->reserved = 0;
    vblk_hdr->sector = sector;
    *vblk_status = 0xFF;

    descs[0].addr = (uint64_t)(uint32_t)vblk_hdr;
    descs[0].len = (uint32_t)sizeof(vblk_hdr_t);
    descs[0].flags = 0x1;                 /* NEXT */
    descs[0].next = 1;

    descs[1].addr = (uint64_t)(uint32_t)buf;
    descs[1].len = 512;
    descs[1].flags = 0x1 | (write ? 0 : 0x2);   /* NEXT | WRITE when reading */
    descs[1].next = 2;

    descs[2].addr = (uint64_t)(uint32_t)vblk_status;
    descs[2].len = 1;
    descs[2].flags = 0x2;                 /* WRITE */
    descs[2].next = 0;

    avail->ring[avail->idx % QSIZE] = 0;
    __asm__ volatile ("mfence" ::: "memory");
    avail->idx++;
    __asm__ volatile ("mfence" ::: "memory");
    outw(io_base + VIO_QUEUE_NOTIFY, 0);
    for (uint32_t spin = 0; spin < 20000000; spin++) {
        __asm__ volatile ("pause");
        if (used->idx != vq_last_used) {
            vq_last_used = used->idx;
            static uint32_t nok, nerr;
            if (*vblk_status) {
                nerr++;
                if (nerr <= 5) klog("virtio: err st=%u seg=%u sec=%u", (unsigned)*vblk_status, (unsigned)type, (unsigned)sector);
            } else {
                nok++;
                if ((nok % 200) == 0) klog("virtio: ok %u reads", (unsigned)nok);
            }
            int rc = *vblk_status ? -1 : 0;
            vq_release();
            return rc;
        }
    }
    klog("virtio: timeout at sector %u (type %u)", (unsigned)sector, (unsigned)type);
    vq_release();
    return -2;
}

int virtio_blk_read(uint32_t lba, uint32_t count, void *buf)
{
    uint8_t *p = (uint8_t *)buf;
    for (uint32_t i = 0; i < count; i++) {
        if (vq_request(0, lba + i, vblk_buf, 0)) return -1;
        memcpy(p, vblk_buf, 512);
        p += 512;
    }
    return 0;
}

int virtio_blk_write(uint32_t lba, uint32_t count, const void *buf)
{
    const uint8_t *p = (const uint8_t *)buf;
    for (uint32_t i = 0; i < count; i++) {
        memcpy(vblk_buf, p, 512);
        if (vq_request(1, lba + i, vblk_buf, 1)) return -1;
        p += 512;
    }
    return 0;
}

uint32_t virtio_blk_capacity(void) { return capacity; }
