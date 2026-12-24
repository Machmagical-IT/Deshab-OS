#ifndef AHCI_H
#define AHCI_H
#include "kstd.h"

int      ahci_init(void);
uint32_t ahci_capacity(void);
int      ahci_read(uint32_t lba, uint32_t count, void *buf);
int      ahci_write(uint32_t lba, uint32_t count, const void *buf);
int      ahci_flush(void);
const char *ahci_name(void);
int      ahci_atapi_read(uint32_t lba, uint32_t blocks, void *buf);

#endif
