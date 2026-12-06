/* login.c — Deshab login screen (DKM .drv 版本，P4d 万物互联)
 * 非首次启动（firstInit=1）时，进桌面前显示。
 *
 * P4d 变更：从 PIE ELF 归位为 stage4 DKM 驱动。
 *   - 入口 dsk_entry(ctx) → driver_init(api, handle) + srv.login.run。
 *   - USER.CONF 不再经 ctx->reserved[0/1] 传入；本模块经服务总线
 *     srv.fs.fat32.read_path 自读（8.3 名 "USER    CON"）。
 *   - 登录结果不再写 ctx->reserved[2]；改经 srv.auth.result 暴露。
 *   - .text 段 SHA256 防篡改自校验（依赖 PIE linker.ld）已移除——
 *     不适用于 ET_REL；DKM loader 已校验 driver_desc magic（DKM-E38）。
 */

#include "../dkm_shared.h"
#include "../dkm_input.h"
#include "../security/sec_core.h"

/* 前向声明：input_open 在 driver_init 的全局定义之前使用。 */
static const struct dkm_kernel_api *g_api;
static const struct dkm_log_api *g_log;

typedef signed char        i8;
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef long long          i64;

#define COM1 0x3F8

static __inline__ void outb(u16 port, u8 value) { __asm__ volatile("outb %0,%1"::"a"(value),"Nd"(port)); }
static __inline__ u8 inb(u16 port) { u8 v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(port)); return v; }

/* ---- TSC-based timing (PIT-calibrated) ---- */
static u64 g_tsc_per_ms = 0;

static __inline__ u64 rdtsc_fi(void) {
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}

static void tsc_calibrate_fi(void) {
    outb(0x43, 0x30);       /* ch0, lo+hi, mode 0, binary */
    outb(0x40, 0x7c);       /* 11932 low = ~10ms */
    outb(0x40, 0x2e);       /* 11932 high */
    u64 tsc_start = rdtsc_fi();
    u16 prev = 0; u64 loops = 0;
    for (;;) {
        outb(0x43, 0x00);
        u16 cur = (u16)inb(0x40) | ((u16)inb(0x40) << 8);
        if (cur > prev && loops > 10) break;
        prev = cur; loops++;
    }
    u64 tsc_end = rdtsc_fi();
    g_tsc_per_ms = (tsc_end - tsc_start) / 10;
}

static void delay_ms_fi(u32 ms) {
    if (!g_tsc_per_ms) {
        for (volatile u32 i = 0; i < 100000 * ms; i++) __asm__ volatile("pause");
        return;
    }
    u64 target = g_tsc_per_ms * ms;
    u64 start = rdtsc_fi();
    while (rdtsc_fi() - start < target) __asm__ volatile("pause");
}

static void delay_frame(void) { delay_ms_fi(33); }

/* ---- Serial logging (COM1) ---- */
static void sputc(char c) {
    for (unsigned int i=0; i<100000; i++) { if (inb(COM1+5)&0x20) break; }
    outb(COM1, (unsigned char)c);
}
static void swrite(const char *s) { while(*s) { if(*s=='\n')sputc('\r'); sputc(*s++); } }
static void logl(const char *s) { swrite(s); swrite("\n"); }

/* ---- Colors (dark theme matching FirstInit) ---- */
#define BG_TOP    0xFF2D2D30u
#define BG_BOTTOM 0xFF1A1A1Eu
/* 浅色卡片风：卡片纯白 + 深色文字 + 浅灰输入框（登录卡片） */
#define CARD_BG   0xFFFFFFFFu
#define INPUT_BG  0xFFF0F0F0u
#define TEXT_FG   0xFF1A1A1Au
#define ACCENT    0xFF0067C0u
#define ERROR_FG  0xFFC42B1Cu
#define DIM_FG    0xFF6A6A6Au

static u64 fb_a, fb_w, fb_h, fb_p;

static u32 blend(u32 c1, u32 c2, u32 a) {
    u32 na=256-a;
    u32 r=((c1&0xFF)*na+(c2&0xFF)*a)>>8;
    u32 g=(((c1>>8)&0xFF)*na+((c2>>8)&0xFF)*a)>>8;
    u32 b=(((c1>>16)&0xFF)*na+((c2>>16)&0xFF)*a)>>8;
    return 0xFF000000|(b<<16)|(g<<8)|r;
}

/* ---- ASCII font (Consolas 18px grayscale) — shared from firstInit ---- */
#include "../../firstInit/ascii_bitmaps.c"
#define ASCII_W  11
#define ASCII_H  18
#define ASCII_STEP 11

static void fb_char(u32 *fb, u32 ch, i64 x, i64 y, u32 fg, u32 bg) {
    if (ch < ' ' || ch > '~') ch = ' ';
    u32 idx = (u32)(ch - ' ');
    const u8 *g = g_ascii[idx];
    for (i64 r=0; r<ASCII_H; r++) {
        i64 yy = y + r;
        if (yy < 0 || (u64)yy >= fb_h) continue;
        u32 *line = (u32 *)((u8 *)fb + (u64)yy * fb_p);
        for (i64 c=0; c<ASCII_W; c++) {
            u32 a = g[r * ASCII_W + c];
            if (a == 0) continue;
            i64 xx = x + c;
            if (xx < 0 || (u64)xx >= fb_w) continue;
            line[(u64)xx] = (a == 255) ? fg : blend(bg, fg, a);
        }
    }
}

static void fb_text(u32 *fb, const char *s, i64 x, i64 y, u32 fg, u32 bg) {
    for (i64 i=0; s[i]; i++) fb_char(fb, (u32)(u8)s[i], x+i*ASCII_STEP, y, fg, bg);
}

static void fill_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h, u32 color);
static void fill_gradient_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h);
static u64 lf_strlen(const char *s) { u64 n = 0; while (s[n]) n++; return n; }

/* ===================================================================
 *  严格错误策略插桩：任何错误（含未实现路径）不再降级、不再静默跳过，
 *  必须整屏 fatal 显示错误码后停机。"疯但好使" 的反面保障：
 *  错也错得有落款。每个插桩点一个唯一 symbol（LOGIN-E<nn>）。
 * =================================================================== */
