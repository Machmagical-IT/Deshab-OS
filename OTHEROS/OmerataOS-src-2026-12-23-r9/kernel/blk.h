#ifndef BLK_H
#define BLK_H
#include "kstd.h"

/* Block device abstraction: the ext4 driver talks to this, not to a specific
 * controller.  At boot we prefer virtio-blk (if a device is present) and fall
 * back to the legacy ATA PIO path. */

#define BLK_ATA    0
#define BLK_VIRTIO 1
#define BLK_AHCI   2
#define BLK_NVME   3
#define BLK_SCSI   4
#define BLK_ESP    5

int  blk_init(void);
int  blk_source(void);
const char *blk_name(void);
uint32_t blk_sectors(void);

/* MBR partition view (API 7): ordinal slots, not raw table indices. */
int blk_part_count(void);
int blk_part_lba(int index);
int blk_part_sectors(int index);
int blk_part_type(int index);

int blk_read(uint32_t lba, uint8_t count, void *buf);
int blk_write(uint32_t lba, uint8_t count, const void *buf);
int blk_flush(void);

/* Am53C974 ESP SCSI */
int esp_scsi_init(void);
int esp_scsi_read(uint32_t lba, uint32_t count, void *buf);
int esp_scsi_write(uint32_t lba, uint32_t count, const void *buf);

/* virtio-blk (legacy PCI interface, device id 0x1001) */
int  virtio_blk_init(void);
uint32_t virtio_blk_capacity(void);
int  virtio_blk_read(uint32_t lba, uint32_t count, void *buf);
int  virtio_blk_write(uint32_t lba, uint32_t count, const void *buf);

#endif
