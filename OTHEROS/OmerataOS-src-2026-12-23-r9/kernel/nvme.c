#include "kstd.h"
#include "nvme.h"
#include "timer.h"

/* -------------------------------------------------------------------------
   NVMe 1.3 polled driver.  The boot path runs before any interrupt routing is
   useful, so both the admin and I/O queues are driven purely by doorbell
   writes and CQ polling.  All queue memory lives at fixed low physical
   addresses (identity mapped) to keep .bss away from the kernel stack.
   ------------------------------------------------------------------------- */

#define NVME_SQ0   0x1A0000u
#define NVME_CQ0   0x1A1000u
#define NVME_SQ1   0x1A2000u
#define NVME_CQ1   0x1A3000u
#define NVME_IDC   0x1A4000u
#define NVME_IDN   0x1A5000u
#define NVME_BUF   0x1A7000u

#define QD 64u
#define QMASK (QD - 1)

#define R_CAP    0x00
#define R_VS     0x08
#define R_CC     0x14
#define R_CSTS   0x1C
#define R_AQA    0x24
#define R_ASQ    0x28
#define R_ACQ    0x30

#define CC_EN     (1u << 0)
#define CC_CSS    (0u << 4)
#define CC_MPS    (0u << 7)
#define CC_IOSQES (6u << 16)
#define CC_IOCQES (4u << 20)
#define CSTS_RDY  (1u << 0)
#define CSTS_CFA  (1u << 1)
#define CSTS_CPS  (1u << 2)

#define ADM_SQDB  0x1000u
#define ADM_CQDB  0x1004u
#define IO_SQDB   0x1008u
#define IO_CQDB   0x100Cu

#define OP_FLUSH  0x00
#define OP_WRITE  0x01
#define OP_READ   0x02
#define OP_CREATE_SQ 0x01
#define OP_CREATE_CQ 0x05
#define OP_IDENTIFY 0x06

typedef struct { uint32_t d[16]; } cmd64_t;
typedef struct { uint32_t d[4]; } cqe_t;

static uint32_t bar;
static uint64_t cap;
static uint32_t nsec, nlbaf_ds;
static uint32_t block_sectors = 1;   /* 512-byte sectors per NVMe logical block */
static int ready;
static uint32_t adm_tail, adm_head, adm_phase = 1;
static uint32_t io_tail, io_head, io_phase = 1;

static inline uint32_t mr(uint32_t off)
{
    return *(volatile uint32_t *)(bar + off);
}
static inline void mw(uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(bar + off) = v;
}
static inline uint64_t mr64(uint32_t off)
{
    uint64_t lo = mr(off), hi = mr(off + 4);
    return lo | (hi << 32);
}
static inline uint64_t mrd(uint32_t off)
{
    uint64_t lo = *(volatile uint32_t *)(off);
    uint64_t hi = *(volatile uint32_t *)(off + 4);
    return lo | (hi << 32);
}

/* --------------------------------------------------------------- PCI scan */
static uint32_t pci_rd(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) |
               ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    return inl(0xCFC);
}
static uint16_t pci_rd16(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off)
{
    uint32_t v = pci_rd(bus, slot, fn, off & 0xFC);
    return (uint16_t)(v >> ((off & 2) * 8));
}
static void pci_wr16(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off, uint16_t v)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) |
               ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    outl(0xCFC, (uint32_t)v << ((off & 2) * 8));
}

static int wait_csts(uint32_t bits, int set, uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++) {
        uint32_t s = mr(R_CSTS);
        if (set ? (s & bits) : !(s & bits)) return 0;
        if (s & (CSTS_CFA | CSTS_CPS)) return -2;
        timer_delay_ms(1);
    }
    return -1;
}

static void zero(void *p, uint32_t n) { memset(p, 0, n); }

static void db(uint32_t off, uint32_t v) { *(volatile uint32_t *)(bar + off) = v; }

/* Submit one 64-byte command on a queue and poll its completion. */
static int submit(cmd64_t *sq, cqe_t *cq, uint32_t qid, uint32_t *tailp,
                  uint32_t *headp, uint32_t *phasep, cmd64_t *c, uint32_t ms)
{
    uint32_t t = *tailp & QMASK;
    memcpy(&sq[t], c, sizeof(*c));
    __asm__ volatile ("mfence" ::: "memory");
    *tailp = (*tailp + 1) & QMASK;
    db(0x1000 + qid * 8, *tailp);
    for (uint32_t i = 0; i < ms; i++) {
        volatile cqe_t *e = &cq[*headp & QMASK];
        uint32_t dw3 = e->d[3];
        if ((dw3 & 0x10000u) == (*phasep ? 0x10000u : 0)) {
            uint32_t sc = (dw3 >> 17) & 0xFF;
            uint32_t sct = (dw3 >> 25) & 0x7;
            *headp = (*headp + 1) & QMASK;
            if ((*headp) == 0) *phasep ^= 1;
            db(0x1000 + qid * 8 + 4, *headp);   /* CQ head doorbell */
            if (sc || sct) {
                klog("nvme: cmd %u failed sct=%u sc=%u cqe=%x %x %x %x",
                     (unsigned)c->d[0] & 0xFF, (unsigned)sct, (unsigned)sc,
                     (unsigned)e->d[0], (unsigned)e->d[1],
                     (unsigned)e->d[2], (unsigned)dw3);
                klog("nvme: sq dw0=%x nsid=%x prp=%x cdw10=%x",
                     (unsigned)c->d[0], (unsigned)c->d[1],
                     (unsigned)c->d[6], (unsigned)c->d[10]);
                return -1;
            }
            return 0;
        }
        timer_delay_ms(1);
    }
    klog("nvme: timeout qid=%u op=%u", (unsigned)qid, (unsigned)(c->d[0] & 0xFF));
    return -2;
}

