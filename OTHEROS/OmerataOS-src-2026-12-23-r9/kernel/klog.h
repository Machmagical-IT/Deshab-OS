#ifndef KLOG_H
#define KLOG_H
#include "kstd.h"

/* In-RAM kernel log: every byte the serial console prints is mirrored into a
   16 KiB ring, so `dmesg` and /proc/kmsg can show the boot trace long after
   the terminal that saw it is gone. */
void     klog_init(void);
void     klog_time_ready(void);      /* call once the PIT is ticking */
void     klog_capture(char c);       /* fed by serial_putc */
uint32_t klog_bytes(void);           /* bytes currently stored */
int      klog_read(char *out, int max);
void     klog_clear(void);

#endif
