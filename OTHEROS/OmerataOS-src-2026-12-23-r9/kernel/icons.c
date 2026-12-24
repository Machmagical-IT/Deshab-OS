#include "kstd.h"
#include "gfx.h"
#include "icons.h"
#include "theme.h"

/* ------------------------------------------------------------------------- *
 * Icons are authored on a 48-unit grid. Every painter runs on a 384x384
 * offscreen surface (8x at a 96 px cache) and the result is box-filtered down
 * to 96x96, so dock, Launchpad and About icons all resample from a high
 * resolution master instead of a 48 px source.
 * ------------------------------------------------------------------------- */

#define RES 96
#define SS  4
#define K   (RES / 48)
#define BIG (RES * SS)
#define U(v) ((v) * K * SS)

/* 18 icons x 48 x 48 x 4 would be 166 KiB of BSS and push __bss_end past
   the kernel stack at 0x80000; the cache lives on the heap instead */
static uint32_t *cache;
static int ready = 0;
static uint32_t *icon_scratch;
static int icon_baked[ICON_COUNT];
static void icon_bake(int id);
/* Coverage masks are identical for every icon at a given size, so they are
   baked once instead of running 16 float samples per pixel per icon. */
#define MASK_MAX 96   /* launchpad draws icons up to 72 px */
typedef struct { int size, type; unsigned char a[MASK_MAX * MASK_MAX]; } mask_t;
/* Masks must not live in BSS: 18 * 96 * 96 bytes would push __bss_end past
   0x80000 and straight through the kernel stack. They come from the heap. */
static mask_t *masks[3][6];     /* type 0 rounded, 1 folder, 2 circle */
static int mask_n[3], mask_evict[3];
#define MASK_SLOTS 6


static void big_text(int x, int y, const char *s, uint32_t color, int unit)
{
    gfx_text(U(x), U(y), s, color, SS * K * unit);
}

static void dots3(int y)
{
    gfx_circle(U(7),  U(y), U(2), RGB(255, 95, 86));
    gfx_circle(U(14), U(y), U(2), RGB(255, 189, 46));
    gfx_circle(U(21), U(y), U(2), RGB(39, 201, 63));
}

/* 0 -- Omerata logo: the supplied blue annulus on a white tile */
static void p_logo(void)
{
    gfx_fill(0, 0, BIG, BIG, RGB(250, 250, 252));
    draw_logo_mark(U(3), U(3), U(42), 0);
}

/* 1 -- Terminal: dark squircle, traffic dots, prompt */
static void p_term(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(38, 41, 52), RGB(12, 13, 18));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 20);
    gfx_rrect(U(0), U(0), BIG, U(14), U(10), RGB(30, 33, 43));
    dots3(6);
    big_text(7, 18, ">", RGB(235, 240, 250), 1);
    gfx_rrect(U(18), U(34), U(14), U(5), U(2), C_ACCENT);
}

/* 2 -- Files: blue folder with a document peeking out */
static void p_files(void)
{
    gfx_rrect(U(5), U(9),  U(22), U(10), U(3), RGB(6, 96, 214));    /* tab       */
    gfx_rrect(U(5), U(13), U(38), U(30), U(6), RGB(6, 106, 232));   /* back      */
    gfx_rrect(U(9), U(6),  U(30), U(30), U(3), RGB(250, 251, 253)); /* sheet     */
    for (int i = 0; i < 3; i++)
        gfx_rrect(U(13), U(11 + i * 5), U(22 - i * 5), U(2), U(1), RGB(176, 188, 204));
    gfx_rrect_vgrad(U(6), U(19), U(37), U(23), U(6), RGB(90, 178, 255), RGB(16, 122, 246));
    gfx_rrect_aa(U(6), U(19), U(37), U(23), U(6), C_WHITE, 18);
}

/* 3 -- Editor: white page, blue header, text lines, pen */
static void p_editor(void)
{
    gfx_rrect(U(6), U(3), U(36), U(42), U(4), RGB(238, 242, 248));
    gfx_rrect(U(8), U(5), U(32), U(38), U(3), RGB(255, 255, 255));
    gfx_rrect_vgrad(U(8), U(5), U(32), U(9), U(3), RGB(64, 156, 255), RGB(10, 132, 255));
    for (int i = 0; i < 4; i++)
        gfx_rrect(U(12), U(18 + i * 5), U((i == 3 ? 12 : 20)), U(2), U(1),
                  i == 3 ? C_ACCENT : RGB(196, 205, 218));
    gfx_line(U(28), U(40), U(42), U(24), U(4), C_ACCENT_DARK, 255);
    gfx_line(U(28), U(40), U(42), U(24), U(2), RGB(96, 178, 255), 255);
}