static void login_fatal(const char *sym) {
    logl(sym);
    if (fb_a) {
        u32 *fb = (u32 *)(u64)fb_a;
        fill_rect(fb, 0, 0, (i64)fb_w, (i64)fb_h, 0xFF3A0E14u);
        i64 cx = ((i64)fb_w - (i64)lf_strlen(sym) * ASCII_STEP) / 2;
        fb_text(fb, sym, cx, (i64)fb_h / 2 - 40, 0xFFF2D8D8u, 0);
        fb_text(fb, "DESHAB LOGIN FATAL - SYSTEM HALTED",
                ((i64)fb_w - 36 * ASCII_STEP) / 2, (i64)fb_h / 2, 0xFFB08890u, 0);
    }
    for (;;) __asm__("cli; hlt");
}

/* ohMyLogo 数据保留（panic/其它界面可复用），登录界面不再显示 logo 开场，
 * logo_intro_screen/draw_logo_rgba 已随需求移除 */
#include "../../login/ohmylogo_data.c"

/* 模糊化的桌面壁纸（back.rgba 构建期盒模糊 x3 @1/4 分辨率），登录卡片背景 */
#include "../../login/back_blur_data.c"

/* 把模糊壁纸最近邻拉伸铺满整个 framebuffer */
static void draw_blur_wallpaper(u32 *fb) {
    for (u64 y = 0; y < fb_h; y++) {
        u32 *line = (u32 *)((u8 *)fb + y * fb_p);
        u64 sy = y * WALLPAPER_BLUR_H / fb_h;
        const unsigned char *srow = g_wall_blur_rgba + sy * WALLPAPER_BLUR_W * 4;
        for (u64 x = 0; x < fb_w; x++) {
            u64 sx = x * WALLPAPER_BLUR_W / fb_w;
            const unsigned char *px = srow + sx * 4;
            line[x] = 0xFF000000u | ((u32)px[0] << 16) | ((u32)px[1] << 8) | px[2];
        }
    }
}

/* 从模糊壁纸重采样一小块（spinner 每帧清除残迹用） */
static void restore_wallpatch(u32 *fb, i64 cx, i64 cy, i64 r) {
    for (i64 y = cy - r; y <= cy + r; y++) {
        if (y < 0 || (u64)y >= fb_h) continue;
        u32 *line = (u32 *)((u8 *)fb + (u64)y * fb_p);
        u64 sy = (u64)y * WALLPAPER_BLUR_H / fb_h;
        const unsigned char *srow = g_wall_blur_rgba + sy * WALLPAPER_BLUR_W * 4;
        for (i64 x = cx - r; x <= cx + r; x++) {
            if (x < 0 || (u64)x >= fb_w) continue;
            u64 sx = (u64)x * WALLPAPER_BLUR_W / fb_w;
            const unsigned char *px = srow + sx * 4;
            line[x] = 0xFF000000u | ((u32)px[0] << 16) | ((u32)px[1] << 8) | px[2];
        }
    }
}

/* 登录成功后的加载圆圈：卡片下方 8 段拖尾 spinner（16 分圆整数查表，禁 SSE） */
static const i32 SIN16[17] = {0,383,707,924,1000,924,707,383,0,-383,-707,-924,-1000,-924,-707,-383,0};
static void draw_spinner(u32 *fb, i64 cx, i64 cy, i64 frame) {
    const i64 R = 22;
    for (int seg = 0; seg < 8; seg++) {
        int idx = (int)((frame + seg) & 15);
        u32 alpha = 255 - seg * 28;
        u32 color = 0xFF000000u
                  | (u32)(0xE0 * alpha / 255) << 16
                  | (u32)(0xE0 * alpha / 255) << 8
                  | (u32)(0xE0 * alpha / 255);
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                i64 px = cx + SIN16[(idx + 4) & 15] * R / 1000 + dx;
                i64 py = cy + SIN16[idx] * R / 1000 + dy;
                if (px < 0 || (u64)px >= fb_w || py < 0 || (u64)py >= fb_h) continue;
                *(u32 *)((u8 *)fb + (u64)py * fb_p + (u64)px * 4) = color;
            }
    }
}

static void fill_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h, u32 color) {
    for (i64 r=0; r<h; r++) {
        i64 yy = y + r;
        if (yy < 0 || (u64)yy >= fb_h) continue;
        u32 *line = (u32 *)((u8 *)fb + (u64)yy * fb_p);
        for (i64 c=0; c<w; c++) {
            i64 xx = x + c;
            if (xx < 0 || (u64)xx >= fb_w) continue;
            line[(u64)xx] = color;
        }
    }
}

static u32 bg_at_y(i64 y) {
    if (fb_h <= 1) return BG_TOP;
    if (y < 0) y = 0;
    if ((u64)y >= fb_h) y = (i64)fb_h - 1;
    return blend(BG_TOP, BG_BOTTOM, (u32)(((u64)y * 255ULL) / (fb_h - 1)));
}

static void restore_wallpaper_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h) {
    for (i64 r = 0; r < h; r++) {
        i64 yy = y + r;
        if (yy < 0 || (u64)yy >= fb_h) continue;
        u32 *line = (u32 *)((u8 *)fb + (u64)yy * fb_p);
        u64 sy = (u64)yy * WALLPAPER_BLUR_H / fb_h;
        const unsigned char *srow = g_wall_blur_rgba + sy * WALLPAPER_BLUR_W * 4;
        for (i64 c = 0; c < w; c++) {
            i64 xx = x + c;
            if (xx < 0 || (u64)xx >= fb_w) continue;
            u64 sx = (u64)xx * WALLPAPER_BLUR_W / fb_w;
            const unsigned char *px = srow + sx * 4;
            line[(u64)xx] = 0xFF000000u | ((u32)px[0] << 16) | ((u32)px[1] << 8) | px[2];
        }
    }
}

__attribute__((unused))
static void fill_gradient_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h) {
    for (i64 r=0; r<h; r++) {
        i64 yy = y + r;
        if (yy < 0 || (u64)yy >= fb_h) continue;
        u32 color = bg_at_y(yy);
        u32 *line = (u32 *)((u8 *)fb + (u64)yy * fb_p);
        for (i64 c=0; c<w; c++) {
            i64 xx = x + c;
            if (xx < 0 || (u64)xx >= fb_w) continue;
            line[(u64)xx] = color;
        }
    }
}

