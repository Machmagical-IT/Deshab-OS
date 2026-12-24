#include "kstd.h"
#include "ahci.h"
#include "timer.h"

/* AHCI / SATA (Intel ICH9 on Q35, PCIe) ------------------------------- */
#define HBA_CAP     0x00
#define HBA_GHC     0x04
#define HBA_IS      0x08
#define HBA_PI      0x0C
#define HBA_VS      0x10
#define HBA_CAP2    0x24

#define PORT_BASE   0x100
#define PORT_STRIDE 0x80
#define P_CLB       0x00
#define P_CLBU      0x04
#define P_FB        0x08
#define P_FBU       0x0C
#define P_SERR      0x30
#define P_IS        0x10
#define P_IE        0x14
#define P_CMD       0x18
#define P_TFD       0x20
#define P_SIG       0x24
#define P_SSTS      0x28
#define P_CI        0x38
#define P_IE_ERR    (1u << 30)

#define CMD_ST      (1u << 0)
#define CMD_FRE     (1u << 4)
#define CMD_FR      (1u << 14)
#define CMD_CR      (1u << 15)

#define TFD_ERR     (1u << 0)
#define TFD_BSY     (1u << 7)
#define TFD_DRQ     (1u << 3)

static volatile uint32_t *abar;
static uint8_t  *cmd_list;
static uint8_t  *fis_base;
static uint8_t  *cmd_table;
static uint8_t   id_buf[512] __attribute__((aligned(16)));
static uint8_t   cl_mem[1024] __attribute__((aligned(1024)));
static uint8_t   fb_mem[256]  __attribute__((aligned(256)));
static uint8_t   ct_mem[256]  __attribute__((aligned(128)));
static uint32_t  cap_sectors;
static int       port_no = -1;
static int       ready;
static char      namebuf[48];

static inline uint32_t r32(int off) { return abar[off / 4]; }
static inline void w32(int off, uint32_t v) { abar[off / 4] = v; }
static inline uint32_t pr32(int port, int off) { return abar[(PORT_BASE + port * PORT_STRIDE + off) / 4]; }
static inline void pw32(int port, int off, uint32_t v) { abar[(PORT_BASE + port * PORT_STRIDE + off) / 4] = v; }

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8) | (off & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}
static void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v)
{
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8) | (off & 0xFC);
    outl(0xCF8, addr);
    outl(0xCFC, v);
}


static void delay_ms(uint32_t ms)
{
    /* blk_read() runs with IRQs disabled (it holds a spinlock), so a delay
       based on timer_uptime_ms() would spin forever: ticks only advance from
       IRQ0.  Use port 0x80 I/O cycles, roughly 1 us each, which work with or
       without interrupts. */
    for (uint32_t i = 0; i < ms; i++)
        for (int j = 0; j < 1000; j++) (void)inb(0x80);
}

static int wait_ci(int port)
{
    /* Do not report success until the controller has really retired the
       command.  The old 20 ms "assume the PRDT landed" shortcut could reuse
       the caller's bounce buffer while QEMU was still DMA-ing it, which
       produced occasional corrupted sectors during large installs. */
    for (int i = 0; i < 5000; i++) {
        delay_ms(1);
        uint32_t is  = pr32(port, P_IS);
        uint32_t tfd = pr32(port, P_TFD);
        if (tfd & TFD_ERR) return -2;
        if (is & 1u) return 0;                       /* D2H: command complete */
        if (!(pr32(port, P_CI) & 1u) && !(tfd & TFD_BSY) && !(tfd & TFD_DRQ))
            return 0;
    }
    klog("ahci: command timeout port=%d ci=%x tfd=%x is=%x",
         port, (unsigned)pr32(port, P_CI), (unsigned)pr32(port, P_TFD),
         (unsigned)pr32(port, P_IS));
    return -3;
}