/* 4 -- System: chip on a dark squircle */
static void p_system(void)
{
    /* System Information: a Mac mini / display, not a dark chip */
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(248, 250, 254), RGB(208, 216, 228));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 20);
    gfx_rrect(U(6), U(8), U(36), U(26), U(4), RGB(42, 47, 58));
    gfx_rrect_vgrad(U(9), U(11), U(30), U(19), U(2), RGB(30, 126, 255), RGB(5, 64, 156));
    gfx_circle(U(24), U(20), U(7), RGB(96, 190, 255));
    gfx_circle(U(24), U(20), U(5), RGB(210, 242, 255));
    gfx_rrect(U(20), U(34), U(8), U(4), U(1), RGB(120, 128, 142));
    gfx_rrect(U(14), U(38), U(20), U(3), U(1), RGB(150, 158, 172));
    gfx_circle(U(24), U(2), U(1), RGB(90, 100, 116));
}

/* 5 -- About: blue disc with an i */
static void p_about(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(238, 243, 250), RGB(206, 216, 232));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    gfx_circle(BIG / 2, BIG / 2, U(18), RGB(30, 140, 255));
    gfx_circle(BIG / 2, BIG / 2, U(18), RGB(10, 132, 255));
    gfx_circle(BIG / 2, BIG / 2 - U(1), U(14), RGB(70, 168, 255));
    big_text(16, 13, "i", C_WHITE, 2);
}

/* 6 -- generic file: page with a folded corner */
static void p_file(void)
{
    gfx_rrect(U(11), U(4), U(25), U(38), U(3), RGB(236, 240, 246));
    gfx_rrect(U(12), U(3), U(24), U(38), U(3), RGB(255, 255, 255));
    gfx_rrect(U(28), U(3), U(9), U(9), U(2), RGB(214, 223, 235));
    for (int i = 0; i < 4; i++)
        gfx_rrect(U(16), U(16 + i * 5), U((i == 3 ? 9 : 16)), U(2), U(1), RGB(198, 208, 222));
}

/* 7 -- folder */
static void p_folder(void)
{
    gfx_rrect(U(6), U(11), U(22), U(9), U(3), RGB(6, 96, 214));
    gfx_rrect(U(6), U(15), U(36), U(27), U(5), RGB(6, 106, 232));
    gfx_rrect_vgrad(U(7), U(19), U(34), U(21), U(5), RGB(96, 180, 255), RGB(16, 122, 246));
    gfx_rrect_aa(U(7), U(19), U(34), U(21), U(5), C_WHITE, 22);
}


/* 8 -- Settings: grey squircle with a white gear */
static void p_settings(void)
{
    /* macOS System Settings: silver rounded square with a white gear */
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(232, 236, 243), RGB(166, 174, 188));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    uint32_t gear = RGB(250, 251, 253);
    int cx = BIG / 2, cy = BIG / 2;
    int r0[8][2] = { {24, 7}, {24, 35}, {7, 24}, {35, 24}, {12, 12}, {31, 12}, {12, 31}, {31, 31} };
    for (int i = 0; i < 8; i++) {
        int x = U(r0[i][0]), y = U(r0[i][1]);
        gfx_circle(x, y, U(3), gear);
    }
    gfx_circle(cx, cy, U(15), gear);
    gfx_circle(cx, cy, U(10), RGB(174, 182, 196));
    gfx_circle(cx, cy, U(6), RGB(238, 241, 247));
    gfx_line(U(24), U(9), U(24), U(15), U(1), RGB(220, 225, 234), 120);
}

/* 9 -- Calculator: dark panel, orange operator column */
static void p_calc(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(58, 60, 66), RGB(24, 25, 28));
    gfx_rrect(U(6), U(6), U(36), U(11), U(3), RGB(12, 13, 16));
    gfx_text(U(9), U(8), "1024", RGB(240, 245, 255), SS);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            gfx_rrect(U(6 + c * 9), U(21 + r * 8), U(7), U(6), U(2), RGB(96, 100, 110));
    for (int r = 0; r < 3; r++)
        gfx_rrect(U(33), U(21 + r * 8), U(9), U(6), U(2), RGB(255, 159, 10));
}

