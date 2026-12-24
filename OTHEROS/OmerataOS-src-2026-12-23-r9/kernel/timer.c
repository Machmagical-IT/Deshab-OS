#include "kstd.h"
#include "cpu.h"
#include "irq.h"
#include "timer.h"
#include "smp.h"
#include "settings.h"

static volatile uint32_t ticks = 0;

static int t_hour = 12, t_min = 0, t_sec = 0;
static int t_day = 1, t_month = 1, t_year = 2026;
static int tz_min = 480;              /* local offset from UTC, minutes */

static uint8_t cmos_read(uint8_t reg)
{
    outb(0x70, reg);
    io_wait();
    return inb(0x71);
}

static int bcd_to_bin(uint8_t v) { return (v & 0x0F) + ((v >> 4) * 10); }

static int is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static int days_in_month(int mo, int y)
{
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (mo < 1 || mo > 12) return 31;
    return (mo == 2 && is_leap(y)) ? 29 : d[mo - 1];
}

/* The RTC frame is UTC.  Keep the CMOS minute as the source of truth and
   move the displayed fields by the configured offset; the date rolls with
   it so a UTC+8 machine shows the new day at 00:00 local, not 08:00. */
static void normalize_date(void)
{
    while (t_day > days_in_month(t_month, t_year)) {
        t_day -= days_in_month(t_month, t_year);
        if (++t_month > 12) { t_month = 1; t_year++; }
    }
    while (t_day < 1) {
        if (--t_month < 1) { t_month = 12; t_year--; }
        t_day += days_in_month(t_month, t_year);
    }
}

static void shift_minutes(int delta)
{
    t_min += delta;
    while (t_min >= 60) { t_min -= 60; t_hour++; }
    while (t_min < 0)  { t_min += 60; t_hour--; }
    while (t_hour >= 24) { t_hour -= 24; t_day++; }
    while (t_hour < 0)  { t_hour += 24; t_day--; }
    normalize_date();
}

void timer_set_timezone(int minutes)
{
    if (minutes < -720 || minutes > 840) return;
    int delta = minutes - tz_min;
    tz_min = minutes;
    if (delta) shift_minutes(delta);
}

static void rtc_read(void)
{
    /* Hardened for the phone-side qemu builds: the update-in-progress bit can
       stay set forever there, so every wait is bounded, the chip is probed
       first, the frame is read twice, and anything implausible is dropped
       instead of being trusted. Boot must never stall on CMOS. */
    uint8_t probe1 = cmos_read(0x0A);
    uint8_t probe2 = cmos_read(0x0A);
    if (probe1 == 0xFF && probe2 == 0xFF) {
        klog("rtc: no cmos chip (0xff), default clock");
        return;
    }

    uint8_t busy = probe2;
    for (uint32_t spin = 0; spin < 2000u; spin++) {
        if (!(cmos_read(0x0A) & 0x80)) { busy = 0; break; }
        busy = 1;
    }
    if (busy)
        klog("rtc: update bit stuck, reading frame anyway");

    uint8_t b = cmos_read(0x0B);
    int binary = b & 0x04;
    int is24   = b & 0x02;

    for (int pass = 0; pass < 2; pass++) {
        uint8_t sec  = cmos_read(0x00);
        uint8_t min  = cmos_read(0x02);
        uint8_t hour = cmos_read(0x04);
        uint8_t pm   = hour & 0x80;
        uint8_t day  = cmos_read(0x07);
        uint8_t mon  = cmos_read(0x08);
        uint8_t yr   = cmos_read(0x09);

        if (!binary) {
            sec  = (uint8_t)bcd_to_bin(sec);
            min  = (uint8_t)bcd_to_bin(min);
            hour = (uint8_t)bcd_to_bin(hour & 0x7F);
            day  = (uint8_t)bcd_to_bin(day);
            mon  = (uint8_t)bcd_to_bin(mon);
            yr   = (uint8_t)bcd_to_bin(yr);
        } else {
            hour &= 0x7F;
        }
        if (!is24) {
            if (hour > 12) hour = 12;
            if (pm && hour != 12) hour += 12;
            if (!pm && hour == 12) hour = 0;
        }

        if (sec > 59 || min > 59 || hour > 23 || day < 1 || day > 31 ||
            mon < 1 || mon > 12) {
            klog("rtc: implausible cmos frame (%x-%x-%x), keeping defaults",
                 mon, day, yr);
            return;
        }
        t_sec = sec; t_min = min; t_hour = hour;
        t_day = day; t_month = mon;
        t_year = 2000 + yr;
        if (pass == 0) io_wait();
    }
    tz_min = gset.tz_min;
    shift_minutes(tz_min);
    klog("rtc: local wall clock %d-%02d-%02d %02d:%02d", t_year, t_month, t_day, t_hour, t_min);
}

static void pit_init(uint32_t hz)
{
    uint32_t divisor = 1193182 / hz;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
}

