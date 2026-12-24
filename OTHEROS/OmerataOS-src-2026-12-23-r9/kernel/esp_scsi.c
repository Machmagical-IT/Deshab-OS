/* AMD Am53C974 (ESP core) SCSI driver.
 *
 * QEMU exposes this controller as 1022:2020 with an 0x80-byte I/O BAR.
 * The ESP core is driven in polled PIO mode: the identify+CDB block is
 * pushed through the 16-byte FIFO by a Select-with-ATN command, data is
 * moved through the same FIFO, and the status/message phase is retired with
 * the Initiator Command Complete Sequence command.
 */
#include "kstd.h"
#include "blk.h"
#include "esp_scsi.h"
#include "timer.h"

#define ESP_TCLOW   0x00
#define ESP_TCMED   0x04
#define ESP_FDATA   0x08
#define ESP_CMD     0x0C
#define ESP_STATUS  0x10
#define ESP_BUSID   0x10
#define ESP_INTR    0x14
#define ESP_FFLAGS  0x1C
#define ESP_CFG1    0x20
#define ESP_CFG2    0x2C
#define ESP_CFG3    0x30
#define ESP_CFG4    0x34

#define ESP_CMD_NULL  0x00
#define ESP_CMD_FLUSH 0x01
#define ESP_CMD_RC    0x02
#define ESP_CMD_RS    0x03
#define ESP_CMD_TI    0x10
#define ESP_CMD_ICCSEQ 0x11
#define ESP_CMD_MOK   0x12
#define ESP_CMD_SELA  0x42
#define ESP_CMD_ESEL  0x44

#define ESP_STAT_PIO  0x01
#define ESP_STAT_PCD  0x02
#define ESP_STAT_PMSG 0x04
#define ESP_STAT_PMASK 0x07
#define ESP_STAT_INTR 0x80

#define ESP_INTR_FDONE 0x08
#define ESP_INTR_BSERV 0x10
#define ESP_INTR_DC    0x20
#define ESP_INTR_IC    0x40

#define ESP_DOP 0x00
#define ESP_DIP 0x01
#define ESP_CMDP 0x02
#define ESP_STATP 0x03
#define ESP_MOP 0x06
#define ESP_MIP 0x07

#define ESP_CMD_BUF  0x1C0000u
#define ESP_DATA_BUF 0x1C2000u
#define ESP_MAX_XFER 32768u
#define DMA_CMD_REG  0x40
#define DMA_STC_REG  0x44
#define DMA_SPA_REG  0x48
#define DMA_WBC_REG  0x4C
#define DMA_WAC_REG  0x50

static uint16_t io_base;
static int ready;
static uint32_t capacity;

static uint32_t pci_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
           ((uint32_t)func << 8) | (off & 0xFC);
}
static uint32_t pci_rd32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    outl(0xCF8, pci_addr(bus, slot, func, off));
    return inl(0xCFC);
}
static uint16_t pci_rd16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off)
{
    return (uint16_t)((pci_rd32(bus, slot, func, off & 0xFC) >> ((off & 2) * 8)) & 0xFFFF);
}
static void pci_wr16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint16_t v)
{
    outl(0xCF8, pci_addr(bus, slot, func, off & 0xFC));
    outl(0xCFC, ((uint32_t)v) << ((off & 2) * 8));
}

static int find_esp(uint8_t *bus, uint8_t *slot)
{
    for (int b = 0; b < 256; b++) {
        for (int s = 0; s < 32; s++) {
            uint32_t id = pci_rd32((uint8_t)b, (uint8_t)s, 0, 0);
            if ((id & 0xFFFF) == 0x1022 && (id >> 16) == 0x2020) {
                *bus = (uint8_t)b; *slot = (uint8_t)s;
                return 1;
            }
        }
    }
    return 0;
}

static inline uint8_t esp_rd(uint16_t off) { return inb(io_base + off); }
static inline void esp_wr(uint16_t off, uint8_t v) { outb(io_base + off, v); }
static void esp_cmd(uint8_t v) { esp_wr(ESP_CMD, v); }

static uint8_t esp_status(void) { return esp_rd(ESP_STATUS); }
static uint8_t esp_irq(void) { return esp_rd(ESP_INTR); }

