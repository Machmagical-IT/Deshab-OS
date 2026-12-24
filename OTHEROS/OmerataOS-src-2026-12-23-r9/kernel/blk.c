#include "kstd.h"
#include "blk.h"
#include "ata.h"
#include "ahci.h"
#include "nvme.h"
#include "virtio_scsi.h"
#include "esp_scsi.h"
#include "cpu.h"

static int source = BLK_ATA;
static uint32_t nsec = 0;
static spin_t blk_lock = SPIN_INIT;

int blk_init(void)
{
    static uint8_t probe[512] __attribute__((aligned(16)));
    if (virtio_blk_init() == 0 && virtio_blk_read(0, 1, probe) == 0) {
        source = BLK_VIRTIO;
        nsec = virtio_blk_capacity();
        klog("blk: virtio-blk, %u sectors", (unsigned)nsec);
        return BLK_VIRTIO;
    }
    if (nvme_init() == 0 && nvme_read(0, 1, probe) == 0) {
        source = BLK_NVME;
        nsec = nvme_capacity();
        klog("blk: nvme, %u sectors", (unsigned)nsec);
        return BLK_NVME;
    }
    if (virtio_scsi_init() == 0 && virtio_scsi_read(0, 1, probe) == 0) {
        source = BLK_SCSI;
        nsec = virtio_scsi_capacity();
        klog("blk: virtio-scsi, %u sectors", (unsigned)nsec);
        return BLK_SCSI;
    }
    if (esp_scsi_init() == 0 && esp_scsi_read(0, 1, probe) == 0) {
        source = BLK_ESP;
        nsec = esp_scsi_capacity();
        klog("blk: am53c974 esp, %u sectors", (unsigned)nsec);
        return BLK_ESP;
    }
    if (ahci_init() == 0 && ahci_read(0, 1, probe) == 0) {
        source = BLK_AHCI;
        nsec = ahci_capacity();
        klog("blk: %s, %u sectors", blk_name(), (unsigned)nsec);
        return BLK_AHCI;
    }
    source = BLK_ATA;
    nsec = 0;
    klog("blk: ata pio fallback");
    return BLK_ATA;
}

int blk_source(void) { return source; }
const char *blk_name(void)
{
    if (source == BLK_VIRTIO) return "virtio-blk";
    if (source == BLK_NVME)   return "nvme";
    if (source == BLK_SCSI)   return "virtio-scsi";
    if (source == BLK_ESP)    return "am53c974 esp";
    if (source == BLK_AHCI)   return "ahci sata";
    return "ata pio";
}
uint32_t blk_sectors(void) { return nsec; }

/* --- MBR partition view (API 7) -----------------------------------------
   Only the first four primary slots are read.  This is a read-only view for
   ring-3 tools; the installer still writes whole images and never edits the
   table sector by sector. */
typedef struct {
    uint32_t lba, sectors;
    uint8_t type;
} blk_part_t;

#define BLK_MAX_PARTS 4
static blk_part_t parts[BLK_MAX_PARTS];
static int part_cache = -1;

static int parts_load(void)
{
    if (part_cache >= 0) return part_cache;
    part_cache = 0;
    if (!nsec) return 0;
    static uint8_t mbr[512] __attribute__((aligned(16)));
    if (blk_read(0, 1, mbr) != 0) return 0;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return 0;
    int n = 0;
    for (int i = 0; i < BLK_MAX_PARTS; i++) {
        uint8_t *e = mbr + 446 + i * 16;
        uint8_t type = e[4];
        uint32_t lba = *(uint32_t *)(e + 8);
        uint32_t sec = *(uint32_t *)(e + 12);
        if (!type || type == 0xEE || !sec) continue;
        if (lba >= nsec || sec > nsec - lba) continue;
        parts[n].lba = lba;
        parts[n].sectors = sec;
        parts[n].type = type;
        n++;
    }
    part_cache = n;
    return n;
}

int blk_part_count(void) { return parts_load(); }

int blk_part_lba(int index)
{
    int n = parts_load();
    return (index >= 0 && index < n) ? (int)parts[index].lba : -1;
}

int blk_part_sectors(int index)
{
    int n = parts_load();
    return (index >= 0 && index < n) ? (int)parts[index].sectors : -1;
}

int blk_part_type(int index)
{
    int n = parts_load();
    return (index >= 0 && index < n) ? (int)parts[index].type : -1;
}


/* Reject any request that would walk off the end of the selected device.
   Installer and ext4 both go through here, so a bad LBA can never turn into
   a silent overwrite of the boot sector or a wrap past sector 0. */
static int blk_range_ok(uint32_t lba, uint8_t count)
{
    if (!count) return 1;
    if (!nsec || lba >= nsec || (uint32_t)count > nsec - lba) {
        klog("blk: out of range lba=%u count=%u sectors=%u",
             (unsigned)lba, (unsigned)count, (unsigned)nsec);
        return 0;
    }
    return 1;
}

/* One drive, one controller: every access is serialised so a worker thread
   on an AP cannot interleave a PIO transfer with the desktop's ext4 read. */
int blk_read(uint32_t lba, uint8_t count, void *buf)
{
    if (!buf || !blk_range_ok(lba, count)) return -1;
    uint32_t f = cpu_irq_save();
    spin_lock(&blk_lock);
    int rc;
    if (source == BLK_VIRTIO) rc = virtio_blk_read(lba, count, buf);
    else if (source == BLK_NVME) rc = nvme_read(lba, count, buf);
    else if (source == BLK_SCSI) rc = virtio_scsi_read(lba, count, buf);
    else if (source == BLK_ESP) rc = esp_scsi_read(lba, count, buf);
    else if (source == BLK_AHCI) rc = ahci_read(lba, count, buf);
    else rc = ata_read_sectors(lba, count, buf);
    spin_unlock(&blk_lock);
    cpu_flags_restore(f);
    return rc;
}

int blk_write(uint32_t lba, uint8_t count, const void *buf)
{
    if (!buf || !blk_range_ok(lba, count)) return -1;
    uint32_t f = cpu_irq_save();
    spin_lock(&blk_lock);
    int rc;
    if (source == BLK_VIRTIO) rc = virtio_blk_write(lba, count, (void *)buf);
    else if (source == BLK_NVME) rc = nvme_write(lba, count, buf);
    else if (source == BLK_SCSI) rc = virtio_scsi_write(lba, count, buf);
    else if (source == BLK_ESP) rc = esp_scsi_write(lba, count, buf);
    else if (source == BLK_AHCI) rc = ahci_write(lba, count, buf);
    else rc = ata_write_sectors(lba, count, buf);
    spin_unlock(&blk_lock);
    cpu_flags_restore(f);
    return rc;
}


int blk_flush(void)
{
    uint32_t f = cpu_irq_save();
    spin_lock(&blk_lock);
    int rc = 0;
    if (source == BLK_NVME) rc = nvme_flush();
    else if (source == BLK_SCSI) rc = virtio_scsi_flush();
    else if (source == BLK_ESP) rc = esp_scsi_flush();
    else if (source == BLK_AHCI) rc = ahci_flush();
    /* virtio-blk legacy queue has no data-less flush descriptor in this
       driver; its writes are already synchronous at the QEMU backend. */
    spin_unlock(&blk_lock);
    cpu_flags_restore(f);
    return rc;
}