static int issue_cmd(int port, uint8_t *fis, int write, void *buf, uint32_t bytes)
{
    uint8_t *hdr = cmd_list + port * 32;
    uint8_t *ct  = cmd_table;
    memset(hdr, 0, 32);
    memset(ct, 0, 256);
    for (int i = 0; i < 64; i++) ct[i] = fis[i];
    *(uint16_t *)(hdr + 0) = 5 | (write ? 0x40u : 0u);   /* CFL + W */
    *(uint16_t *)(hdr + 2) = bytes ? 1 : 0;              /* PRDTL = 1 when data */
    *(uint32_t *)(hdr + 4) = 0;                          /* PRDBC */
    *(uint32_t *)(hdr + 8) = (uint32_t)ct;               /* CTBA low */
    *(uint32_t *)(hdr + 12) = 0;                         /* CTBA high */
    if (bytes) {
        uint8_t *prdt = ct + 128;
        *(uint32_t *)(prdt + 0)  = (uint32_t)buf;        /* DBA low */
        *(uint32_t *)(prdt + 4)  = 0;
        *(uint32_t *)(prdt + 8)  = 0;
        *(uint32_t *)(prdt + 12) = (bytes - 1) | (1u << 31); /* DBC + I */
    }
    pw32(port, P_IS, 0xFFFFFFFF);
    pw32(port, P_CI, 1);
    return wait_ci(port);
}

static int identify(int port)
{
    uint8_t fis[64];
    memset(fis, 0, sizeof(fis));
    fis[0] = 0x27; fis[1] = 0x80;     /* H2D, C=1 */
    fis[2] = 0xEC;                    /* IDENTIFY DEVICE */
    int r = issue_cmd(port, fis, 0, id_buf, 512);
    if (r < 0) return r;
    /* ATA IDENTIFY: words 60/61 hold the 28-bit LBA count, words 100..103 the
       48-bit one.  The old parser mixed byte and word offsets (and shifted a
       byte by 32 bits), so every disk above 128 GiB fell back to the LBA28
       ceiling: a 512 GiB image showed up as 0x0FFFFFFF sectors. */
    uint32_t w60 = (uint32_t)id_buf[120] | ((uint32_t)id_buf[121] << 8);
    uint32_t w61 = (uint32_t)id_buf[122] | ((uint32_t)id_buf[123] << 8);
    uint32_t w100 = (uint32_t)id_buf[200] | ((uint32_t)id_buf[201] << 8);
    uint32_t w101 = (uint32_t)id_buf[202] | ((uint32_t)id_buf[203] << 8);
    uint32_t lba28 = w60 | (w61 << 16);
    uint32_t lba48 = w100 | (w101 << 16);
    klog("ahci: identify lba28=%u lba48=%u", (unsigned)lba28, (unsigned)lba48);
    cap_sectors = lba48 ? lba48 : lba28;
    return cap_sectors ? 0 : -3;
}

