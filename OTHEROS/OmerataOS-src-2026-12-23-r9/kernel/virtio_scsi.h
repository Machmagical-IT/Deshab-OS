#ifndef VIRTIO_SCSI_H
#define VIRTIO_SCSI_H
#include "kstd.h"

int  virtio_scsi_init(void);
uint32_t virtio_scsi_capacity(void);
int  virtio_scsi_read(uint32_t lba, uint32_t count, void *buf);
int  virtio_scsi_write(uint32_t lba, uint32_t count, const void *buf);
int  virtio_scsi_flush(void);

#endif
