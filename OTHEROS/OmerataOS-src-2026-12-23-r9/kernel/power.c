#include "kstd.h"
#include "power.h"

static volatile int sleep_req;

void power_off(void)
{
    klog("power: S5 requested");
    /* QEMU/Bochs ACPI PM1a_CNT: SLP_TYP=5 (soft off) plus SLP_EN */
    outw(0x604, 0x2000);
    outw(0xB004, 0x2000);
    outw(0x4004, 0x3400);      /* VirtualBox */
    klog("power: no ACPI answer, parking the CPU");
    for (;;) hlt();
}

void power_reboot(void)
{
    klog("power: reboot via 8042 pulse");
    outb(0x64, 0xFE);
    for (;;) hlt();
}

void power_sleep_request(void) { sleep_req = 1; }

int power_sleep_take(void)
{
    int r = sleep_req;
    sleep_req = 0;
    return r;
}
