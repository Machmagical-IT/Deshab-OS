#ifndef ATA_H
#define ATA_H
#include "kstd.h"

int ata_read_sectors(uint32_t lba, uint8_t count, void *buf);
int ata_write_sectors(uint32_t lba, uint8_t count, const void *buf);
int atapi_read_blocks(uint32_t lba, uint32_t count, void *buf);

int ata_init(void);
int atapi_init(void);

#endif