/* 10 -- Notes: yellow pad with a red margin */
static void p_notes(void)
{
    gfx_rrect(U(6), U(6), U(36), U(38), U(4), RGB(214, 206, 180));
    gfx_rrect(U(7), U(8), U(31), U(35), U(3), RGB(255, 250, 226));
    gfx_rrect(U(7), U(8), U(31), U(6), U(3), RGB(255, 214, 102));
    gfx_vline(U(14), U(10), U(32), RGB(255, 196, 150));
    for (int i = 0; i < 6; i++)
        gfx_rrect(U(17), U(18 + i * 5), U(i % 2 ? 14 : 20), U(2), U(1), RGB(206, 198, 176));
}

/* 11 -- Launchpad: 3x3 grid of coloured tiles */

/* 12 -- Activity Monitor: dark panel with a green pulse line */
static void p_activity(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(24, 28, 36), RGB(8, 10, 14));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    gfx_rrect(U(6), U(30), U(36), U(1), U(0), RGB(70, 78, 92));
    int ys[10] = { 22, 18, 26, 30, 16, 20, 12, 24, 19, 14 };
    for (int i = 0; i < 9; i++) {
        gfx_line(U(7 + i * 4), U(ys[i]), U(11 + i * 4), U(ys[i + 1]), U(2),
                 RGB(40, 214, 120), 255);
    }
    gfx_circle(U(39), U(31), U(3), RGB(48, 222, 128));
}

/* 13 -- Clock: white face, dark rim, hands */
static void p_clock(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(238, 242, 248), RGB(206, 214, 228));
    gfx_circle(U(24), U(24), U(19), RGB(255, 255, 255));
    gfx_circle(U(24), U(24), U(19), RGB(255, 255, 255));
    for (int i = 0; i < 12; i++) {
        int a = i * 30;
        static const int cx[12] = { 0, 9, 16, 19, 16, 9, 0, -9, -16, -19, -16, -9 };
        static const int cy[12] = { -19, -16, -9, 0, 9, 16, 19, 16, 9, 0, -9, -16 };
        gfx_rrect(U(24 + cx[i] / 4 - 1), U(24 + cy[i] / 4 - 1), U(2), U(2), U(1),
                  RGB(150, 160, 176));
        (void)a;
    }
    gfx_line(U(24), U(24), U(24), U(11), U(2), RGB(30, 34, 44), 255);
    gfx_line(U(24), U(24), U(34), U(29), U(2), RGB(30, 34, 44), 255);
    gfx_circle(U(24), U(24), U(2), RGB(255, 78, 66));
}

/* 14 -- Calendar: white page, red header, today */
static void p_calendar(void)
{
    /* dark squircle tile first: without it the scratch background showed up
       as black wedges around the white page */
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(44, 50, 62), RGB(18, 22, 30));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    gfx_rrect(U(8), U(9), U(32), U(30), U(4), RGB(255, 255, 255));
    gfx_rrect_vgrad(U(8), U(9), U(32), U(10), U(4), RGB(255, 96, 92), RGB(232, 60, 62));
    big_text(14, 11, "2", C_WHITE, 1);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++)
            gfx_rrect(U(11 + c * 7), U(23 + r * 5), U(3), U(3), U(1),
                      (r == 1 && c == 1) ? C_ACCENT : RGB(198, 206, 218));
}

/* 15 -- Minesweeper: dark grid with a mine */
static void p_mines(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(46, 52, 64), RGB(18, 22, 30));
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            gfx_rrect(U(8 + c * 11), U(8 + r * 11), U(9), U(9), U(2), RGB(30, 34, 44));
    gfx_circle(U(30), U(28), U(6), RGB(255, 82, 74));
    gfx_line(U(24), U(28), U(36), U(28), U(1), RGB(255, 120, 110), 255);
    gfx_line(U(30), U(22), U(30), U(34), U(1), RGB(255, 120, 110), 255);
}

