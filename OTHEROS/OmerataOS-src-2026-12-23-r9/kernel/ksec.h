#ifndef KSEC_H
#define KSEC_H
#include "kstd.h"

/* Kernel security audit counters (r7).
 *
 * Every hardening check in the kernel reports to one of these buckets so
 * `secstat` and /proc/sec can show, at a glance, that the r7 fixes are
 * actually firing instead of silently papering over bad input. */
enum {
    SEC_EV_BAD_PTR = 0,   /* syscall argument rejected by user_ptr_ok/str_ok  */
    SEC_EV_HEAP_OVF,      /* heap block tail canary overwritten                */
    SEC_EV_HEAP_DFREE,    /* kfree() on an already freed block                 */
    SEC_EV_HEAP_BADFREE,  /* kfree() on a non-heap / corrupt pointer           */
    SEC_EV_EXT4_BAD,      /* malformed ext4 superblock, extent or name         */
    SEC_EV_NET_BAD,       /* malformed IP/TCP packet dropped                   */
    SEC_EV_N
};

void        sec_event(int ev);
uint32_t    sec_get(int ev);
void        sec_reset(void);
const char *sec_ev_name(int ev);
int         sec_format(char *out, int cap);   /* report used by secstat & /proc/sec */
int         sec_selftest(void);               /* user_ptr_ok boundary self-test     */
#endif
