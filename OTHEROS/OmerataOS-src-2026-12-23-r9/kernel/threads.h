#ifndef THREADS_H
#define THREADS_H
#include "kstd.h"

/* kernel worker threads started before the desktop comes up */
void threads_start(void);
uint32_t threads_clock_ticks(void);
uint32_t threads_ipi_rounds(void);
uint32_t threads_disk_reads(void);

#endif