static int rounded_rect_contains(i64 px, i64 py, i64 x, i64 y, i64 w, i64 h, i64 radius) {
    if (px < x || py < y || px >= x + w || py >= y + h) return 0;
    if (radius <= 0) return 1;
    if (radius * 2 > w) radius = w / 2;
    if (radius * 2 > h) radius = h / 2;
    i64 left = x + radius;
    i64 right = x + w - radius - 1;
    i64 top = y + radius;
    i64 bottom = y + h - radius - 1;
    if (px >= left && px <= right) return 1;
    if (py >= top && py <= bottom) return 1;
    i64 cx = px < left ? left : right;
    i64 cy = py < top ? top : bottom;
    i64 dx = px - cx;
    i64 dy = py - cy;
    return dx * dx + dy * dy <= radius * radius;
}

static void fill_rounded_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h, i64 radius, u32 color) {
    if (w <= 0 || h <= 0) return;
    for (i64 r=0; r<h; r++) {
        i64 yy = y + r;
        if (yy < 0 || (u64)yy >= fb_h) continue;
        u32 *line = (u32 *)((u8 *)fb + (u64)yy * fb_p);
        for (i64 c=0; c<w; c++) {
            i64 xx = x + c;
            if (xx < 0 || (u64)xx >= fb_w) continue;
            if (rounded_rect_contains(xx, yy, x, y, w, h, radius)) line[(u64)xx] = color;
        }
    }
}

static void stroke_rounded_rect(u32 *fb, i64 x, i64 y, i64 w, i64 h, i64 radius, i64 thickness, u32 color) {
    if (w <= 0 || h <= 0 || thickness <= 0) return;
    for (i64 r=0; r<h; r++) {
        i64 yy = y + r;
        if (yy < 0 || (u64)yy >= fb_h) continue;
        u32 *line = (u32 *)((u8 *)fb + (u64)yy * fb_p);
        for (i64 c=0; c<w; c++) {
            i64 xx = x + c;
            if (xx < 0 || (u64)xx >= fb_w) continue;
            int outer = rounded_rect_contains(xx, yy, x, y, w, h, radius);
            int inner = rounded_rect_contains(xx, yy, x + thickness, y + thickness, w - thickness * 2, h - thickness * 2, radius - thickness);
            if (outer && !inner) line[(u64)xx] = color;
        }
    }
}

static void draw_card(u32 *fb, i64 x, i64 y, i64 w, i64 h, u32 card) {
    fill_rounded_rect(fb, x, y, w, h, 4, card);
}

static void draw_rounded_input(u32 *fb, i64 x, i64 y, i64 w, i64 h, const char *value, int mask, u32 fg, u32 card_bg, int active) {
    (void)card_bg;
    u32 fill = active ? 0xFFDCE9F7u : INPUT_BG;
    fill_rounded_rect(fb, x, y, w, h, 2, fill);
    stroke_rounded_rect(fb, x, y, w, h, 2, 1, active ? 0xFF0067C0u : 0xFFCFCFCFu);
    char out[80]; int i=0;
    while(value[i] && i<76) { out[i] = mask ? '*' : value[i]; i++; }
    out[i]=0;
    if (out[0]) fb_text(fb, out, x+14, y+(h-ASCII_H)/2, fg, fill);
    if (active) {
        i64 cx2 = x + 14 + i * ASCII_STEP;
        fill_rect(fb, cx2, y+10, 2, h-20, fg);
    }
}

/* ---- 输入总线（P6b：srv.input.kbd.poll / srv.input.mouse.poll） ---- */
static dkm_input g_input;
static int g_input_logged;

/* ---- PS/2 鼠标光标 ---- */
#define CURSZ 16
static int g_mouse_x = 400, g_mouse_y = 300;
static int g_mouse_btn = 0;
static u32 g_cursor_bg[CURSZ * CURSZ];
static int g_cursor_saved = 0;
static int g_cursor_old_x = -1, g_cursor_old_y = -1;

/* 16×16 箭头光标（与 desktop 一致） */
static const u8 cursor_shape[16][16] = {
    {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,1,1,0,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,1,1,1,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,1,1,1,1,0,0,0,0,0,0,0,0,0,0},
    {1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,0},
    {1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0},
    {1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0},
    {1,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0},
    {1,1,1,1,1,0,1,1,0,0,0,0,0,0,0,0},
    {1,1,1,0,0,0,1,1,0,0,0,0,0,0,0,0},
    {1,1,0,0,0,0,0,1,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,1,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
};

static void cursor_save_bg(u32 *fb, int mx, int my) {
    for (int r = 0; r < CURSZ; r++) {
        for (int c = 0; c < CURSZ; c++) {
            int x = mx + c, y = my + r;
            if (x >= 0 && (u64)x < fb_w && y >= 0 && (u64)y < fb_h) {
                u32 *line = (u32 *)((u8 *)fb + (u64)y * fb_p);
                g_cursor_bg[r * CURSZ + c] = line[x];
            } else {
                g_cursor_bg[r * CURSZ + c] = 0;
            }
        }
    }
    g_cursor_saved = 1;
    g_cursor_old_x = mx;
    g_cursor_old_y = my;
}

static void cursor_restore_bg(u32 *fb) {
    if (!g_cursor_saved) return;
    for (int r = 0; r < CURSZ; r++) {
        for (int c = 0; c < CURSZ; c++) {
            int x = g_cursor_old_x + c, y = g_cursor_old_y + r;
            if (x >= 0 && (u64)x < fb_w && y >= 0 && (u64)y < fb_h) {
                u32 *line = (u32 *)((u8 *)fb + (u64)y * fb_p);
                line[x] = g_cursor_bg[r * CURSZ + c];
            }
        }
    }
    g_cursor_saved = 0;
}

static void cursor_draw(u32 *fb, int mx, int my) {
    u32 fg = 0xFFFFFFFF;   /* 白色指针 */
    /* 黑色描边：空心像素且 8 邻域有实心 */
    for (int r = 0; r < CURSZ; r++) {
        for (int c = 0; c < CURSZ; c++) {
            if (cursor_shape[r][c]) continue;
            int near = 0;
            for (int dy = -1; dy <= 1 && !near; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    int rr = r + dy, cc = c + dx;
                    if (rr < 0 || rr >= CURSZ || cc < 0 || cc >= CURSZ) continue;
                    if (cursor_shape[rr][cc]) { near = 1; break; }
                }
            }
            if (near) {
                int x = mx + c, y = my + r;
                if (x >= 0 && (u64)x < fb_w && y >= 0 && (u64)y < fb_h) {
                    u32 *line = (u32 *)((u8 *)fb + (u64)y * fb_p);
                    line[x] = 0xFF000000u;
                }
            }
        }
    }
    for (int r = 0; r < CURSZ; r++) {
        for (int c = 0; c < CURSZ; c++) {
            if (!cursor_shape[r][c]) continue;
            int x = mx + c, y = my + r;
            if (x >= 0 && (u64)x < fb_w && y >= 0 && (u64)y < fb_h) {
                u32 *line = (u32 *)((u8 *)fb + (u64)y * fb_p);
                line[x] = fg;
            }
        }
    }
}

