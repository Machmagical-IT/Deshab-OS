#include "kstd.h"
#include "ata.h"
#include "ahci.h"

static uint16_t ata_io = 0x1F0;
static uint16_t ata_ctrl = 0x3F6;
static uint8_t  ata_sel = 0xE0;

#define REG_DATA     0
#define REG_SECCOUNT 2
#define REG_LBA0     3
#define REG_LBA1     4
#define REG_LBA2     5
#define REG_HDDEVSEL 6
#define REG_STATUS   7
#define REG_COMMAND  7

#define STATUS_ERR 0x01
#define STATUS_DRQ 0x08
#define STATUS_BSY 0x80

static void ata_delay400(void)
{
    for (int i = 0; i < 4; i++) inb(ata_ctrl);
}

static int ata_poll(void)
{
    for (uint32_t i = 0; i < 2000000; i++) {
        uint8_t st = inb(ata_io + REG_STATUS);
        if (st & STATUS_ERR) return -1;
        if (!(st & STATUS_BSY) && (st & STATUS_DRQ)) return 0;
    }
    return -2;
}

int ata_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    if (!count) return 0;

    outb(ata_io + REG_HDDEVSEL, (uint8_t)(ata_sel | ((lba >> 24) & 0x0F)));
    ata_delay400();
    outb(ata_io + REG_SECCOUNT, count);
    outb(ata_io + REG_LBA0, (uint8_t)(lba & 0xFF));
    outb(ata_io + REG_LBA1, (uint8_t)((lba >> 8) & 0xFF));
    outb(ata_io + REG_LBA2, (uint8_t)((lba >> 16) & 0xFF));
    outb(ata_io + REG_COMMAND, 0x20);

    uint16_t *p = (uint16_t*)buf;
    for (uint8_t s = 0; s < count; s++) {
        if (ata_poll() != 0) return -1;
        for (int i = 0; i < 256; i++) *p++ = inw(ata_io + REG_DATA);
        ata_delay400();
    }
    return 0;
}

static int ata_wait_idle(void)
{
    for (uint32_t i = 0; i < 4000000; i++) {
        uint8_t st = inb(ata_io + REG_STATUS);
        if (st & STATUS_ERR) return -1;
        if (!(st & STATUS_BSY)) return 0;
    }
    return -2;
}

int ata_write_sectors(uint32_t lba, uint8_t count, const void *buf)
{
    if (!count) return 0;

    outb(ata_io + REG_HDDEVSEL, (uint8_t)(ata_sel | ((lba >> 24) & 0x0F)));
    ata_delay400();
    outb(ata_io + REG_SECCOUNT, count);
    outb(ata_io + REG_LBA0, (uint8_t)(lba & 0xFF));
    outb(ata_io + REG_LBA1, (uint8_t)((lba >> 8) & 0xFF));
    outb(ata_io + REG_LBA2, (uint8_t)((lba >> 16) & 0xFF));
    outb(ata_io + REG_COMMAND, 0x30);

    const uint16_t *p = (const uint16_t *)buf;
    for (uint8_t s = 0; s < count; s++) {
        int pr = ata_poll();
        if (pr != 0) {
            klog("ata: write poll=%d status=%x lba=%u", pr, inb(ata_io + REG_STATUS), lba + s);
            return -1;
        }
        for (int i = 0; i < 256; i++) outw(ata_io + REG_DATA, p[i]);
        p += 256;
        /* the drive keeps BSY set while it commits the sector: wait for it
           before issuing the next command, otherwise it gets dropped */
        if (ata_wait_idle() != 0) return -1;
    }
    return 0;
}




/* SeaBIOS can leave the PIIX IDE function with its I/O decode disabled when
   it boots straight from the CD and never touches the primary channel.  ATA
   then reads 0x1F0 as 0x00/0xFF even though QEMU has a disk attached. */