/* 16 -- Paint: white tile, colour daubs and a brush stroke */
static void p_paint(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(250, 251, 254), RGB(220, 226, 236));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    uint32_t dots[9] = { 0x1C1C1E, 0x0A84FF, 0x30D158, 0xFF9F0A, 0xFF375F,
                         0xBF5AF2, 0xFFD60A, 0x64D2FF, 0x8E8E93 };
    for (int i = 0; i < 9; i++)
        gfx_circle(U(10 + (i % 3) * 8), U(10 + (i / 3) * 8), U(3), dots[i]);
    gfx_line(U(14), U(36), U(36), U(24), U(3), RGB(28, 32, 40), 255);
    gfx_circle(U(37), U(23), U(3), RGB(28, 32, 40));
}

/* 17 -- Photos: dark tile with two overlapping photo cards */
static void p_photos(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(40, 44, 54), RGB(14, 16, 22));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    gfx_rrect_vgrad(U(10), U(9), U(30), U(24), U(4), RGB(90, 170, 255), RGB(30, 90, 200));
    gfx_rrect_vgrad(U(6), U(16), U(30), U(24), U(4), RGB(255, 170, 90), RGB(210, 70, 90));
    gfx_circle(U(15), U(24), U(3), RGB(255, 240, 180));
    gfx_line(U(6), U(36), U(22), U(26), U(2), RGB(90, 40, 90), 200);
    gfx_line(U(22), U(26), U(36), U(38), U(2), RGB(90, 40, 90), 200);
}

/* 18 -- Browser: globe on a white tile */
static void p_browser(void)
{
    /* Safari-style compass: blue disc, white ring, red/white needle */
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(252, 253, 255), RGB(212, 222, 236));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 20);
    gfx_circle(U(24), U(24), U(20), RGB(8, 118, 236));
    gfx_circle(U(24), U(23), U(18), RGB(50, 160, 255));
    gfx_border_aa(U(5), U(5), U(38), U(38), U(19), C_WHITE, 210);
    /* cardinal ticks */
    gfx_line(U(24), U(7), U(24), U(11), U(1), C_WHITE, 200);
    gfx_line(U(24), U(37), U(24), U(41), U(1), C_WHITE, 200);
    gfx_line(U(7), U(24), U(11), U(24), U(1), C_WHITE, 200);
    gfx_line(U(37), U(24), U(41), U(24), U(1), C_WHITE, 200);
    /* needle: white NE pointer, red SW pointer */
    gfx_line(U(15), U(33), U(33), U(15), U(4), RGB(255, 255, 255), 255);
    gfx_line(U(15), U(33), U(24), U(24), U(3), RGB(255, 69, 58), 245);
    gfx_circle(U(24), U(24), U(3), C_WHITE);
}

static void p_lpad(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(244, 247, 252), RGB(214, 224, 238));
    uint32_t cols[9] = { 0xFF5F57, 0xFFBD2E, 0x28C840, 0x0A84FF, 0xBF5AF2,
                         0xFF9500, 0x30D158, 0x64D2FF, 0xFF375F };
    for (int i = 0; i < 9; i++) {
        int r = i / 3, c = i % 3;
        gfx_rrect(U(6 + c * 12), U(6 + r * 12), U(9), U(9), U(3), cols[i]);
    }
}

typedef void (*painter_fn)(void);

static void p_bell(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(10, 132, 255), RGB(94, 92, 230));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 22);
    /* bell dome, rim and clapper */
    gfx_rrect(U(20), U(11), U(8), U(3), U(2), C_WHITE);
    gfx_rrect(U(16), U(12), U(16), U(17), U(8), C_WHITE);
    gfx_rrect(U(13), U(26), U(22), U(4), U(2), C_WHITE);
    gfx_circle(U(24), U(34), U(3), C_WHITE);
    gfx_rrect(U(23), U(7), U(2), U(4), U(1), C_WHITE);
}

static void p_store(void)
{
    gfx_rrect_vgrad(0, 0, BIG, BIG, U(10), RGB(10, 132, 255), RGB(94, 92, 230));
    gfx_rrect_aa(U(1), U(1), U(46), U(46), U(10), C_WHITE, 18);
    /* white A mark for AONROPE */
    gfx_line(U(24), U(8), U(13), U(39), U(3), C_WHITE, 255);
    gfx_line(U(24), U(8), U(35), U(39), U(3), C_WHITE, 255);
    gfx_line(U(17), U(29), U(31), U(29), U(3), C_WHITE, 255);
    gfx_circle(U(40), U(38), U(3), RGB(255, 159, 10));
}