/* P6b：鼠标状态经 srv.input.mouse.poll 取快照；驱动坐标即唯一真值。 */
static int ps2_mouse_poll(void) {
    int dx = 0, dy = 0;
    u32 btns = 0;
    if (!dkm_input_mouse_step(&g_input, &dx, &dy, &btns)) return 0;
    /* 相对包模式下驱动从 fb 中心起步并自行钳位；消费方再用差分累加
     * 到自己的起点（400,300）会让屏幕下半/右半不可达。 */
    g_mouse_x = g_input.mouse_x;
    g_mouse_y = g_input.mouse_y;
    if (g_mouse_x < 0) g_mouse_x = 0;
    if (g_mouse_y < 0) g_mouse_y = 0;
    if (g_mouse_x >= (int)fb_w - CURSZ) g_mouse_x = (int)fb_w - CURSZ;
    if (g_mouse_y >= (int)fb_h - CURSZ) g_mouse_y = (int)fb_h - CURSZ;
    int old_btn = g_mouse_btn;
    g_mouse_btn = (int)(btns & 0x03u);
    if (dx == 0 && dy == 0 && g_mouse_btn == old_btn) return 0;
    return 1;
}

/* ---- PS/2 scan code set 1 → ASCII ---- */
static char scan_to_ascii(u8 sc, int shift) {
    static const char normal[58] = {
        0, 27, '1','2','3','4','5','6','7','8','9','0','-','=', 8, '\t',
        'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,
        'a','s','d','f','g','h','j','k','l',';','\'', '`',0,'\\',
        'z','x','c','v','b','n','m',',','.','/',0,'*',0,' '
    };
    static const char shifted[58] = {
        0, 27, '!','@','#','$','%','^','&','*','(',')','_','+', 8, '\t',
        'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,
        'A','S','D','F','G','H','J','K','L',':','"','~',0,'|',
        'Z','X','C','V','B','N','M','<','>','?',0,'*',0,' '
    };
    if (sc >= 58) return 0;
    return shift ? shifted[sc] : normal[sc];
}

/* ---- SHA-256 (compact, copied from FirstInit) ---- */
#define ROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
static const u32 K256[64] = {0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static void sha256(const char *msg, u8 out[32]) {
    u32 h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    u8 block[64]; u64 len=0; while(msg[len]) len++;
    for(int i=0;i<64;i++) block[i]=0;
    for(u64 i=0;i<len && i<55;i++) block[i]=(u8)msg[i];
    block[len]=0x80; u64 bit=len*8;
    for(int i=0;i<8;i++) block[63-i]=(u8)(bit>>(i*8));
    u32 w[64];
    for(int i=0;i<16;i++) w[i]=((u32)block[i*4]<<24)|((u32)block[i*4+1]<<16)|((u32)block[i*4+2]<<8)|block[i*4+3];
    for(int i=16;i<64;i++){u32 s0=ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);u32 s1=ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10);w[i]=w[i-16]+s0+w[i-7]+s1;}
    u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for(int i=0;i<64;i++){u32 S1=ROR(e,6)^ROR(e,11)^ROR(e,25);u32 ch=(e&f)^((~e)&g);u32 t1=hh+S1+ch+K256[i]+w[i];u32 S0=ROR(a,2)^ROR(a,13)^ROR(a,22);u32 maj=(a&b)^(a&c)^(b&c);u32 t2=S0+maj;hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;}
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
    for(int i=0;i<8;i++){out[i*4]=(u8)(h[i]>>24);out[i*4+1]=(u8)(h[i]>>16);out[i*4+2]=(u8)(h[i]>>8);out[i*4+3]=(u8)h[i];}
}

/* ---- 防篡改：对任意字节缓冲计算 SHA256（分块处理，支持 >55 字节） ---- */
__attribute__((unused))
static void sha256_buf(const u8 *msg, u64 len, u8 out[32]) {
    u32 h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    u8 block[64];
    u64 processed = 0;
    while (processed + 64 <= len) {
        for (int i = 0; i < 64; i++) block[i] = msg[processed + i];
        u32 w[64];
        for(int i=0;i<16;i++) w[i]=((u32)block[i*4]<<24)|((u32)block[i*4+1]<<16)|((u32)block[i*4+2]<<8)|block[i*4+3];
        for(int i=16;i<64;i++){u32 s0=ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);u32 s1=ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10);w[i]=w[i-16]+s0+w[i-7]+s1;}
        u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for(int i=0;i<64;i++){u32 S1=ROR(e,6)^ROR(e,11)^ROR(e,25);u32 ch=(e&f)^((~e)&g);u32 t1=hh+S1+ch+K256[i]+w[i];u32 S0=ROR(a,2)^ROR(a,13)^ROR(a,22);u32 maj=(a&b)^(a&c)^(b&c);u32 t2=S0+maj;hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;}
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
        processed += 64;
    }
    /* 最终块：剩余数据 + 0x80 + 长度（64 位大端） */
    u32 rem = (u32)(len - processed);
    for (u32 i = 0; i < 64; i++) block[i] = 0;
    for (u32 i = 0; i < rem; i++) block[i] = msg[processed + i];
    block[rem] = 0x80;
    u64 bit = len * 8;
    for (int i = 0; i < 8; i++) block[63 - i] = (u8)(bit >> (i * 8));
    u32 w[64];
    for(int i=0;i<16;i++) w[i]=((u32)block[i*4]<<24)|((u32)block[i*4+1]<<16)|((u32)block[i*4+2]<<8)|block[i*4+3];
    for(int i=16;i<64;i++){u32 s0=ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);u32 s1=ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10);w[i]=w[i-16]+s0+w[i-7]+s1;}
    u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for(int i=0;i<64;i++){u32 S1=ROR(e,6)^ROR(e,11)^ROR(e,25);u32 ch=(e&f)^((~e)&g);u32 t1=hh+S1+ch+K256[i]+w[i];u32 S0=ROR(a,2)^ROR(a,13)^ROR(a,22);u32 maj=(a&b)^(a&c)^(b&c);u32 t2=S0+maj;hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;}
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
    for(int i=0;i<8;i++){out[i*4]=(u8)(h[i]>>24);out[i*4+1]=(u8)(h[i]>>16);out[i*4+2]=(u8)(h[i]>>8);out[i*4+3]=(u8)h[i];}
}