static uint32_t ide_pci_read(uint8_t slot, uint8_t fn, uint8_t off)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    return inl(0xCFC);
}
static void ide_pci_write(uint8_t slot, uint8_t fn, uint8_t off, uint32_t v)
{
    outl(0xCF8, 0x80000000u | ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFC));
    outl(0xCFC, v);
}
static void ide_pci_enable(void)
{
    for (uint8_t slot = 0; slot < 32; slot++) {
        for (uint8_t fn = 0; fn < 8; fn++) {
            uint32_t id = ide_pci_read(slot, fn, 0);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            uint32_t cls = ide_pci_read(slot, fn, 8);
            if ((cls >> 16) != 0x0101) continue;
            uint32_t cmd = ide_pci_read(slot, fn, 4);
            ide_pci_write(slot, fn, 4, cmd | 0x5);   /* I/O space + bus master */
            klog("ata: ide pci %d:%d cmd %x -> %x", slot, fn, cmd, cmd | 0x5);
            continue;
        }
    }
}

int ata_init(void)
{
    ide_pci_enable();
    static const uint16_t ios[2]   = { 0x1F0, 0x170 };
    static const uint16_t ctrls[2] = { 0x3F6, 0x376 };
    for (int c = 0; c < 2; c++) {
        for (int s = 0; s < 2; s++) {
            uint8_t sel = s ? 0xF0 : 0xE0;
            ata_io = ios[c]; ata_ctrl = ctrls[c]; ata_sel = sel;
            outb(ata_ctrl, 0x04); ata_delay400();
            outb(ata_ctrl, 0x00); ata_delay400();
            outb(ata_io + REG_HDDEVSEL, sel); ata_delay400();
            uint8_t st = inb(ata_io + REG_STATUS);
            klog("ata: probe ch=%d sel=%x st=%x", c, sel, st);
            if (st == 0x00 || st == 0xFF) continue;
            outb(ata_io + REG_COMMAND, 0xEC);          /* IDENTIFY DEVICE */
            int pr = ata_poll();
            klog("ata: identify ch=%d sel=%x pr=%d st=%x", c, sel, pr, inb(ata_io + REG_STATUS));
            if (pr != 0) continue;
            uint16_t sig0 = inw(ata_io + REG_DATA);
            uint16_t sig1 = inw(ata_io + REG_DATA);
            for (int i = 0; i < 254; i++) (void)inw(ata_io + REG_DATA);
            klog("ata: dev ch=%d sel=%x sig=%x%x", c, sel, sig1, sig0);
            if (sig0 == 0x0000 && sig1 == 0x0000) return 0;   /* real ATA disk */
        }
    }
    klog("ata: no disk on primary/secondary");
    return -1;
}

/* -------------------------------------------------------------------------
   ATAPI CD-ROM (secondary IDE master).  The ISO installer boot path uses this
   to stream the full, uncompressed system image off the CD and write it to the
   target disk.
   ------------------------------------------------------------------------- */
#define CD_IO   0x170
#define CD_CTRL 0x376

static int cd_wait(int want_drq)
{
    for (uint32_t i = 0; i < 8000000; i++) {
        uint8_t st = inb(CD_IO + 7);
        if (st & 0x01) return -1;
        if (want_drq) { if (st & 0x08) return 0; }
        else if (!(st & 0x80)) return 0;
    }
    return -2;
}
int atapi_init(void)
{
    outb(CD_IO + 6, 0xA0);
    for (int k = 0; k < 4; k++) inb(CD_CTRL);
    outb(CD_IO + 4, 0); outb(CD_IO + 5, 0);
    outb(CD_IO + 7, 0xA1);              /* IDENTIFY PACKET DEVICE */
    if (cd_wait(1) != 0) { klog("atapi: identify status=%x", inb(CD_IO+7)); return -1; }
    uint16_t id0=0,id1=0,id126=0,id127=0;
    for (int i = 0; i < 256; i++) { uint16_t w = inw(CD_IO); if(i==0) id0=w; else if(i==1) id1=w; else if(i==126) id126=w; else if(i==127) id127=w; }
    if (cd_wait(0) != 0) { klog("atapi: identify done status=%x", inb(CD_IO+7)); return -1; }
    klog("atapi: identified");
    return 0;
}