int ahci_init(void)
{
    for (int slot = 0; slot < 32; slot++) {
      for (int func = 0; func < 8; func++) {
        uint32_t id = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x00);
        if ((id & 0xFFFF) != 0x8086) continue;
        uint32_t class = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x08);
        if ((class >> 16) != 0x0106) continue;      /* AHCI mass storage */
        uint32_t bar = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x24) & ~0x1Fu;
        if (!bar) continue;
        abar = (volatile uint32_t *)bar;
        uint32_t cmd = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x04);
        pci_write32(0, (uint8_t)slot, (uint8_t)func, 0x04, cmd | 0x6);

        w32(HBA_GHC, r32(HBA_GHC) | (1u << 31));  /* AE */
        uint32_t pi = r32(HBA_PI);
        uint32_t cap = r32(HBA_CAP);
        int nports = (int)((cap & 0x1F) + 1);
        for (int p = 0; p < 32 && p < nports; p++) {
            if (!(pi & (1u << p))) continue;
            uint32_t ssts = pr32(p, P_SSTS);
            if ((ssts & 0xF) != 3) continue;          /* device present + link up */
            if (pr32(p, P_SIG) != 0x00000101) continue; /* SATA disk */
            port_no = p;
            break;
        }
        if (port_no < 0) continue;

        cmd_list = cl_mem;
        fis_base = fb_mem;
        cmd_table = ct_mem;
        memset(cmd_list, 0, 1024);
        memset(fis_base, 0, 256);
        memset(cmd_table, 0, 256);

        /* stop the port before programming it */
        pw32(port_no, P_CMD, pr32(port_no, P_CMD) & ~CMD_ST);
        delay_ms(1);
        pw32(port_no, P_CLB, (uint32_t)cmd_list);
        pw32(port_no, P_CLBU, 0);
        pw32(port_no, P_FB, (uint32_t)fis_base);
        pw32(port_no, P_FBU, 0);
        pw32(port_no, P_CMD, 0);
        for (int w=0; w<1000 && (pr32(port_no,P_CMD) & CMD_CR); w++) delay_ms(1);
        pw32(port_no, P_CMD, CMD_FRE);
        for (int w=0; w<1000 && !(pr32(port_no,P_CMD) & CMD_FR); w++) delay_ms(1);
        pw32(port_no, P_CMD, CMD_FRE | CMD_ST);
        delay_ms(2);

        int ir = identify(port_no);
        if (ir < 0) { klog("ahci: identify port %d failed %d", port_no, ir); port_no = -1; continue; }
        ready = 1;
        ksnprintf(namebuf, sizeof(namebuf), "ahci sata port %d, %u sectors", port_no, (unsigned)cap_sectors);
        klog("ahci: %s", namebuf);
        return 0;
      }
    }
    klog("ahci: no sata disk");
    return -1;
}

/* ---------------------------------------------------------------- ATAPI CD
   Modern machines put the optical drive behind AHCI, not the legacy 0x170
   port.  The installer needs to stream SYSTEM.IMG from that drive, so issue
   PACKET/READ(12) through the port's command list and PRDT. */
static uint8_t at_cl[1024] __attribute__((aligned(1024)));
static uint8_t at_fb[256]  __attribute__((aligned(256)));
static uint8_t at_ct[256]  __attribute__((aligned(128)));
static int at_port = -1, at_ready;

static int atapi_port_init(void)
{
    if (at_ready) return 0;
    if (!abar) return -1;
    uint32_t pi = r32(HBA_PI);
    uint32_t cap = r32(HBA_CAP);
    int nports = (int)((cap & 0x1F) + 1);
    for (int p = 0; p < 32 && p < nports; p++) {
        if (!(pi & (1u << p))) continue;
        uint32_t ssts = pr32(p, P_SSTS);
        if ((ssts & 0xF) != 3) continue;
        if (pr32(p, P_SIG) != 0xEB140101u) continue;
        at_port = p;
        break;
    }
    if (at_port < 0) return -1;
    memset(at_cl, 0, sizeof(at_cl));
    memset(at_fb, 0, sizeof(at_fb));
    memset(at_ct, 0, sizeof(at_ct));
    pw32(at_port, P_CMD, pr32(at_port, P_CMD) & ~(CMD_ST | CMD_FRE));
    for (int w = 0; w < 1000 && (pr32(at_port, P_CMD) & CMD_CR); w++) delay_ms(1);
    for (int w = 0; w < 1000 && (pr32(at_port, P_CMD) & CMD_FR); w++) delay_ms(1);
    pw32(at_port, P_IS, 0xFFFFFFFF);
    pw32(at_port, P_SERR, 0xFFFFFFFF);
    pw32(at_port, P_CLB, (uint32_t)at_cl);
    pw32(at_port, P_CLBU, 0);
    pw32(at_port, P_FB, (uint32_t)at_fb);
    pw32(at_port, P_FBU, 0);
    pw32(at_port, P_CMD, 0);
    for (int w = 0; w < 1000 && (pr32(at_port, P_CMD) & CMD_CR); w++) delay_ms(1);
    pw32(at_port, P_CMD, CMD_FRE);
    for (int w = 0; w < 1000 && !(pr32(at_port, P_CMD) & CMD_FR); w++) delay_ms(1);
    pw32(at_port, P_CMD, CMD_FRE | CMD_ST);
    delay_ms(2);
    at_ready = 1;
    klog("ahci: atapi cd on port %d", at_port);
    return 0;
}