/* ---- conf parsing ----
 * USER.CONF format (built by FirstInit's build_user_conf, but stored unencrypted
 * on disk for login.elf to parse):
 *   DESHAB_USERCONF_V1
 *   computer=<pc>
 *   username=<user>
 *   passwordSha256=<64 hex chars>
 *   ...
 *
 * If the buffer does NOT start with "DESHAB_USERCONF_V1", it may be XOR-encrypted
 * with the password hash stream. In that case, the user's entered password is
 * used to decrypt: SHA256(password) → hash, then buf[i] ^= hash[i & 31].
 * If the decrypted buffer starts with the magic, the password is correct.
 */

static int streq_n(const char *a, const char *b, u32 n) {
    for (u32 i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

/* Find "key=" in buf, copy value (up to newline) into out (NUL-terminated).
 * Returns 0 on success, -1 if key not found. */
static int conf_get_value(const u8 *buf, u32 size, const char *key, char *out, u32 out_cap) {
    u32 klen = 0; while (key[klen]) klen++;
    for (u32 i = 0; i + klen + 1 < size; i++) {
        /* Match key at start of line (or start of buffer) */
        if (i > 0 && buf[i-1] != '\n') continue;
        if (buf[i + klen] != '=') continue;
        if (!streq_n((const char *)buf + i, key, klen)) continue;
        /* Found key=, copy value until newline or end */
        u32 vstart = i + klen + 1;
        u32 j = 0;
        while (vstart + j < size && buf[vstart + j] != '\n' && buf[vstart + j] != '\r' && j + 1 < out_cap) {
            out[j] = (char)buf[vstart + j];
            j++;
        }
        out[j] = 0;
        return 0;
    }
    return -1;
}

static int starts_with(const u8 *buf, u32 size, const char *prefix) {
    u32 i = 0;
    while (prefix[i]) {
        if (i >= size) return 0;
        if (buf[i] != (u8)prefix[i]) return 0;
        i++;
    }
    return 1;
}

/* ---- hex string comparison ---- */
static int hexeq(const u8 *hash32, const char *hex64) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        if (hex64[i*2] != hx[hash32[i] >> 4]) return 0;
        if (hex64[i*2+1] != hx[hash32[i] & 0xf]) return 0;
    }
    return 1;
}

/* ---- login state ---- */
static char g_username[64];
static char g_password_hash[80];   /* 64 hex chars + NUL */
static int  g_has_user;            /* 1 if username extracted */
static int  g_has_hash;            /* 1 if legacy passwordSha256 extracted */
static int  g_is_encrypted;        /* 1 if legacy conf buffer is XOR-encrypted */
static int  g_is_v2;
static int  g_allow_legacy;
static u32  g_conf_size;

typedef const char *(*cfg_get_fn)(const char *, const char *);
typedef int (*audit_fn)(const sec_audit_event *);

static const char *login_cfg(const char *section, const char *key) {
    if (!g_api || !g_api->bus) return 0;
    cfg_get_fn get = 0;
    if (g_api->bus->probe("kern.config.get", (void **)&get, 0) != 0) return 0;
    return get ? get(section, key) : 0;
}

static int login_cfg_bool(const char *section, const char *key, int def) {
    const char *v = login_cfg(section, key);
    return v ? (v[0] == '1') : def;
}

static void login_audit(u32 type, int result, u32 severity, const char *detail) {
    sec_audit_event ev;
    sec_bzero(&ev, sizeof(ev));
    ev.magic = SEC_AUDIT_MAGIC; ev.event_type = type; ev.result = result;
    ev.severity = severity;
    if (detail) {
        u32 n = 0;
        while (detail[n] && n + 1 < SEC_AUDIT_DETAIL_MAX) {
            ev.detail[n] = detail[n]; n++;
        }
        ev.detail[n] = 0;
    }
    if (g_api && g_api->bus) {
        audit_fn audit = 0;
        if (g_api->bus->probe("srv.security.audit", (void **)&audit, 0) == 0 && audit)
            audit(&ev);
    }
}

/* ---- UI layout ---- */
#define CARD_W  560
#define CARD_H  400

static void draw_login_card(u32 *fb, i64 card_x, i64 card_y, const char *pass, int active,
                            const char *msg, u32 msg_color, u32 fg) {
    u32 card = CARD_BG;
    u32 sub_fg = 0xFF6A6A6Au;
    /* Background + card */
    cursor_restore_bg(fb);
    restore_wallpaper_rect(fb, card_x - 24, card_y - 24, CARD_W + 48, CARD_H + 48);
    draw_card(fb, card_x, card_y, CARD_W, CARD_H, card);
    /* Title */
    fb_text(fb, "Deshab Login", card_x + 40, card_y + 40, fg, card);
    fb_text(fb, "Enter your password to continue", card_x + 40, card_y + 70, sub_fg, card);
    /* Username field */
    fb_text(fb, "Username", card_x + 40, card_y + 120, sub_fg, card);
    draw_rounded_input(fb, card_x + 40, card_y + 150, CARD_W - 80, 44,
                       g_has_user ? g_username : "(unknown)", 0, fg, card, 0);
    /* Password field */
    fb_text(fb, "Password", card_x + 40, card_y + 210, sub_fg, card);
    draw_rounded_input(fb, card_x + 40, card_y + 240, CARD_W - 80, 44, pass, 1, fg, card, active);
    /* Login button */
    {
        u32 btn_bg = ACCENT;
        fill_rounded_rect(fb, card_x + 40, card_y + 310, 160, 44, 3, btn_bg);
        fb_text(fb, "Login", card_x + 40 + 56, card_y + 310 + (44 - ASCII_H) / 2,
                0xFFFFFFFFu, btn_bg);
    }
    /* Status / error message */
    if (msg && msg[0]) {
        fb_text(fb, msg, card_x + 220, card_y + 322, msg_color, card);
    }
    /* Bottom hint */
    fb_text(fb, "Enter=login  Esc=cancel  Backspace=delete",
            card_x + 40, card_y + CARD_H - 28, DIM_FG, card);
    cursor_save_bg(fb, g_mouse_x, g_mouse_y);
    cursor_draw(fb, g_mouse_x, g_mouse_y);
}

