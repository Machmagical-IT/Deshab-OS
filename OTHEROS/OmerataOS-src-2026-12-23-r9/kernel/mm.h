#ifndef MM_H
#define MM_H
#include "kstd.h"

/* 32-bit two-level paging.
   0..32 MiB is mapped with 4 MiB supervisor pages (kernel code, heap, boot
   stack), 32..64 MiB is split into 4 KiB pages with U/S=1 so a ring-3 app can
   own its image, its stack and the shared syscall page.  Everything above is
   identity-mapped again with 4 MiB supervisor pages (lapic, framebuffer). */
#define MM_USER_FIRST  0x02000000u
#define MM_USER_LAST   0x04000000u

void   mm_init(void);
int    mm_enabled(void);
uint32_t mm_page_dir(void);

#endif
