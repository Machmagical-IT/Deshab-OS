#ifndef POWER_H
#define POWER_H
#include "kstd.h"

/* System power state.  Sleep is handled by the desktop (screen off plus hlt,
   any key or click wakes it); this module owns the irreversible transitions. */
void power_off(void);          /* ACPI S5 when the chipset answers, else park */
void power_reboot(void);
void power_sleep_request(void);/* ask the desktop to blank and park           */
int  power_sleep_take(void);   /* 1 once, then clears the request             */

#endif