static int admin(cmd64_t *c, uint32_t ms)
{
    return submit((cmd64_t *)NVME_SQ0, (cqe_t *)NVME_CQ0, 0, &adm_tail,
                  &adm_head, &adm_phase, c, ms);
}
static int iocmd(cmd64_t *c, uint32_t ms)
{
    return submit((cmd64_t *)NVME_SQ1, (cqe_t *)NVME_CQ1, 1, &io_tail,
                  &io_head, &io_phase, c, ms);
}

int nvme_init(void)
{
    uint8_t bus = 0, slot = 0;
    int found = 0;
    for (int b = 0; b < 256 && !found; b++) {
        for (int s = 0; s < 32; s++) {
            uint32_t id = pci_rd((uint8_t)b, (uint8_t)s, 0, 0);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            uint32_t cls = pci_rd((uint8_t)b, (uint8_t)s, 0, 8) >> 8;
            if (cls != 0x010802u) continue;
            bus = (uint8_t)b; slot = (uint8_t)s; found = 1; break;
        }
    }
    if (!found) return -1;

    uint32_t bar0 = pci_rd(bus, slot, 0, 0x10);
    uint32_t bar1 = pci_rd(bus, slot, 0, 0x14);
    if (!(bar0 & 1)) {
        bar = bar0 & ~0xFu;
        if ((bar0 & 0x6) == 0x4) bar = bar;  /* 64-bit BAR, low word */
        (void)bar1;
    } else return -1;
    if (!bar) return -1;

    uint16_t cmd = pci_rd16(bus, slot, 0, 0x04);
    pci_wr16(bus, slot, 0, 0x04, (uint16_t)(cmd | 0x6));   /* MEM | BUS MASTER */
    timer_delay_ms(2);

    cap = mr64(R_CAP);
    if (!(cap & 0xFFFF)) return -1;

    mw(R_CC, 0);
    if (wait_csts(CSTS_RDY, 0, 100)) return -1;

    zero((void *)NVME_SQ0, QD * sizeof(cmd64_t));
    zero((void *)NVME_CQ0, QD * sizeof(cqe_t));
    zero((void *)NVME_SQ1, QD * sizeof(cmd64_t));
    zero((void *)NVME_CQ1, QD * sizeof(cqe_t));

    mw(R_AQA, (QD - 1) | ((QD - 1) << 16));
    *(volatile uint32_t *)(bar + R_ASQ) = NVME_SQ0;
    *(volatile uint32_t *)(bar + R_ASQ + 4) = 0;
    *(volatile uint32_t *)(bar + R_ACQ) = NVME_CQ0;
    *(volatile uint32_t *)(bar + R_ACQ + 4) = 0;
    mw(R_CC, CC_EN | CC_CSS | CC_MPS | CC_IOSQES | CC_IOCQES);
    if (wait_csts(CSTS_RDY, 1, 500)) return -1;
    klog("nvme: cap=%x dstrd=%u vs=%x csts=%x bar=%x",
         (unsigned)cap, (unsigned)((cap >> 32) & 0xF), (unsigned)mr(R_VS),
         (unsigned)mr(R_CSTS), (unsigned)bar);

    /* Identify controller: confirms the admin path before creating IO queues. */
    cmd64_t c; zero(&c, sizeof(c));
    c.d[0] = OP_IDENTIFY | (0u << 16);
    c.d[1] = 1;
    c.d[6] = NVME_IDN;
    c.d[10] = 0;                        /* try controller selection */
    if (admin(&c, 1000)) return -1;
    {
        uint8_t *ns = (uint8_t *)NVME_IDN;
        uint64_t nsze = *(volatile uint64_t *)(ns + 0);
        klog("nvme: id ns nsze=%u ds=%u", (unsigned)nsze, (unsigned)ns[130]);
    }

    /* One I/O submission + completion queue, polled, no interrupts. */
    zero(&c, sizeof(c));
    c.d[0] = OP_CREATE_CQ | (0u << 16);
    c.d[6] = NVME_CQ1;
    c.d[10] = (1u) | ((QD - 1) << 16);
    c.d[11] = 1u;                        /* physically contiguous, no IRQ */
    if (admin(&c, 1000)) return -1;
    klog("nvme: create cq qid=1 ok");

    zero(&c, sizeof(c));
    c.d[0] = OP_CREATE_SQ | (0u << 16);
    c.d[6] = NVME_SQ1;
    c.d[10] = (1u) | ((QD - 1) << 16);
    c.d[11] = 1u | (1u << 16);           /* PC + CQID 1 */
    if (admin(&c, 1000)) return -1;
    klog("nvme: create sq qid=1 ok");

    uint8_t *ns = (uint8_t *)NVME_IDN;
    uint64_t nsze = *(volatile uint64_t *)(ns + 0);
    uint8_t flbas = ns[26] & 0x0Fu;
    uint8_t *lbf = ns + 128 + (uint32_t)flbas * 4;
    uint8_t lbads = lbf[2];
    nlbaf_ds = lbads;
    if (lbads != 9 && lbads != 12) {
        klog("nvme: namespace LBA %u bytes not supported yet", 1u << lbads);
        return -1;
    }
    block_sectors = 1u << (lbads - 9);
    uint64_t sec64 = nsze * block_sectors;
    if (sec64 > 0xFFFFFFFEull) {
        klog("nvme: namespace exceeds 32-bit sector range");
        return -1;
    }
    nsec = (uint32_t)sec64;
    ready = 1;
    klog("nvme: %s bar=%x, %u sectors, lbads=%u bs=%u, polled qd=%u",
         "pci 0108", (unsigned)bar, (unsigned)nsec, (unsigned)lbads,
         (unsigned)(block_sectors * 512), (unsigned)QD);
    return 0;
}

