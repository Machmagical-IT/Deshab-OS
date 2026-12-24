#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "app.h"
#include "icons.h"
#include "drivers.h"
#include "gui.h"

/* ------------------------------------------------------------------ paint */
#define STROKE_MAX 6000
typedef struct { int x, y, r; uint32_t c; } stroke_t;
static stroke_t *strokes;
static int stroke_n;
static int paint_color, paint_brush, paint_erase, paint_dirty_last = -1;

static const uint32_t pal[12] = {
    0x1C1C1E, 0x0A84FF, 0x30D158, 0xFF9F0A, 0xFF375F, 0xBF5AF2,
    0xFFD60A, 0x64D2FF, 0x8E8E93, 0xFFFFFF, 0xA2845E, 0x34C759
};



static void paint_init(void)
{
    stroke_n = 0; paint_color = 1; paint_brush = 3; paint_erase = 0;
    if (!strokes) strokes = (stroke_t *)kmalloc(STROKE_MAX * sizeof(stroke_t));
}

static void stamp(int x, int y)
{
    if (!strokes || stroke_n >= STROKE_MAX) return;
    strokes[stroke_n].x = x;
    strokes[stroke_n].y = y;
    strokes[stroke_n].r = paint_brush;
    strokes[stroke_n].c = paint_erase ? 0xFFFFFF : pal[paint_color];
    stroke_n++;
}

static void paint_draw(int x, int y, int w, int h)
{
    int cw = w - 24, ch = h - 70;
    int ox = x + 12, oy = y + 58;

    gfx_text(x + 14, y + 8, "画板", C_ACCENT, 1);
    gfx_text(x + 86, y + 8, "拖动绘制", C_TEXT_FAINT, 1);

    /* toolbar: 12 swatches, three brush sizes, eraser, clear */
    for (int i = 0; i < 12; i++) {
        int sx = x + 14 + i * 21, sy = y + 30;
        gfx_circle_aa(sx + 7, sy + 7, 7, pal[i], 255);
        gfx_circle_aa(sx + 7, sy + 7, 7, 0x000000, 40);
        if (i == paint_color && !paint_erase)
            gfx_border_aa(sx - 2, sy - 2, 18, 18, 9, C_ACCENT, 255);
    }
    int sizes[3] = { 2, 4, 7 };
    for (int i = 0; i < 3; i++) {
        int bx = x + 284 + i * 30;
        int sel = (paint_brush == sizes[i] && !paint_erase);
        if (sel) gfx_rrect_aa(bx - 3, y + 26, 26, 26, 7, C_ACCENT_PALE, 255);
        gfx_circle_aa(bx + 10, y + 39, sizes[i], 0x1C1C1E, 255);
    }
    int er = paint_erase;
    if (er) gfx_rrect_aa(x + 384, y + 26, 62, 26, 8, C_ACCENT_PALE, 255);
    gfx_text(x + 396, y + 35, "橡皮", er ? C_ACCENT : C_TEXT_DIM, 1);
    gfx_rrect_aa(x + w - 76, y + 26, 62, 26, 8, 0xE9EDF3, 255);
    gfx_text(x + w - 62, y + 35, "清空", C_TEXT_DIM, 1);

    int cx0 = ox, cy0 = oy, cx1 = ox + cw, cy1 = oy + ch;
    gfx_rrect(cx0 - 4, cy0 - 4, cw + 8, ch + 8, 10, 0xE3E8F0);
    gfx_fill(cx0, cy0, cw, ch, 0xFFFFFF);

    if (!strokes) return;
    for (int i = 0; i < stroke_n; i++) {
        int sx = cx0 + strokes[i].x, sy = cy0 + strokes[i].y;
        gfx_circle(sx, sy, strokes[i].r, strokes[i].c);
        if (strokes[i].r > 1) {
            gfx_circle(sx + 1, sy, strokes[i].r, strokes[i].c);
            gfx_circle(sx, sy + 1, strokes[i].r, strokes[i].c);
        }
    }

    int mx = mouse_x() - cx0, my = mouse_y() - cy0;
    if (mouse_left() && mx >= 0 && my >= 0 && mx < cw && my < ch) {
        if (mx != paint_dirty_last) {
            stamp(mx, my);
            paint_dirty_last = mx;
        }
        gfx_circle(mouse_x(), mouse_y(), paint_brush,
                   paint_erase ? 0xFFFFFF : pal[paint_color]);
    }
    if (!mouse_left()) paint_dirty_last = -1;
}

