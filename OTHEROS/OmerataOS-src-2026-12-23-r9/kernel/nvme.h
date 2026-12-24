#ifndef NVME_H
#define NVME_H
#include "kstd.h"

int      nvme_init(void);
uint32_t nvme_capacity(void);
int      nvme_read(uint32_t lba, uint32_t count, void *buf);
int      nvme_write(uint32_t lba, uint32_t count, const void *buf);
int      nvme_flush(void);
const char *nvme_name(void);

#endif
