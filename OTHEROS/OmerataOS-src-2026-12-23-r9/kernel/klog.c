/* Kernel log ring.
 *
 * serial_putc() feeds every character here before it hits the UART, so the
 * log is a byte-for-byte copy of the boot console.  A timestamp prefix is
 * synthesised at each line start once the timer is alive; before that the
 * prefix reads 0.000, which is exactly what the console showed. */
#include "klog.h"
#include "timer.h"

#define KLOG_CAP 16384

static char     ring[KLOG_CAP];
static uint32_t k_head;              /* total bytes ever appended        */
static int      k_line_start = 1;
static int      k_time_ok;

void klog_init(void)
{
    for (uint32_t i = 0; i < KLOG_CAP; i++) ring[i] = 0;
    k_head = 0;
    k_line_start = 1;
    k_time_ok = 0;
}

void klog_time_ready(void) { k_time_ok = 1; }

static void raw_put(char c)
{
    ring[k_head % KLOG_CAP] = c;
    k_head++;
}

static void put_prefix(void)
{
    uint32_t ms = k_time_ok ? timer_uptime_ms() : 0;
    uint32_t sec = ms / 1000u, fr = ms % 1000u;
    char db[8]; int dn = 0;
    if (!sec) db[dn++] = '0';
    else { uint32_t v = sec; while (v && dn < 7) { db[dn++] = (char)('0' + v % 10); v /= 10; } }
    raw_put('[');
    for (int i = dn; i < 4; i++) raw_put(' ');
    for (int i = dn - 1; i >= 0; i--) raw_put(db[i]);
    raw_put('.');
    raw_put((char)('0' + (fr / 100) % 10));
    raw_put((char)('0' + (fr / 10) % 10));
    raw_put((char)('0' + fr % 10));
    raw_put(']');
    raw_put(' ');
}

void klog_capture(char c)
{
    if (c == '\n') {
        raw_put('\n');
        k_line_start = 1;
        return;
    }
    if (k_line_start) {
        put_prefix();
        k_line_start = 0;
    }
    raw_put(c);
}

uint32_t klog_bytes(void)
{
    return k_head < KLOG_CAP ? k_head : KLOG_CAP;
}

int klog_read(char *out, int max)
{
    uint32_t avail = klog_bytes();
    if (!out || max <= 1 || !avail) { if (out) out[0] = 0; return 0; }
    uint32_t take = avail;
    if ((int)take > max - 1) take = (uint32_t)(max - 1);
    uint32_t start = (k_head - take) % KLOG_CAP;
    uint32_t i = 0, p = start;
    /* never start mid-line: skip to the first newline if we truncated */
    if (take < avail) {
        while (i < take && ring[p] != '\n') { i++; p = (p + 1) % KLOG_CAP; }
        if (i < take) { i++; p = (p + 1) % KLOG_CAP; }
    }
    uint32_t n = 0;
    while (i < take && n < (uint32_t)(max - 1)) {
        out[n++] = ring[p];
        p = (p + 1) % KLOG_CAP;
        i++;
    }
    out[n] = 0;
    return (int)n;
}

void klog_clear(void)
{
    k_head = 0;
    k_line_start = 1;
}