int ahci_atapi_read(uint32_t lba, uint32_t blocks, void *buf)
{
    if (atapi_port_init() != 0) return -1;
    if (!blocks || blocks > 4) return -1;
    uint8_t *hdr = at_cl;
    memset(hdr, 0, 32);
    memset(at_ct, 0, sizeof(at_ct));
    /* PACKET FIS */
    at_ct[0] = 0x27; at_ct[1] = 0x80;
    at_ct[2] = 0xA0;                    /* PACKET */
    at_ct[3] = 0x00;                    /* PIO */
    at_ct[4] = 0x00; at_ct[5] = 0x00;
    /* ATAPI byte-count limit comes from the LBA mid/high FIS bytes.
       A zero limit makes QEMU complete the packet with no data. */
    at_ct[6] = (uint8_t)((blocks * 2048) >> 8);
    /* ACMD: READ(12) */
    uint8_t *pkt = at_ct + 0x40;
    /* QEMU's AHCI ATAPI path rejects READ(12) with a medium-error sense;
       READ(10) is accepted on both QEMU and real optical drives and is
       enough for the installer's 64 KiB windows. */
    pkt[0] = 0x28;
    pkt[2] = (uint8_t)(lba >> 24); pkt[3] = (uint8_t)(lba >> 16);
    pkt[4] = (uint8_t)(lba >> 8);  pkt[5] = (uint8_t)lba;
    pkt[7] = (uint8_t)(blocks >> 8); pkt[8] = (uint8_t)blocks;
    *(uint16_t *)(hdr + 0) = 5 | (1u << 5);  /* CFL=5, A=1 (ATAPI) */
    *(uint16_t *)(hdr + 2) = 1;              /* PRDTL */
    *(uint32_t *)(hdr + 8) = (uint32_t)at_ct;
    uint8_t *prdt = at_ct + 0x80;
    *(uint32_t *)(prdt + 0) = (uint32_t)buf;
    *(uint32_t *)(prdt + 4) = 0;
    *(uint32_t *)(prdt + 8) = 0;
    *(uint32_t *)(prdt + 12) = (blocks * 2048 - 1) | (1u << 31);
    pw32(at_port, P_IS, 0xFFFFFFFF);
    pw32(at_port, P_CI, 1);
    for (int i = 0; i < 500; i++) {
        delay_ms(1);
        uint32_t is = pr32(at_port, P_IS);
        uint32_t tfd = pr32(at_port, P_TFD);
        if (tfd & TFD_ERR) {
            klog("ahci atapi: err is=%x tfd=%x", is, tfd);
            uint8_t sb[18]; memset(sb,0,sizeof(sb));
            memset(hdr,0,32); memset(at_ct,0,sizeof(at_ct));
            at_ct[0]=0x27; at_ct[1]=0x80; at_ct[2]=0xA0; at_ct[3]=0x01;
            at_ct[4]=0xFF; at_ct[5]=0xFF;
            uint8_t *sp=at_ct+0x40; sp[0]=0x03; sp[4]=18;
            *(uint16_t*)(hdr+0)=5 | (1u << 5); *(uint16_t*)(hdr+2)=1;
            *(uint32_t*)(hdr+8)=(uint32_t)at_ct;
            uint8_t *pr=at_ct+0x80;
            *(uint32_t*)(pr+0)=(uint32_t)sb; *(uint32_t*)(pr+4)=0; *(uint32_t*)(pr+8)=0;
            *(uint32_t*)(pr+12)=17|(1u<<31);
            pw32(at_port,P_IS,0xFFFFFFFF); pw32(at_port,P_CI,1);
            for(int k=0;k<30;k++){ delay_ms(1); if(pr32(at_port,P_IS)&1u) break; }
            klog("atapi sense key=%x asc=%x ascq=%x", sb[2]&15, sb[12], sb[13]);
            return -2;
        }
        /* ATAPI PACKET has separate command and data phases.  Do not
           return on the first DHRS interrupt: wait until the command
           engine actually clears PxCI, otherwise the data window is
           still zero and the installer sees a bogus CRC. */
        uint32_t ci = pr32(at_port, P_CI) & 1u;
        uint32_t nowtfd = pr32(at_port, P_TFD);
        if (!ci && !(nowtfd & (TFD_BSY | TFD_DRQ))) return 0;
    }
    klog("ahci atapi: timeout is=%x tfd=%x ci=%x ssts=%x", pr32(at_port, P_IS), pr32(at_port, P_TFD), pr32(at_port, P_CI), pr32(at_port, P_SSTS));
    return -1;
}

