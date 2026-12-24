#include "kstd.h"
#include "mm.h"
#include "usermode.h"
#include "layout.h"

#define PDE_P   0x001u
#define PDE_RW  0x002u
#define PDE_US  0x004u
#define PDE_PS  0x080u

#define PT_N ((MM_USER_LAST - MM_USER_FIRST) >> 22)     /* 8 page tables */

/* Fixed physical page tables above the 4 MiB kernel window and its 1 MiB bss. */
#define PGDIR_PHYS KERNEL_PGDIR_PHYS
#define PTAB_PHYS  KERNEL_PTAB_PHYS
#define pgdir ((uint32_t *)PGDIR_PHYS)
#define ptab  ((uint32_t (*)[1024])PTAB_PHYS)
static int enabled;

uint32_t mm_page_dir(void) { return (uint32_t)pgdir; }
int mm_enabled(void) { return enabled; }

void mm_init(void)
{
    /* phase 1: identity map the whole 4 GiB with 4 MiB supervisor pages */
    for (uint32_t i = 0; i < 1024; i++)
        pgdir[i] = (i << 22) | PDE_P | PDE_RW | PDE_PS;

    /* phase 2: split 32..64 MiB into 4 KiB pages.  Start with every PTE
       supervisor-only, then hand ring 3 exactly three ranges: the app image
       window, its stack, and the syscall thunk.  The old code set U/S on all
       8 page tables, so one app could read another app's saved slot or any
       other user virtual address. */
    for (uint32_t t = 0; t < PT_N; t++) {
        for (uint32_t i = 0; i < 1024; i++)
            ptab[t][i] = ((MM_USER_FIRST + (t << 22) + (i << 12)) &
                          ~0xFFFu) | PDE_P | PDE_RW;
        pgdir[(MM_USER_FIRST >> 22) + t] = (uint32_t)&ptab[t][0] | PDE_P | PDE_RW | PDE_US;
    }

    /* U/S is per 4 KiB PTE.  PDE U/S only says "this table may contain user
       pages"; the PTE still decides. */
#define USER_MARK(a, n) do { \
        uint32_t _a = (a), _e = (a) + (n); \
        for (uint32_t _p = _a; _p < _e; _p += 0x1000u) { \
            uint32_t _t = (_p - MM_USER_FIRST) >> 22; \
            uint32_t _i = (_p >> 12) & 1023u; \
            ptab[_t][_i] |= PDE_US; \
        } \
    } while (0)
    USER_MARK(APP_BASE, APP_SIZE);
    USER_MARK(USTACK_BOT, USTACK_TOP - USTACK_BOT);
    USER_MARK(SHARED_BASE, SHARED_SIZE);

    __asm__ volatile ("mov %0, %%cr3" : : "r"(pgdir) : "memory");
    uint32_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= 0x10u;                 /* PSE: 4 MiB pages */
    __asm__ volatile ("mov %0, %%cr4" :: "r"(cr4));
    uint32_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= 0x80000000u;           /* PG */
    __asm__ volatile ("mov %0, %%cr0" :: "r"(cr0) : "memory");

    enabled = 1;
    klog("mm: paging on, user-only ranges app %x..%x stack %x..%x",
         (unsigned)APP_BASE, (unsigned)(APP_BASE + APP_SIZE),
         (unsigned)USTACK_BOT, (unsigned)USTACK_TOP);
}