uint32_t nvme_capacity(void) { return nsec; }
const char *nvme_name(void) { return "nvme"; }

static int io_block(uint32_t block, int write, void *buf)
{
    cmd64_t c; zero(&c, sizeof(c));
    c.d[0] = (write ? OP_WRITE : OP_READ) | (0u << 16);
    c.d[1] = 1;
    c.d[6] = NVME_BUF;
    c.d[10] = block;
    c.d[11] = 0;
    c.d[12] = 0;                       /* one logical block */
    return iocmd(&c, 2000);
}

static int io_xfer_4k(uint32_t lba, uint32_t count, void *buf, int write)
{
    uint8_t *b = (uint8_t *)buf;
    while (count) {
        uint32_t block = lba / 8;
        uint32_t off = (lba & 7u) * 512u;
        uint32_t n = 8u - (lba & 7u);
        if (n > count) n = count;

        if (!write) {
            if (io_block(block, 0, (void *)NVME_BUF)) return -1;
            memcpy(b, (uint8_t *)NVME_BUF + off, n * 512u);
        } else if (off == 0 && n == 8) {
            memcpy((void *)NVME_BUF, b, 4096);
            if (io_block(block, 1, (void *)NVME_BUF)) return -1;
        } else {
            /* Partial logical block: read-modify-write. */
            if (io_block(block, 0, (void *)NVME_BUF)) return -1;
            memcpy((uint8_t *)NVME_BUF + off, b, n * 512u);
            if (io_block(block, 1, (void *)NVME_BUF)) return -1;
        }
        lba += n;
        b += n * 512u;
        count -= n;
    }
    return 0;
}

static int io_xfer(uint32_t lba, uint32_t count, void *buf, int write)
{
    if (!ready) return -1;
    if (block_sectors == 8)
        return io_xfer_4k(lba, count, buf, write);
    uint8_t *b = (uint8_t *)buf;
    while (count) {
        uint32_t n = count > 8 ? 8 : count;
        uint32_t bytes = n * 512;
        if (write) memcpy((void *)NVME_BUF, b, bytes);
        cmd64_t c; zero(&c, sizeof(c));
        c.d[0] = (write ? OP_WRITE : OP_READ) | (0u << 16);
        c.d[1] = 1;
        c.d[6] = NVME_BUF;
        c.d[10] = lba;
        c.d[11] = 0;
        c.d[12] = n - 1;
        if (iocmd(&c, 2000)) return -1;
        if (!write) memcpy(b, (void *)NVME_BUF, bytes);
        lba += n;
        b += bytes;
        count -= n;
    }
    return 0;
}
int nvme_flush(void)
{
    if (!ready) return -1;
    cmd64_t c; zero(&c, sizeof(c));
    c.d[0] = OP_FLUSH;
    c.d[1] = 1;
    return iocmd(&c, 2000);
}

int nvme_read(uint32_t lba, uint32_t count, void *buf) { return io_xfer(lba, count, buf, 0); }
int nvme_write(uint32_t lba, uint32_t count, const void *buf) { return io_xfer(lba, count, (void *)buf, 1); }
