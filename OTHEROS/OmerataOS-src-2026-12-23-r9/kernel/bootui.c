#include "kstd.h"
#include "gfx.h"
#include "bootui.h"
#include "embedded.h"
#include "timer.h"

/* OmerataOS boot splash ----------------------------------------------------- *
 * Clean logo screen: no log lines, no status text.  The uploaded transparent
 * PNG is pre-encoded by tools/mklogo.py (RLE RGBA) and composited over the
 * dark boot backdrop; a slim progress bar sits at the bottom.
 */

#define BG          RGB(6, 7, 9)
#define WHITE       RGB(255, 255, 255)
#define TRACK       RGB(30, 33, 38)
#define BAR_W       440
#define BAR_H       6

static int progress = 0;
static int logo_w, logo_h, logo_ok;

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void draw_bar(void)
{
    int W = gfx_width(), H = gfx_height();
    int x = (W - BAR_W) / 2;
    int y = H - 104;

    /* plate that erases the previous fill between progress updates */
    gfx_rrect_aa(x - 34, y - 36, BAR_W + 68, 62, 16, BG, 255);

    int fill = (BAR_W - 2) * progress / 100;
    if (progress > 0 && fill < 10) fill = 10;

    gfx_rrect_aa(x, y, BAR_W, BAR_H + 2, 4, WHITE, 22);
    gfx_rrect_aa(x, y + 1, BAR_W, BAR_H, 3, TRACK, 255);
    if (fill > 0) gfx_rrect_aa(x + 1, y + 2, fill, BAR_H - 2, 2, WHITE, 255);
}

static void init_logo(void)
{
    const uint8_t *b = embed_logo_start;
    logo_ok = 0; logo_w = logo_h = 0;
    if (!b || embed_logo_end - embed_logo_start < 8) return;
    if (b[0] != 'O' || b[1] != 'L' || b[2] != 'O' || b[3] != 'G') return;
    logo_w = rd16(b + 4);
    logo_h = rd16(b + 6);
    if (logo_w <= 0 || logo_h <= 0 || logo_w > 2048 || logo_h > 2048) return;
    logo_ok = 1;
}

static void draw_logo(void)
{
    if (!logo_ok) return;
    const uint8_t *p = embed_logo_start + 8;
    const uint8_t *end = embed_logo_end;
    int W = gfx_width(), H = gfx_height();
    int ox = (W - logo_w) / 2;
    int oy = (H - logo_h) / 2 - 24;
    if (oy < 16) oy = 16;

    for (int y = 0; y < logo_h; y++) {
        int x = 0;
        while (x < logo_w) {
            if (p + 6 > end) return;
            int cnt = rd16(p); p += 2;
            uint8_t r = p[0], g = p[1], b = p[2], a = p[3]; p += 4;
            if (cnt <= 0 || x + cnt > logo_w) return;
            if (a == 255) gfx_fill(ox + x, oy + y, cnt, 1, RGB(r, g, b));
            else if (a) gfx_blend(ox + x, oy + y, cnt, 1, RGB(r, g, b), a);
            x += cnt;
        }
    }
}

void bootui_begin(int steps)
{
    (void)steps;
    progress = 0;
    gfx_reset_clip();
    gfx_fill(0, 0, gfx_width(), gfx_height(), BG);
    init_logo();
    draw_logo();
    draw_bar();
    klog("bootui: splash (no log console)");
}

void bootui_step(const char *msg, int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    progress = pct;
    /* Kernel diagnostics stay on the serial console only; the screen shows
       nothing but the logo and the progress bar. */
    klog("boot: %s", msg);
    if (timer_uptime_ms() == 0) return;
    draw_bar();
}

void bootui_status(const char *msg)
{
    (void)msg;
    draw_bar();
}

void bootui_done(void)
{
    progress = 100;
    draw_bar();
    timer_delay_ms(300);
}