static void paint_click(int x, int y)
{
    int local_x = x;
    if (y >= 24 && y <= 52) {
        if (local_x >= 12 && local_x < 12 + 12 * 21) {
            paint_color = (local_x - 12) / 21;
            paint_erase = 0;
            if (paint_color > 11) paint_color = 11;
        } else if (local_x >= 281 && local_x < 281 + 3 * 30) {
            int sizes[3] = { 2, 4, 7 };
            paint_brush = sizes[(local_x - 281) / 30];
            paint_erase = 0;
        } else if (local_x >= 382 && local_x <= 448) {
            paint_erase = 1;
        }
    }
}

static void paint_key(char c)
{
    if (c == 'c' || c == 'C') { stroke_n = 0; gui_invalidate(); }
}

const app_t app_paint = {
    "paint", "画板", "P", ICON_PAINT, "画板", 700, 480, 120, 90,
    paint_init, paint_draw, paint_key, paint_click, 0, 0, 0
};

/* ----------------------------------------------------------------- photos */
static const uint32_t ph_a[6] = { 0x050F22, 0x1A061F, 0x08090C, 0x031417, 0x0B0A2A, 0x1E0705 };
static const uint32_t ph_b[6] = { 0x1C63C8, 0xD94A5E, 0x4A525E, 0x00A88E, 0x6248D8, 0xD97A10 };
static const char *ph_n[6] = { "Ocean", "Sunset", "Graphite", "Lagoon", "Nebula", "Ember" };
static int ph_sel = 0;

static void photos_draw(int x, int y, int w, int h)
{
    gfx_text(x + 14, y + 8, "照片", C_ACCENT, 1);
    gfx_text(x + 96, y + 8, "墙纸预览", C_TEXT_FAINT, 1);

    int pv_x = x + 12, pv_y = y + 28, pv_w = w - 24, pv_h = h - 170;
    gfx_rrect(pv_x - 2, pv_y - 2, pv_w + 4, pv_h + 4, 12, 0xDDE3EC);
    gfx_vgradient(pv_x, pv_y, pv_w, pv_h, ph_a[ph_sel], ph_b[ph_sel]);
    gfx_glow(pv_x + 90, pv_y + 60, 180, 0xFFFFFF, 18);
    gfx_text(pv_x + 14, pv_y + 12, ph_n[ph_sel], 0xFFFFFF, 2);

    int ty = y + h - 96;
    for (int i = 0; i < 6; i++) {
        int tx = x + 14 + i * 72;
        gfx_vgradient(tx, ty, 62, 54, ph_a[i], ph_b[i]);
        if (i == ph_sel) gfx_border_aa(tx - 2, ty - 2, 66, 58, 8, C_ACCENT, 255);
        else gfx_border_aa(tx, ty, 62, 54, 7, 0xFFFFFF, 90);
        gfx_text(tx, ty + 60, ph_n[i], i == ph_sel ? C_ACCENT : C_TEXT_FAINT, 1);
    }
}

static void photos_click(int x, int y)
{
    if (y < 470 - 96 || y > 470 - 30) return;
    int i = (x - 14) / 72;
    if (i >= 0 && i < 6 && (x - 14) % 72 < 66) ph_sel = i;
}

const app_t app_photos = {
    "photos", "照片", "P", ICON_PHOTOS, "照片", 660, 470, 170, 110,
    0, photos_draw, 0, photos_click, 0, 0, 0
};