void timer_init(void)
{
    __asm__ volatile ("cli");
    klog("timer: enter");
    __asm__ volatile ("fnclex");
    /* The cmos path is fully hardened above: a missing chip is detected by a
       0xff probe, the update-in-progress wait is bounded, the frame is read
       twice and implausible values are dropped, so boot never stalls here. */
    rtc_read();
    outb(0x21, inb(0x21) | 1);
    pit_init(100);
    outb(0x21, inb(0x21) & ~1);
    klog("timer: pit done");
    klog("timer: PIT 100Hz, RTC %d:%d:%d %d/%d/%d",
         t_hour, t_min, t_sec, t_day, t_month, t_year);
    __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'X'), "d"(0x3F8));
    __asm__ volatile ("sti");
    __asm__ volatile("outb %0,%%dx" :: "a"((unsigned char)'Y'), "d"(0x3F8));
}

uint32_t timer_ticks(void)     { return ticks; }
uint32_t timer_uptime_ms(void) { return ticks * 10; }
uint32_t timer_uptime_s(void)  { return ticks / 100; }

static uint16_t pit_read0_locked(void)
{
    outb(0x43, 0x00);
    uint8_t lo = inb(0x40);
    uint8_t hi = inb(0x40);
    return (uint16_t)(((uint16_t)hi << 8) | lo);
}

/* The PIT latch sequence is a two-byte read from a single shared counter, so
   several cores polling it at once would interleave and corrupt the deltas.
   One short spinlock makes the busy wait safe on every core. */
static spin_t pit_lock = SPIN_INIT;
static uint16_t pit_read0(void)
{
    uint32_t f = cpu_irq_save();
    spin_lock(&pit_lock);
    uint16_t v = pit_read0_locked();
    spin_unlock(&pit_lock);
    cpu_flags_restore(f);
    return v;
}

/* Busy wait on PIT channel 0. Works even when IRQs are masked or an AP owns
   the tick, which is essential during early UHCI enumeration in plan A. */
/* The PIT counter is the only timebase used for delays, and on a few
   phone-side qemu builds channel 0 never counts down once the RTC has been
   read: pit_read0() keeps returning the same value, got stays 0 and the busy
   wait spins forever. That is the "hangs right after the clock is read"
   symptom. Every wait is therefore capped, and a stalled counter makes the
   whole kernel fall back to a pure spin delay instead of locking up. */
static int pit_live = 1;

static void spin_delay_ms(uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++)
        for (uint32_t j = 0; j < 2000u; j++)
            __asm__ volatile ("pause");
}

/* Sleep on the tick interrupt instead of spinning on the PIT counter. The
   probe threads used to busy-wait here and ate most of the CPU, which made a
   desktop repaint take seconds. hlt parks the core until the next IRQ. */
void timer_sleep_ms(uint32_t ms)
{
    uint32_t f = cpu_irq_save();
    int irqs_were_on = (f & 0x200) != 0;
    cpu_flags_restore(f);
    if (!irqs_were_on || !pit_live) { timer_delay_ms(ms); return; }
    uint32_t t0 = ticks;
    uint32_t want = (ms + 9u) / 10u;
    if (!want) want = 1u;
    while ((uint32_t)(ticks - t0) < want) hlt();
}

void timer_delay_ms(uint32_t ms)
{
    if (!pit_live) { spin_delay_ms(ms); return; }

    while (ms) {
        uint32_t chunk = ms > 15 ? 15 : ms;
        uint32_t need = chunk * 1193u;      /* 1.193182 MHz PIT */
        uint16_t last = pit_read0();
        uint32_t got = 0, spins = 0;
        while (got < need) {
            uint16_t now = pit_read0();
            got += (uint16_t)(last - now);  /* counter counts down */
            last = now;
            if (++spins > 200000u) {
                pit_live = 0;
                klog("timer: pit counter stalled, spin fallback");
                spin_delay_ms(ms);
                return;
            }
        }
        ms -= chunk;
    }
}

void timer_irq(void)
{
    extern void uhci_poll(void);
    extern void xhci_poll(void);
    if (!smp_is_bsp()) return;   /* PIC IRQ0 stays BSP-owned */
    ticks++;
    uhci_poll();
    xhci_poll();
    if (ticks % 100 == 0) {
        t_sec++;
        if (t_sec >= 60) { t_sec = 0; t_min++;
            if (t_min >= 60) { t_min = 0; t_hour++;
                if (t_hour >= 24) { t_hour = 0; t_day++; normalize_date(); } } }
    }
    /* keep every core on the same 10 ms scheduling grid */
    smp_ipi_all(0x30);
}

int timer_timezone(void) { return tz_min; }
void time_now(int *h, int *m, int *s) { *h = t_hour; *m = t_min; *s = t_sec; }
void date_now(int *d, int *mo, int *y) { *d = t_day; *mo = t_month; *y = t_year; }

/* UTC seconds since 1970-01-01 from the wall clock (local fields minus tz). */
uint32_t timer_epoch(void)
{
    int d, mo, y, h, mi, s;
    date_now(&d, &mo, &y);
    time_now(&h, &mi, &s);
    int yy = y - (mo <= 2 ? 1 : 0);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153u * (unsigned)(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    long days = (long)era * 146097L + (long)doe - 719468L;
    long secs = days * 86400L + (long)h * 3600L + (long)mi * 60L + (long)s
              - (long)tz_min * 60L;
    return secs > 0 ? (uint32_t)secs : 0u;
}