/* Redraw only the password input field (avoids full card redraw on each keystroke) */
static void redraw_password_only(u32 *fb, i64 card_x, i64 card_y, const char *pass, u32 fg) {
    u32 card = CARD_BG;
    i64 fy = card_y + 240;
    cursor_restore_bg(fb);
    fill_rect(fb, card_x + 40, fy, CARD_W - 80, 44, card);
    draw_rounded_input(fb, card_x + 40, fy, CARD_W - 80, 44, pass, 1, fg, card, 1);
    cursor_save_bg(fb, g_mouse_x, g_mouse_y);
    cursor_draw(fb, g_mouse_x, g_mouse_y);
}

/* ---- credential verification ----
 * V2 uses salted PBKDF2-HMAC-SHA256. V1 remains available only when the
 * explicit security compatibility knob is enabled; its XOR/magic check is
 * legacy compatibility, not authenticated encryption.
 */
static u8 g_v1_plain[SEC_USERCONF_CAP];
static u32 g_v1_plain_size;

static int verify_password(const u8 *conf_buf, u32 conf_size, const char *password) {
    size_t plen = 0;
    while (password[plen] && plen < 256) plen++;
    if (g_is_v2) {
        int rc = sec_cred_verify_v2(conf_buf, conf_size,
                                    g_has_user ? g_username : 0,
                                    password, plen, 0);
        if (rc != 0) login_audit(SEC_AUDIT_EVENT_AUTH_FAIL, rc, 1, "v2 verifier");
        return rc == 0;
    }
    if (!g_allow_legacy) {
        login_audit(SEC_AUDIT_EVENT_AUTH_FAIL, CRED_E02_VERSION, 2, "legacy disabled");
        return 0;
    }
    int ok = 0;
    if (g_is_encrypted) {
        u8 hash[32];
        sha256(password, hash);
        u32 sz = conf_size > sizeof(g_v1_plain) ? sizeof(g_v1_plain) : conf_size;
        for (u32 i = 0; i < sz; i++) g_v1_plain[i] = conf_buf[i] ^ hash[i & 31];
        if (starts_with(g_v1_plain, sz, "DESHAB_USERCONF_V1")) {
            g_v1_plain_size = sz;
            if (!g_has_user) {
                conf_get_value(g_v1_plain, sz, "username", g_username, sizeof(g_username));
                if (g_username[0]) g_has_user = 1;
            }
            ok = 1;
        }
        sec_bzero(hash, sizeof(hash));
    } else if (g_has_hash) {
        u8 hash[32];
        sha256(password, hash);
        ok = hexeq(hash, g_password_hash);
        if (ok && conf_size <= sizeof(g_v1_plain)) {
            for (u32 i = 0; i < conf_size; i++) g_v1_plain[i] = conf_buf[i];
            g_v1_plain_size = conf_size;
        }
        sec_bzero(hash, sizeof(hash));
    }
    if (!ok) login_audit(SEC_AUDIT_EVENT_AUTH_FAIL, CRED_E06_VERIFIER, 1, "v1 verifier");
    return ok;
}

static void login_maybe_migrate_v1(const char *password, u32 password_len) {
    if (!g_v1_plain_size || g_conf_size > SEC_USERCONF_CAP) return;
    u8 salt[SEC_SALT_SIZE];
    u32 entropy = sec_random_salt(salt);
    char migrated[SEC_USERCONF_CAP];
    int n = sec_cred_migrate_v1(g_v1_plain, g_v1_plain_size,
                                password, password_len, salt, entropy,
                                migrated, sizeof(migrated));
    sec_bzero(salt, sizeof(salt));
    if (n < 0 || n > (int)sizeof(migrated)) {
        g_log->warn("[login] CRED-E08 migration encode failed; V1 file unchanged");
        login_audit(SEC_AUDIT_EVENT_CRED_MIGRATE, n, 1, "encode failed");
        sec_bzero(migrated, sizeof(migrated));
        return;
    }
    void *fn = 0;
    if (!g_api->bus || g_api->bus->probe("srv.fs.fat32.write_root_file", &fn, 0) != 0 || !fn) {
        g_log->warn("[login] CRED-E08 migration write service missing; V1 unchanged");
        sec_bzero(migrated, sizeof(migrated));
        return;
    }
    int (*write_root)(const char *, const u8 *, u32) =
        (int (*)(const char *, const u8 *, u32))fn;
    static const char user11[12] = "USER    CON";
    if (write_root(user11, (const u8 *)migrated, (u32)n) != 0) {
        g_log->warn("[login] CRED-E08 migration write failed; V1 unchanged");
        login_audit(SEC_AUDIT_EVENT_CRED_MIGRATE, CRED_E08_MIGRATE, 2, "write failed");
        sec_bzero(migrated, sizeof(migrated));
        return;
    }
    u8 *readback = 0; u32 readback_len = 0;
    fn = 0;
    int (*read_path)(const char *, u8 **, u32 *) = 0;
    if (g_api->bus->probe("srv.fs.fat32.read_path", (void **)&read_path, 0) == 0 && read_path)
        read_path(user11, &readback, &readback_len);
    if (!readback || readback_len != (u32)n ||
        !sec_consttime_eq(readback, migrated, (u32)n)) {
        g_log->panic("CRED-E08 V2 MIGRATION READBACK FAILED; MANUAL RESTORE REQUIRED");
        login_audit(SEC_AUDIT_EVENT_CRED_MIGRATE, CRED_E08_MIGRATE, 2, "readback failed");
        sec_bzero(migrated, sizeof(migrated));
        return;
    }
    g_log->info("[login] USER.CONF migrated from V1 to V2");
    login_audit(SEC_AUDIT_EVENT_CRED_MIGRATE, 0, 0, "v1 to v2");
    sec_bzero(migrated, sizeof(migrated));
}