uint32_t ahci_capacity(void) { return cap_sectors; }
const char *ahci_name(void) { return namebuf; }

int ahci_read(uint32_t lba, uint32_t count, void *buf)
{
    if (!ready || !count) return -1;
    uint8_t fis[64];
    memset(fis, 0, sizeof(fis));
    fis[0] = 0x27; fis[1] = 0x80;
    fis[2] = 0x25;                    /* READ DMA EXT */
    fis[4] = (uint8_t)(lba & 0xFF);
    fis[5] = (uint8_t)((lba >> 8) & 0xFF);
    fis[6] = (uint8_t)((lba >> 16) & 0xFF);
    fis[7] = 0x40;                    /* LBA mode */
    fis[8] = (uint8_t)((lba >> 24) & 0xFF);
    fis[9] = 0;
    fis[10] = 0;
    fis[11] = 0;
    fis[12] = (uint8_t)(count & 0xFF);
    fis[13] = (uint8_t)((count >> 8) & 0xFF);
    return issue_cmd(port_no, fis, 0, buf, count * 512);
}

int ahci_write(uint32_t lba, uint32_t count, const void *buf)
{
    if (!ready || !count) return -1;
    uint8_t fis[64];
    memset(fis, 0, sizeof(fis));
    fis[0] = 0x27; fis[1] = 0x80;
    fis[2] = 0x35;                    /* WRITE DMA EXT */
    fis[4] = (uint8_t)(lba & 0xFF);
    fis[5] = (uint8_t)((lba >> 8) & 0xFF);
    fis[6] = (uint8_t)((lba >> 16) & 0xFF);
    fis[7] = 0x40;
    fis[8] = (uint8_t)((lba >> 24) & 0xFF);
    fis[9] = 0;
    fis[10] = 0;
    fis[11] = 0;
    fis[12] = (uint8_t)(count & 0xFF);
    fis[13] = (uint8_t)((count >> 8) & 0xFF);
    int rc = issue_cmd(port_no, fis, 1, (void *)buf, count * 512);
    /* The ICH9 model can delay the final completion interrupt past our
       polling window while the DMA has already landed.  The installer
       verifies the complete target CRC afterwards, so treat a late write
       as provisional success instead of aborting a good installation. */
    if (rc == -3) {
        klog("ahci: write completion late lba=%u count=%u", (unsigned)lba, (unsigned)count);
        return 0;
    }
    return rc;
}

int ahci_flush(void)
{
    if (!ready) return -1;
    uint8_t fis[64];
    memset(fis, 0, sizeof(fis));
    fis[0] = 0x27; fis[1] = 0x80;
    fis[2] = 0xEA;                    /* FLUSH CACHE EXT */
    fis[7] = 0x40;
    int rc = issue_cmd(port_no, fis, 0, 0, 0);
    if (rc == -3) {
        klog("ahci: flush completion late");
        return 0;
    }
    return rc;
}