int atapi_read_blocks(uint32_t lba, uint32_t count, void *buf)
{
    /* AHCI-only machines (q35, most post-2010 laptops) expose no legacy
       0x170 ATAPI window.  Route the packet to the AHCI port instead. */
    if (inb(CD_IO + 7) == 0xFF) {
        uint8_t *p = (uint8_t *)buf;
        while (count) {
            uint32_t n = 1;  /* one ATAPI sector per command; QEMU AHCI
                                multi-sector DMA is not reliable here */
            if (ahci_atapi_read(lba, n, p) != 0) return -1;
            lba += n; p += n * 2048; count -= n;
        }
        return 0;
    }
    uint8_t *out = (uint8_t *)buf;
    for (uint32_t b = 0; b < count; b++) {
        if (cd_wait(0) != 0) { klog("atapi: pre status=%x", inb(CD_IO+7)); return -1; }
        outb(CD_IO + 6, 0xA0);
        for (int k = 0; k < 4; k++) inb(CD_CTRL);
        outb(CD_IO + 2, 0);
        outb(CD_IO + 4, 0x00);
        outb(CD_IO + 5, 0x08);          /* byte count limit = 2048 */
        outb(CD_IO + 7, 0xA0);
        if (cd_wait(1) != 0) { klog("atapi: cmd status=%x", inb(CD_IO+7)); return -2; }
        uint8_t pkt[12] = { 0,0,0,0,0,0,0,0,0,0,0,0 };
        pkt[0] = 0x28;                    /* READ(10) */
        pkt[2] = (uint8_t)((lba >> 24) & 0xFF);
        pkt[3] = (uint8_t)((lba >> 16) & 0xFF);
        pkt[4] = (uint8_t)((lba >> 8) & 0xFF);
        pkt[5] = (uint8_t)(lba & 0xFF);
        pkt[7] = 0; pkt[8] = 1;
        uint16_t pw[6];
        for (int i = 0; i < 6; i++) pw[i] = (uint16_t)pkt[i*2] | ((uint16_t)pkt[i*2+1] << 8);
        __asm__ volatile("rep outsw" : : "d"(CD_IO), "S"(pw), "c"(6) : "memory");
        for (uint32_t i = 0; i < 100000; i++) { uint8_t st = inb(CD_IO+7); if (st & 0x80) break; }
        for (int k = 0; k < 16; k++) inb(CD_CTRL);
        if (cd_wait(1) != 0) {
            klog("atapi: pkt status=%x", inb(CD_IO+7));
            uint8_t sp[12]={3,0,0,0,18,0,0,0,0,0,0,0}; uint16_t sw[6];
            uint16_t sense[9];
            outb(CD_IO+6,0xA0); for(int k=0;k<4;k++) inb(CD_CTRL);
            outb(CD_IO+2,0); outb(CD_IO+4,0); outb(CD_IO+5,0); outb(CD_IO+7,0xA0);
            if(cd_wait(1)!=0) { klog("atapi: sense cmd=%x",inb(CD_IO+7)); return -3; }
            for(int i=0;i<6;i++) sw[i]=(uint16_t)sp[2*i]|((uint16_t)sp[2*i+1]<<8);
            __asm__ volatile("rep outsw"::"d"(CD_IO),"S"(sw),"c"(6):"memory");
            if(cd_wait(1)!=0) { klog("atapi: sense drq=%x",inb(CD_IO+7)); return -3; }
            for(int i=0;i<9;i++) sense[i]=inw(CD_IO);
            klog("atapi: sense key=%x asc=%x ascq=%x", sense[1]&15, sense[6]&255, sense[7]&255);
            return -3;
        }
        uint16_t *p = (uint16_t *)out;
        for (int i = 0; i < 1024; i++) p[i] = inw(CD_IO);
        if (cd_wait(0) != 0) { klog("atapi: done status=%x", inb(CD_IO+7)); return -4; }
        out += 2048;
        lba++;
    }
    return 0;
}