/* Load identify + CDB into the FIFO and let Select-with-ATN push it to the
 * target.  The ESP core automatically walks from Message-Out to Command. */
static void dma_setup(uint32_t addr, uint32_t bytes, int from_device)
{
    outl(io_base + DMA_STC_REG, bytes);
    outl(io_base + DMA_SPA_REG, addr);
    outl(io_base + DMA_WBC_REG, 0);
    outl(io_base + DMA_WAC_REG, 0);
    outl(io_base + DMA_CMD_REG, 0x03u | (from_device ? 0x80u : 0u));
}

static int wait_transfer(void)
{
    for (uint32_t i = 0; i < 1000; i++) {
        uint8_t st = esp_status();
        uint8_t ir = esp_irq();
        if (ir & (ESP_INTR_IC | ESP_INTR_DC)) return -1;
        if (ir & (ESP_INTR_FDONE | ESP_INTR_BSERV)) return 0;
        if ((st & ESP_STAT_PMASK) == ESP_STATP) return 0;
        timer_delay_ms(1);
    }
    klog("esp: transfer timeout st=%x irq=%x wbc=%x", (unsigned)esp_status(), (unsigned)esp_irq(), (unsigned)inl(io_base + DMA_WBC_REG));
    return -1;
}

static int select_cmd(const uint8_t *cdb, uint8_t cdblen)
{
    if (!ready) return -1;
    uint8_t *cmd = (uint8_t *)ESP_CMD_BUF;
    memset(cmd, 0, 32);
    cmd[0] = 0x80;                       /* IDENTIFY, LUN 0, no disconnect */
    memcpy(cmd + 1, cdb, cdblen);
    dma_setup(ESP_CMD_BUF, (uint32_t)cdblen + 1, 0);
    esp_wr(ESP_BUSID, 0x00);              /* target 0 */
    esp_cmd(ESP_CMD_SELA | 0x80);         /* select with ATN, DMA command block */
    if (wait_transfer()) {
        klog("esp: select dma failed");
        return -1;
    }
    return 0;
}

static int data_dma(void *buf, uint32_t bytes, int is_write)
{
    if (!bytes) return 0;
    if (is_write) memcpy((void *)ESP_DATA_BUF, buf, bytes);
    dma_setup(ESP_DATA_BUF, bytes, is_write ? 0 : 1);
    esp_cmd(ESP_CMD_TI | 0x80);
    if (wait_transfer()) {
        klog("esp: data dma failed bytes=%u write=%d st=%x wbc=%x",
             (unsigned)bytes, is_write, (unsigned)esp_status(),
             (unsigned)inl(io_base + DMA_WBC_REG));
        return -1;
    }
    if (!is_write) memcpy(buf, (void *)ESP_DATA_BUF, bytes);
    return 0;
}

static int finish_cmd(void)
{
    uint8_t st = esp_status();
    esp_cmd(ESP_CMD_ICCSEQ);
    int ok = 0;
    for (uint32_t i = 0; i < 1000; i++) {
        uint8_t ir = esp_irq();
        if (ir & ESP_INTR_FDONE) { ok = 1; break; }
        if (ir & (ESP_INTR_IC | ESP_INTR_DC)) break;
        timer_delay_ms(1);
    }
    if (!ok) {
        /* QEMU sometimes enters message-in (phase 7) directly after a
           transfer; ICCSEQ still drains status and message in that state. */
        for (uint32_t i = 0; i < 200; i++) {
            uint8_t ir = esp_irq();
            if (ir & ESP_INTR_FDONE) { ok = 1; break; }
            if (ir & (ESP_INTR_IC | ESP_INTR_DC)) break;
            timer_delay_ms(1);
        }
    }
    if (!ok) {
        klog("esp: status phase timeout st=%x irq=%x", (unsigned)esp_status(), (unsigned)esp_irq());
        return -1;
    }
    uint8_t status = esp_rd(ESP_FDATA);
    uint8_t msg = esp_rd(ESP_FDATA);
    esp_cmd(ESP_CMD_MOK);
    esp_cmd(ESP_CMD_ESEL);
    if (status) klog("esp: command status=%x msg=%x", (unsigned)status, (unsigned)msg);
    return status == 0 ? 0 : -1;
}