/* ---- P6b：输入经服务总线（ps2mouse.drv 已初始化 PS/2）。
 * kbd 缺席 = 无法登录 → INPUT-E01 零降级 panic（fallback 下返回 -1）。 ---- */
static int input_open(void) {
    if (dkm_input_open(&g_input, g_api) != 0) {
        g_log->error("[login] srv.input.kbd.poll missing");
        g_log->panic("INPUT-E01 KBD POLL SERVICE MISSING");
        return -1;
    }
    if (!g_input.mouse_poll)
        g_log->warn("[login] srv.input.mouse.poll missing; mouse disabled (INPUT-E02)");
    return 0;
}

__attribute__((visibility("default")))
/* [DSK-E70] 原布局 guard 已删除：内嵌模糊壁纸（~1.8MB 数据）将雷区
 * （image+0x1EAE10 附近）整体吸收进壁纸像素区，写零不再可见/有害。 */

/* ===================================================================
 *  P4d 万物互联：DKM 驱动入口。driver_init 注册服务，login_run 执行登录。
 * =================================================================== */
static const struct dkm_log_api *g_log;
static const struct dkm_kernel_api *g_api;
static int g_login_ok;   /* 1 = 登录成功（经 srv.auth.result 暴露） */

static int login_run(void);   /* 前向声明（driver_init 注册用） */

static int *login_result_get(void) { return &g_login_ok; }

/* USER.CONF 自读（P4d）：经 srv.fs.fat32.read_path，8.3 名与 DSK/firstInit
 * 写盘一致（"USER    CON"，11 字符空格补足）。返回 0 成功。 */
static int login_load_userconf(const u8 **out_buf, u32 *out_size) {
    void *fn = 0;
    if (!g_api || !g_api->bus ||
        g_api->bus->probe("srv.fs.fat32.read_path", &fn, 0) != 0 || !fn) return -1;
    int (*rdp)(const char *, u8 **, u32 *) = (int (*)(const char *, u8 **, u32 *))fn;
    u8 *data = 0; u32 size = 0;
    if (rdp("USER    CON", &data, &size) != 0) return -1;
    *out_buf = data; *out_size = size;
    return 0;
}

__attribute__((visibility("default")))
int driver_init(const struct dkm_kernel_api *api, struct dkm_driver_handle *handle) {
    (void)handle;
    if (!api || !api->log) return -1;
    g_log = api->log;
    g_api = api;

    if (api->bus) {
        api->bus->register_service("srv.login.run", 1, (void *)login_run);
        api->bus->register_service("srv.auth.result", 1, (void *)login_result_get);
        g_log->info("[login] srv.login.run + srv.auth.result registered");
    }
    return 0;
}