static const painter_fn painters[ICON_COUNT] = { p_logo, p_term, p_files, p_editor, p_system, p_about,
p_file, p_folder, p_settings, p_calc, p_notes, p_lpad,
                        p_activity, p_clock, p_calendar, p_mines,
                        p_paint, p_photos, p_browser, p_bell, p_store };

/* Omerata mark: the blue annulus supplied by the user.  Top half is deep
   blue, bottom half is pale blue, the interior and outside stay untouched so
   the same vector works on light sheets and dark dock tiles. */
void draw_logo_mark(int x, int y, int size, int dark)
{
    if (size <= 0) return;
    int c = size / 2;
    if (dark) gfx_circle_aa(x + c, y + c, size * 39 / 100, RGB(250, 250, 252), 255);
    long long ro2 = (long long)(size * 374 / 1000) * (size * 374 / 1000);
    long long ri2 = (long long)(size * 199 / 1000) * (size * 199 / 1000);
    for (int py = 0; py < size; py++) {
        for (int px = 0; px < size; px++) {
            int hit = 0;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    long long dx = (long long)px * 4 + sx * 2 + 1 - c * 4;
                    long long dy = (long long)py * 4 + sy * 2 + 1 - c * 4;
                    long long d2 = dx * dx + dy * dy;
                    if (d2 <= ro2 * 16 && d2 >= ri2 * 16) hit++;
                }
            }
            if (!hit) continue;
            uint32_t col = (py * 2 < size) ? RGB(37, 80, 134) : RGB(140, 174, 215);
            uint32_t base = gfx_getpixel(x + px, y + py);
            uint32_t r = (((base >> 16) & 0xFF) * (16 - hit) + ((col >> 16) & 0xFF) * hit) / 16;
            uint32_t g = (((base >> 8) & 0xFF) * (16 - hit) + ((col >> 8) & 0xFF) * hit) / 16;
            uint32_t b = ((base & 0xFF) * (16 - hit) + (col & 0xFF) * hit) / 16;
            gfx_pixel(x + px, y + py, (r << 16) | (g << 8) | b);
        }
    }
}

void icons_init(void)
{
    mask_n[0] = mask_n[1] = mask_n[2] = 0;
    mask_evict[0] = mask_evict[1] = mask_evict[2] = 0;
    cache = (uint32_t *)kmalloc((size_t)ICON_COUNT * RES * RES * 4);
    uint32_t *scratch = (uint32_t *)kmalloc((size_t)BIG * BIG * 4);
    if (!scratch || !cache) return;

    icon_scratch = scratch;
    for (int i = 0; i < ICON_COUNT; i++) icon_baked[i] = 0;
    ready = 1;
}

static void icon_bake(int id)
{
    if (id < 0 || id >= ICON_COUNT || icon_baked[id]) return;
    uint32_t *scratch = icon_scratch;
    if (!scratch) return;
    {
        for (int i = 0; i < BIG * BIG; i++) scratch[i] = 0xFF101014;
        gfx_target_begin(scratch, BIG, BIG);
        painters[id]();
        gfx_target_end();

        for (int y = 0; y < RES; y++) {
            for (int x = 0; x < RES; x++) {
                uint32_t r = 0, g = 0, b = 0;
                for (int sy = 0; sy < SS; sy++)
                    for (int sx = 0; sx < SS; sx++) {
                        uint32_t px = scratch[(y * SS + sy) * BIG + (x * SS + sx)];
                        r += (px >> 16) & 0xFF;
                        g += (px >> 8) & 0xFF;
                        b += px & 0xFF;
                    }
                int n = SS * SS;
                cache[(uint32_t)id * RES * RES + y * RES + x] =
                    (((r / n) << 16) | ((g / n) << 8) | (b / n));
            }
        }
    }
    icon_baked[id] = 1;
}

/* coverage of the icon silhouette at pixel (px,py) inside a size x size box */

