#ifndef ESP_SCSI_H
#define ESP_SCSI_H
#include "kstd.h"

int esp_scsi_init(void);
uint32_t esp_scsi_capacity(void);
int esp_scsi_read(uint32_t lba, uint32_t count, void *buf);
int esp_scsi_write(uint32_t lba, uint32_t count, const void *buf);
int esp_scsi_flush(void);

#endif