static int login_run(void) {
    logl("[login] boot");

    logl("[login] calibrating TSC");
    tsc_calibrate_fi();

    /* P6b：消费者切到服务总线；IRQ1/IRQ12 已由 session.drv 解屏蔽。 */
    if (input_open() != 0) return 0;
    __asm__ volatile("sti" ::: "memory");
    if (g_input.mouse_poll) logl("[login] input: kbd+mouse via bus");
    else logl("[login] input: kbd via bus (mouse absent)");

    fb_a = (u64)g_api->fb_address;
    fb_w = g_api->fb_width;
    fb_h = g_api->fb_height;
    fb_p = g_api->fb_pitch;

    logl("[login] framebuffer ready");

    /* 光标初值与驱动快照对齐（避免首包从 400,300 跳到驱动位置）。 */
    if (g_input.mouse_valid) {
        g_mouse_x = g_input.mouse_x;
        g_mouse_y = g_input.mouse_y;
        if (g_mouse_x < 0) g_mouse_x = 0;
        if (g_mouse_y < 0) g_mouse_y = 0;
        if (g_mouse_x >= (int)fb_w - CURSZ) g_mouse_x = (int)fb_w - CURSZ;
        if (g_mouse_y >= (int)fb_h - CURSZ) g_mouse_y = (int)fb_h - CURSZ;
    }

    /* P4d：USER.CONF 经服务总线自读（不再经 ctx->reserved[0/1]） */
    const u8 *conf_buf = 0;
    u32 conf_size = 0;
    if (login_load_userconf(&conf_buf, &conf_size) != 0 || !conf_buf || conf_size == 0) {
        login_fatal("LOGIN-E03-NOUSERCONF");
        return 0;   /* g_login_ok 保持 0，调用方按未登录处理 */
    }
    logl("[login] conf data received");

    /* Initialize state */
    g_login_ok = 0;
    g_username[0] = 0;
    g_password_hash[0] = 0;
    g_v1_plain_size = 0;
    g_has_user = 0;
    g_has_hash = 0;
    g_is_encrypted = 0;
    g_is_v2 = 0;
    g_conf_size = conf_size;
    g_allow_legacy = login_cfg_bool("security", "allow_legacy_userconf", 0);

    if (starts_with(conf_buf, conf_size, "DESHAB_USERCONF_V2\n") ||
        starts_with(conf_buf, conf_size, "DESHAB_USERCONF_V2\r\n")) {
        g_is_v2 = 1;
        if (conf_get_value(conf_buf, conf_size, "username", g_username, sizeof(g_username)) == 0 &&
            g_username[0]) {
            g_has_user = 1;
            logl("[login] V2 salted credential");
        } else {
            login_fatal("CRED-E06-NO-USERNAME");
            return 0;
        }
    } else if (!g_allow_legacy) {
        /* 返回未认证，由 session 走 LOGIN-E03；fallback panic 也不能继续登录。 */
        g_log->error("[login] CRED-E02 legacy USER.CONF disabled; run FirstInit or enable controlled migration");
        login_audit(SEC_AUDIT_EVENT_AUTH_FAIL, CRED_E02_VERSION, 2, "legacy disabled");
        g_login_ok = 0;
        return 0;
    } else if (starts_with(conf_buf, conf_size, "DESHAB_USERCONF_V1")) {
        logl("[login] legacy plaintext V1 allowed for one-time migration");
        if (conf_get_value(conf_buf, conf_size, "username", g_username, sizeof(g_username)) == 0)
            g_has_user = 1;
        if (conf_get_value(conf_buf, conf_size, "passwordSha256", g_password_hash, sizeof(g_password_hash)) == 0)
            g_has_hash = 1;
        g_is_encrypted = 0;
    } else {
        logl("[login] legacy encrypted V1 allowed for one-time migration");
        g_is_encrypted = 1;
    }

    u32 fg = TEXT_FG;
    u32 *fb = (u32 *)(u64)fb_a;

    /* 背景：模糊化的桌面壁纸铺满全屏（卡片浮于其上） */
    draw_blur_wallpaper(fb);

    /* Card position (centered) */
    i64 card_x = ((i64)fb_w - CARD_W) / 2;
    i64 card_y = ((i64)fb_h - CARD_H) / 2;

    /* Initial message */
    const char *msg = "Enter password and press Enter";
    u32 msg_color = DIM_FG;

    /* Password input buffer */
    char pass[64];
    pass[0] = 0;
    int plen = 0;

    /* Draw initial UI（draw_login_card 内部已含光标 save+draw，
     * 此处不得重复 save——否则会把光标像素当背景存入，移动后留残影） */
    draw_login_card(fb, card_x, card_y, pass, 1, msg, msg_color, fg);

    /* Input loop */
    int shift = 0;
    int release = 0;
    for (;;) {
        /* 鼠标轮询：处理鼠标移动并更新光标 */
        if (ps2_mouse_poll()) {
            cursor_restore_bg(fb);
            cursor_save_bg(fb, g_mouse_x, g_mouse_y);
            cursor_draw(fb, g_mouse_x, g_mouse_y);
        }

        u8 sc;
        if (!dkm_input_kbd(&g_input, &sc)) { __asm__("pause"); continue; }
        if (!g_input_logged) {
            g_input_logged = 1;
            logl("[login] kbd event via srv.input.kbd.poll");
        }
        /* Handle extended (E0) sequences — ignore (no arrow keys needed for login) */
        if (sc == 0xE0) { continue; }
        /* Handle release (F0 in Set 2, or high bit in Set 1) */
        if (sc == 0xF0) { release = 1; continue; }
        if (release) { release = 0; /* track shift release below */ }

        /* Shift press/release */
        if (sc == 0x2A || sc == 0x36) { shift = 1; continue; }
        if (sc == 0xAA || sc == 0xB6) { shift = 0; continue; }

        /* Ignore high-bit (release in Set 1) */
        if (sc & 0x80) continue;

        /* Escape (sc 0x01) — skip login */
        if (sc == 0x01) {
            logl("[login] Esc pressed, login cancelled (not authenticated)");
            login_audit(SEC_AUDIT_EVENT_AUTH_FAIL, SEC_E05_STATE, 1, "cancelled");
            sec_bzero(pass, sizeof(pass));
            g_login_ok = 0;
            return 0;
        }

        char c = scan_to_ascii(sc, shift);
        if (!c) continue;

        if (c == '\n') {
            /* Submit password */
            if (plen == 0) {
                /* Empty password — show hint, don't verify */
                msg = "Password is empty";
                msg_color = ERROR_FG;
                draw_login_card(fb, card_x, card_y, pass, 1, msg, msg_color, fg);
                continue;
            }
            logl("[login] verifying password");
            int ok = verify_password(conf_buf, conf_size, pass);
            if (ok) {
                logl("[login] password correct");
                login_audit(SEC_AUDIT_EVENT_AUTH_OK, 0, 0,
                            g_is_v2 ? "v2 verifier" : "v1 migration");
                if (!g_is_v2) login_maybe_migrate_v1(pass, (u32)plen);
                sec_bzero(g_v1_plain, sizeof(g_v1_plain));
                g_v1_plain_size = 0;
                sec_bzero(g_password_hash, sizeof(g_password_hash));
                g_has_hash = 0;
                g_login_ok = 1;
                /* "Login successful" + 卡片下方旋转加载圆圈：
                 * 调用方在 login 返回后加载 desktop，圆圈给出加载反馈 */
                draw_login_card(fb, card_x, card_y, pass, 0,
                                "Login successful", 0xFF5FAF6Fu, fg);
                i64 scx = card_x + CARD_W / 2;
                i64 scy = card_y + CARD_H + 40;
                if (scy > (i64)fb_h - 30) scy = (i64)fb_h - 30;
                for (int f = 0; f < 90; f++) {   /* ~3s，转 90/8 圈 */
                    restore_wallpatch(fb, scx, scy, 30);  /* 清上一帧残迹 */
                    draw_spinner(fb, scx, scy, f);
                    delay_frame();
                }
                restore_wallpatch(fb, scx, scy, 30);      /* 停转后清干净 */
                sec_bzero(pass, sizeof(pass));
                return 1;
            } else {
                logl("[login] password wrong");
                msg = "Wrong password, try again";
                msg_color = ERROR_FG;
                /* Clear password */
                pass[0] = 0;
                plen = 0;
                draw_login_card(fb, card_x, card_y, pass, 1, msg, msg_color, fg);
                continue;
            }
        }

        if (c == 8) {
            /* Backspace */
            if (plen > 0) {
                pass[--plen] = 0;
                redraw_password_only(fb, card_x, card_y, pass, fg);
            }
            continue;
        }

        /* Regular character */
        if (plen < 62 && c >= 32 && c <= 126) {
            pass[plen++] = c;
            pass[plen] = 0;
            redraw_password_only(fb, card_x, card_y, pass, fg);
        }
    }   /* for(;;) 主循环：仅经内部 return 退出 */
    return g_login_ok;   /* 不可达，满足非 void 返回 */
}

/* ===================================================================
 *  DKM 驱动描述符 + 退出
 * =================================================================== */
static const char *const g_provides[] = { "login", "auth" };

__attribute__((visibility("default"), used))
const struct dkm_driver_desc driver_desc = {
    .magic = DKM_DRIVER_MAGIC, .abi_version = DKM_ABI_VERSION,
    .desc_size = sizeof(struct dkm_driver_desc),
    .name = "login", .version = "0.1.0", .vendor = "Deshab",
    .driver_class = DKM_CLASS_MISC, .stage = 4,
    .flags = DKM_F_NO_UNLOAD, .priority = 0,
    .depends = NULL, .depends_count = 0,
    .provides = g_provides, .provides_count = 2,
    .min_kernel_abi = 1,
};

__attribute__((visibility("default")))
int driver_exit(struct dkm_driver_handle *handle) {
    (void)handle; return 0;
}