static void mask_build(mask_t *m, int size, int type)
{
    m->size = size;
    m->type = type;
    for (int py = 0; py < size; py++) {
        for (int px = 0; px < size; px++) {
            int inside = 0;
            for (int i = 0; i < 64; i++) {
                int sx8 = px * 8 + (i & 7);           /* 64 subsamples      */
                int sy8 = py * 8 + (i >> 3);
                int cx8 = size * 4, cy8 = size * 4;   /* 8x units, no float */
                int a = cx8 - sx8, b = cy8 - sy8;
                if (type == 2) {
                    int r = size * 4;
                    if (a * a + b * b <= r * r) inside++;
                } else {
                    int rad8 = (type == 1 ? size * 12 / 100 : size * 21 / 100) * 8;
                    int qx = 0, qy = 0;
                    if (sx8 < rad8) qx = rad8 - sx8;
                    else if (sx8 > size * 8 - rad8) qx = sx8 - (size * 8 - rad8);
                    if (sy8 < rad8) qy = rad8 - sy8;
                    else if (sy8 > size * 8 - rad8) qy = sy8 - (size * 8 - rad8);
                    if (!qx && !qy) inside++;
                    else if (qx * qx + qy * qy <= rad8 * rad8) inside++;
                }
            }
            m->a[py * size + px] = (unsigned char)(inside * 255 / 64);
        }
    }
}

static mask_t *mask_for(int size, int type)
{
    if (size > MASK_MAX) size = MASK_MAX;
    if (!masks[0][0]) {
        for (int t = 0; t < 3; t++)
            for (int i = 0; i < MASK_SLOTS; i++)
                masks[t][i] = (mask_t *)kmalloc(sizeof(mask_t));
        if (!masks[0][0]) return 0;
    }
    for (int i = 0; i < mask_n[type]; i++)
        if (masks[type][i]->size == size) return masks[type][i];
    mask_t *m;
    if (mask_n[type] < MASK_SLOTS) {
        m = masks[type][mask_n[type]++];
    } else {
        /* pool full for this type: round-robin recycle, rebuilt at the size
           the caller actually asked for (stride must match `size`) */
        m = masks[type][mask_evict[type]++ % MASK_SLOTS];
    }
    mask_build(m, size, type);
    return m;
}

void icon_draw(int id, int x, int y, int size)
{
    if (!ready || id < 0 || id >= ICON_COUNT || size <= 0) return;
    icon_bake(id);
    if (size > MASK_MAX) size = MASK_MAX;
    const uint32_t *src = cache + (uint32_t)id * RES * RES;
    int type = (id == ICON_ABOUT) ? 2
             : (id == ICON_FILES || id == ICON_FILE || id == ICON_FOLDER) ? 1 : 0;
    mask_t *m = mask_for(size, type);
    if (!m || m->size != size) return;
    /* bilinear resample from the 96 px master, then the 64-sample coverage
       mask feathers the rounded corners */
    int den = 2 * size;
    int mden = 2 * m->size;
    for (int py = 0; py < size; py++) {
        int ny = (2 * py + 1) * RES;
        int sy0 = ny / den, fy = (ny - sy0 * den) * 8 / den;
        if (sy0 >= RES - 1) { sy0 = RES - 2; fy = 8; }
        const unsigned char *mrow = &m->a[(2 * py + 1) * m->size / mden * m->size];
        for (int px = 0; px < size; px++) {
            int nos = (2 * px + 1) * RES;
            int sx0 = nos / den, fx = (nos - sx0 * den) * 8 / den;
            if (sx0 >= RES - 1) { sx0 = RES - 2; fx = 8; }
            int a = mrow[(2 * px + 1) * m->size / mden];
            if (!a) continue;
            uint32_t c00 = src[sy0 * RES + sx0];
            uint32_t c10 = src[sy0 * RES + sx0 + 1];
            uint32_t c01 = src[(sy0 + 1) * RES + sx0];
            uint32_t c11 = src[(sy0 + 1) * RES + sx0 + 1];
            uint32_t r = (((c00 >> 16 & 0xFF) * (8 - fx) + (c10 >> 16 & 0xFF) * fx) * (8 - fy)
                        + ((c01 >> 16 & 0xFF) * (8 - fx) + (c11 >> 16 & 0xFF) * fx) * fy) >> 6;
            uint32_t g = (((c00 >> 8 & 0xFF) * (8 - fx) + (c10 >> 8 & 0xFF) * fx) * (8 - fy)
                        + ((c01 >> 8 & 0xFF) * (8 - fx) + (c11 >> 8 & 0xFF) * fx) * fy) >> 6;
            uint32_t b = (((c00 & 0xFF) * (8 - fx) + (c10 & 0xFF) * fx) * (8 - fy)
                        + ((c01 & 0xFF) * (8 - fx) + (c11 & 0xFF) * fx) * fy) >> 6;
            gfx_blend(x + px, y + py, 1, 1, (r << 16) | (g << 8) | b, (uint8_t)a);
        }
    }
}