static void set_count(uint32_t bytes)
{
    esp_wr(ESP_TCLOW, (uint8_t)(bytes & 0xFF));
    esp_wr(ESP_TCMED, (uint8_t)((bytes >> 8) & 0xFF));
    esp_wr(0x38, (uint8_t)((bytes >> 16) & 0xFF));
}

static int data_in(void *buf, uint32_t bytes)
{
    uint8_t *p = (uint8_t *)buf;
    uint32_t left = bytes;
    set_count(bytes);
    klog("esp: data-in start st=%x ff=%x", (unsigned)esp_status(), (unsigned)esp_rd(ESP_FFLAGS));
    esp_cmd(ESP_CMD_TI);
    while (left) {
        uint32_t spin = 0;
        uint8_t n;
        while (!((n = (esp_rd(ESP_FFLAGS) & 0x1F)))) {
            if (++spin > 300000u) {
                klog("esp: data-in fifo timeout st=%x irq=%x", (unsigned)esp_status(), (unsigned)esp_irq());
                return -1;
            }
            if ((esp_irq() & (ESP_INTR_IC | ESP_INTR_DC))) return -1;
            __asm__ volatile ("pause");
        }
        if (n > left) n = (uint8_t)left;
        klog("esp: data-in chunk n=%u st=%x ff=%x", (unsigned)n, (unsigned)esp_status(), (unsigned)esp_rd(ESP_FFLAGS));
        for (uint8_t i = 0; i < n; i++) {
            uint8_t d = esp_rd(ESP_FDATA);
            if (left == bytes) klog("esp: data-in first=%x", (unsigned)d);
            *p++ = d;
        }
        left -= n;
        if (!left) {
            /* Nudge the ESP state machine from DATA-IN into STATUS after
               the final byte; QEMU's non-DMA path completes on the next TI. */
            esp_irq();
            esp_cmd(ESP_CMD_TI);
            break;
        }
        esp_irq();                       /* clear bus-service */
        if ((esp_status() & ESP_STAT_PMASK) != ESP_DIP) {
            klog("esp: data-in phase lost st=%x left=%u", (unsigned)esp_status(), (unsigned)left);
            return -1;
        }
        esp_cmd(ESP_CMD_TI);
    }
    return 0;
}

static int data_out(const void *buf, uint32_t bytes)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t left = bytes;
    set_count(bytes);
    klog("esp: data-out start st=%x ff=%x", (unsigned)esp_status(), (unsigned)esp_rd(ESP_FFLAGS));
    while (left) {
        uint8_t n = left > 16 ? 16 : (uint8_t)left;
        esp_cmd(ESP_CMD_FLUSH);
        for (uint8_t i = 0; i < n; i++) esp_wr(ESP_FDATA, p[i]);
        esp_cmd(ESP_CMD_TI);
        uint32_t spin = 0;
        while (esp_rd(ESP_FFLAGS) & 0x1F) {
            if (++spin > 300000u) {
                klog("esp: data-out fifo timeout st=%x irq=%x", (unsigned)esp_status(), (unsigned)esp_irq());
                return -1;
            }
            __asm__ volatile ("pause");
        }
        esp_irq();
        p += n; left -= n;
        if (left && (esp_status() & ESP_STAT_PMASK) != 0 /* ESP_DOP */) {
            klog("esp: data-out phase lost st=%x left=%u", (unsigned)esp_status(), (unsigned)left);
            return -1;
        }
    }
    return 0;
}

/* Issue a SCSI command with optional data.  Data direction follows the ESP
 * phase reported after the command block has gone out. */
static int scsi_cmd(const uint8_t *cdb, uint8_t cdblen, void *buf, uint32_t bytes, int is_write)
{
    if (select_cmd(cdb, cdblen)) return -1;
    if (bytes) {
        uint8_t phase = esp_status() & ESP_STAT_PMASK;
        if ((!is_write && phase != ESP_DIP) || (is_write && phase != ESP_DOP)) {
            klog("esp: data phase mismatch phase=%x want=%s bytes=%u",
                 (unsigned)phase, is_write ? "out" : "in", (unsigned)bytes);
            return -1;
        }
        if (data_dma(buf, bytes, is_write)) return -1;
    }
    return finish_cmd();
}

int esp_scsi_init(void)
{
    uint8_t bus = 0, slot = 0;
    if (!find_esp(&bus, &slot)) {
        klog("esp: no am53c974 controller");
        return -1;
    }
    uint32_t bar0 = pci_rd32(bus, slot, 0, 0x10);
    if (!(bar0 & 1)) { klog("esp: bar0 is not I/O"); return -1; }
    io_base = (uint16_t)(bar0 & 0xFFFC);
    uint16_t cmd = pci_rd16(bus, slot, 0, 0x04);
    pci_wr16(bus, slot, 0, 0x04, (uint16_t)(cmd | 0x0005));
    klog("esp: am53c974 pci %x:%x io=%x", (unsigned)bus, (unsigned)slot, (unsigned)io_base);

    esp_cmd(ESP_CMD_RC);
    timer_delay_ms(20);
    esp_cmd(ESP_CMD_NULL);
    esp_wr(ESP_CFG1, 0x07);              /* host SCSI ID 7 */
    esp_wr(ESP_CFG2, 0x00);
    esp_wr(ESP_CFG3, 0x00);
    esp_wr(ESP_CFG4, 0x00);
    esp_cmd(ESP_CMD_RS);                 /* reset the SCSI bus once */
    timer_delay_ms(30);
    esp_cmd(ESP_CMD_NULL);

    /* Clear power-on unit attention. */
    uint8_t tur[6];
    memset(tur, 0, sizeof(tur));
    ready = 1;
    scsi_cmd(tur, 6, 0, 0, 0);
    scsi_cmd(tur, 6, 0, 0, 0);

    uint8_t cap[10];
    memset(cap, 0, sizeof(cap));
    cap[0] = 0x25;                       /* READ CAPACITY(10) */
    cap[8] = 8;                          /* allocation length */
    uint32_t data[2] = {0, 0};
    if (scsi_cmd(cap, 10, data, 8, 0)) {
        klog("esp: read capacity failed");
        ready = 0;
        return -1;
    }
    uint8_t *dp = (uint8_t *)data;
    uint32_t last = ((uint32_t)dp[0] << 24) | ((uint32_t)dp[1] << 16) |
           ((uint32_t)dp[2] << 8) | dp[3];
    uint32_t bsize = ((uint32_t)dp[4] << 24) | ((uint32_t)dp[5] << 16) |
                     ((uint32_t)dp[6] << 8) | dp[7];
    if (bsize != 512) {
        klog("esp: block size %u unsupported", (unsigned)bsize);
        ready = 0;
        return -1;
    }
    capacity = last + 1;
    klog("esp: capacity=%u sectors, block=%u", (unsigned)capacity, (unsigned)bsize);
    return 0;
}

static int transfer(uint32_t lba, uint32_t count, void *buf, int write)
{
    if (!count || count > 64) return -1;
    uint8_t cdb[10];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = write ? 0x2A : 0x28;        /* WRITE(10) / READ(10) */
    cdb[2] = (uint8_t)(lba >> 24);
    cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);
    cdb[5] = (uint8_t)lba;
    cdb[7] = (uint8_t)((count >> 8) & 0xFF);
    cdb[8] = (uint8_t)(count & 0xFF);
    return scsi_cmd(cdb, 10, buf, count * 512u, write ? 1 : 0);
}

int esp_scsi_read(uint32_t lba, uint32_t count, void *buf)
{
    uint8_t *p = (uint8_t *)buf;
    while (count) {
        uint32_t n = count > 64 ? 64 : count;
        if (transfer(lba, n, p, 0)) return -1;
        lba += n; count -= n; p += n * 512u;
    }
    return 0;
}

int esp_scsi_write(uint32_t lba, uint32_t count, const void *buf)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (count) {
        uint32_t n = count > 64 ? 64 : count;
        if (transfer(lba, n, (void *)p, 1)) return -1;
        lba += n; count -= n; p += n * 512u;
    }
    return 0;
}

int esp_scsi_flush(void)
{
    uint8_t cdb[10];
    memset(cdb, 0, sizeof(cdb));
    cdb[0] = 0x35;                       /* SYNCHRONIZE CACHE(10) */
    return scsi_cmd(cdb, 10, 0, 0, 0);
}

uint32_t esp_scsi_capacity(void) { return capacity; }
