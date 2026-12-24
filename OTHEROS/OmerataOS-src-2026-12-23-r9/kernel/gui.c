#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "shell.h"
#include "ext4.h"
#include "timer.h"
#include "drivers.h"
#include "app.h"
#include "appapi.h"
#include "icons.h"
#include "settings.h"
#include "lock.h"
#include "cas.h"
#include "gui.h"
#include "notify.h"
#include "smp.h"
#include "clipboard.h"
#include "power.h"
#include "net.h"
#include "cron.h"

/* ------------------------------------------------------------------ layout */
#define TITLE_H 34
#define MENU_ROW 34

/* 当前正在绘制的窗口内容区原点（绝对坐标）。控件做悬停命中时要用它把
   局部坐标换算回屏幕坐标，否则鼠标位置和控件坐标根本不在一个坐标系里。 */
int gui_content_ox, gui_content_oy;

typedef struct {
    int x, y, w, h;
    int visible, running, zoomed;
    int zx, zy, zw, zh;          /* geometry to return to after a zoom    */
    const app_t *app;
    uint32_t t0;                 /* animation start (uptime ms), 0 = idle */
    int anim;                    /* 0 none 1 open 2 close 3 minimize 4 zoom */
    int ax, ay, aw, ah;          /* geometry at the start of the animation */
    int ox, oy, ow, oh;          /* launch / close origin (dock icon)      */
} win_t;

static win_t wins[APP_MAX];
static int win_n;
static int zorder[APP_MAX];

static int dock_x, dock_y;
static int apple_open = 0;
static int bar_open = -1;        /* index into the menu-bar menus           */
static int lp_open = 0, lp_sel = 0;
static int dock_hidden = 0;
static void *wm_app_priv;
void app_bind_priv(void *p) { wm_app_priv = p; }
void *app_current_priv(void) { return wm_app_priv; }
static uint32_t menu_t0, bar_t0, lp_t0;
static float dock_mag[APP_MAX + 2];
static float dock_tgt[APP_MAX + 2];   /* per-slot magnify target from the last draw */
static int drag_win = -1, drag_dx = 0, drag_dy = 0;
static int resize_win = -1, rs_w0, rs_h0, rs_mx, rs_my;

static uint32_t *bg = NULL;
static uint32_t *bg_blur = NULL;
static int dirty = 1;
static int dirty_after_paint;
static int screen_off = 0;

/* --------------------------------------------------------------- utilities */
static int in_rect(int px, int py, int x, int y, int w, int h)
{
    return px >= x && py >= y && px < x + w && py < y + h;
}

static int near_circle(int px, int py, int cx, int cy, int r)
{
    int dx = px - cx, dy = py - cy;
    return dx * dx + dy * dy <= r * r;
}

static uint32_t now_ms(void) { return timer_uptime_ms(); }

/* 0..1 progress of an animation started at t0, lasting dur ms */
static float anim_p(float t0, int dur)
{
    if (!t0 || dur <= 0) return 1.0f;
    uint32_t d = now_ms() - t0;
    if (d >= (uint32_t)dur) return 1.0f;
    return (float)d / (float)dur;
}

static float ease(float t) { return t * t * (3.0f - 2.0f * t); }
static float ease_out_cubic(float t) { float u = 1.0f - t; return 1.0f - u * u * u; }
static float ease_in_cubic(float t) { return t * t * t; }

static int ease_px(float t, int n) { return (int)(ease(t) * (float)n); }

/* Two dock hops over 420 ms, each hop is a shallow parabola. */
#define LAUNCH_MS 420
static int launch_pending = -1;
static void hot_corners_poll(int mx, int my, int left);
static int stage_visible(void);
static void draw_stage_rail(void);
static int stage_click(int mx, int my);
static uint32_t launch_t0;
static int win_inited[APP_MAX];      /* built-ins init lazily, once */
static int launch_hop_px(int idx)
{
    if (idx != launch_pending) return 0;
    float t = anim_p((float)launch_t0, LAUNCH_MS);
    if (t >= 1.0f) return 0;
    float p = t * 2.0f;
    if (p > 1.0f) p -= 1.0f;
    return (int)(4.0f * p * (1.0f - p) * 22.0f);
}

static int focus_id = -1;

static void notify_focus(int id)
{
    if (id == focus_id) return;
    if (focus_id >= 0 && wins[focus_id].app->focus) wins[focus_id].app->focus(0);
    focus_id = id;
    if (id >= 0 && wins[id].app->focus) wins[id].app->focus(1);
}

static void bring_front(int id)
{
    int pos = 0;
    for (int i = 0; i < win_n; i++) if (zorder[i] == id) pos = i;
    for (int i = pos; i < win_n - 1; i++) zorder[i] = zorder[i + 1];
    zorder[win_n - 1] = id;
}

static int focused_window(void)
{
    for (int i = win_n - 1; i >= 0; i--)
        if (wins[zorder[i]].visible) return zorder[i];
    return -1;
}

static void text_center(int x, int w, int y, const char *s, uint32_t color)
{
    int tw = gfx_text_width(s, 1);
    gfx_text(x + (w - tw) / 2, y, s, color, 1);
}

static void fmt2(char *out, int v)
{
    out[0] = (char)('0' + (v / 10) % 10);
    out[1] = (char)('0' + v % 10);
    out[2] = 0;
}

/* ------------------------------------------------------------- background */
static void build_bg_procedural(void)
{
    int W = gfx_width(), H = gfx_height();

    /* the fallback wallpaper is a handful of saturated blobs under a
       vertical gradient; frosted panels diffuse them into soft colour        */
    static const uint32_t pal[4][5] = {
        { RGB(8, 20, 46),   RGB(28, 82, 152),  RGB(24, 110, 255), RGB(110, 80, 240), RGB(0, 170, 240) },
        { RGB(34, 8, 44),   RGB(132, 32, 96),  RGB(255, 94, 120), RGB(255, 146, 64),  RGB(120, 40, 170) },
        { RGB(10, 12, 16),  RGB(42, 46, 56),   RGB(90, 98, 112),  RGB(30, 34, 44),    RGB(150, 160, 175) },
        { RGB(4, 28, 32),   RGB(10, 92, 96),   RGB(0, 200, 170),  RGB(60, 220, 180),  RGB(0, 140, 160) },
    };
    int p = gset.wallpaper;
    if (p < 0 || p > 3) p = 0;

    gfx_vgradient(0, 0, W, H, pal[p][0], pal[p][1]);
    gfx_glow((int)(W * 0.08), (int)(H * 0.04), 540, pal[p][2], 150);
    gfx_glow((int)(W * 0.88), (int)(H * 0.10), 460, pal[p][3], 120);
    gfx_glow((int)(W * 0.28), (int)(H * 0.74), 520, pal[p][4], 110);
    gfx_glow((int)(W * 0.74), (int)(H * 0.96), 560, pal[p][2], 120);
    gfx_glow((int)(W * 0.60), (int)(H * 0.46), 320, RGB(255, 255, 255), 30);

    /* fine diagonal streaks: the desktop shows them crisply, every frosted
       surface shows them smeared, which is what makes the glass readable */
    for (int i = -H; i < W; i += 56) {
        for (int y = 0; y < H; y++) {
            int x = i + y;
            if (x - 1 >= 0 && x - 1 < W) gfx_blend(x - 1, y, 1, 1, RGB(255, 255, 255), 8);
            if (x >= 0 && x < W) gfx_blend(x, y, 2, 1, RGB(255, 255, 255), 14);
            if (x + 2 < W) gfx_blend(x + 2, y, 1, 1, RGB(255, 255, 255), 8);
        }
    }
    if (bg) gfx_capture(bg);

}

static void build_bg(void)
{
    int W = gfx_width(), H = gfx_height();
    int photo = 0;

    /* wallpaper 0 is the photo shipped in /www/wallpaper.raw; it must load
       first, otherwise the desktop silently falls back to the procedural blobs
       and the glass tint changes with it. */
    if (!bg) bg = (uint32_t *)kmalloc((size_t)W * H * 4);
    if (bg && gset.wallpaper == 0) {
        uint32_t sz = 0;
        if (fs_readfile("/www/wallpaper.raw", bg, (uint32_t)(W * H * 4), &sz) == 0 &&
            sz == (uint32_t)(W * H * 4)) {
            photo = 1;
        } else if (W != 1024 || H != 768) {
            /* The shipped photo is 1024x768x32.  A machine that comes up in
               1280x720 or 800x600 used to fall through to the blobs and the
               user lost the glacier, so scale it instead of dropping it. */
            uint32_t *tmp = (uint32_t *)kmalloc(1024u * 768u * 4u);
            if (tmp) {
                sz = 0;
                if (fs_readfile("/www/wallpaper.raw", tmp, 1024u * 768u * 4u, &sz) == 0 &&
                    sz == 1024u * 768u * 4u) {
                    for (int y = 0; y < H; y++) {
                        int sy = y * 768 / H;
                        for (int x = 0; x < W; x++) {
                            int sx = x * 1024 / W;
                            bg[(uint32_t)y * W + x] = tmp[(uint32_t)sy * 1024 + sx];
                        }
                    }
                    photo = 1;
                }
                kfree(tmp);
            }
        }
    }
    /* last resort: no readable rootfs and no photo.  Draw ice, not the old
       multicolour blobs - a pale blue glacier gradient with crevasses reads
       as "the glacier wallpaper" even at 1280x720 or 1920x1080. */
    if (!photo && bg && gset.wallpaper == 0) {
        gfx_vgradient(0, 0, W, H, RGB(18, 52, 86), RGB(206, 232, 238));
        gfx_glow((int)(W * 0.30), (int)(H * 0.18), (W > H ? W : H) / 2, RGB(120, 200, 235), 130);
        gfx_glow((int)(W * 0.78), (int)(H * 0.55), (W > H ? W : H) / 2, RGB(235, 250, 255), 110);
        gfx_glow((int)(W * 0.10), (int)(H * 0.95), (W > H ? W : H) / 3, RGB(10, 30, 55), 120);
        for (int i = -H; i < W; i += 46) {
            for (int y = 0; y < H; y++) {
                int x = i + y / 2;
                if (x >= 0 && x < W) gfx_blend(x, y, 3, 1, RGB(255, 255, 255), 26);
                if (x + 3 >= 0 && x + 3 < W) gfx_blend(x + 3, y, 2, 1, RGB(40, 90, 130), 36);
            }
        }
        if (bg) gfx_capture(bg);
        photo = 1;
    }
    if (!photo) build_bg_procedural();

    if (!bg_blur) bg_blur = (uint32_t *)kmalloc((size_t)W * H * 4);
    if (bg_blur && bg) {
        memcpy(bg_blur, bg, (size_t)W * H * 4);
        gfx_blur_buffer(bg_blur, W, H, 22);
    }
}

void gui_rebuild_bg(void)
{
    build_bg();
    dirty = 1;
}

void gui_invalidate(void) { dirty = 1; }
void gui_invalidate_after(void) { dirty_after_paint = 1; }

/* ------------------------------------------------------------------ cursor */
#define CUR_W 16
#define CUR_H 22
static uint32_t cur_col[CUR_W * CUR_H];
static uint8_t  cur_a[CUR_W * CUR_H];

static const double arrow_pts[7][2] = {
    { 0.4, 0.4 }, { 0.4, 15.4 }, { 4.1, 11.6 }, { 6.4, 17.5 },
    { 8.9, 16.4 }, { 6.3, 10.7 }, { 11.1, 10.7 }
};
static double arrow_out[7][2];

static int in_poly(const double (*pts)[2], double px, double py)
{
    int inside = 0;
    for (int i = 0, j = 6; i < 7; j = i++) {
        double xi = pts[i][0], yi = pts[i][1];
        double xj = pts[j][0], yj = pts[j][1];
        if (((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / (yj - yi) + xi))
            inside = !inside;
    }
    return inside;
}

static void arrow_inflate(void)
{
    for (int i = 0; i < 7; i++) {
        int p = (i + 6) % 7, n = (i + 1) % 7;
        double ax = arrow_pts[i][0] - arrow_pts[p][0];
        double ay = arrow_pts[i][1] - arrow_pts[p][1];
        double bx = arrow_pts[n][0] - arrow_pts[i][0];
        double by = arrow_pts[n][1] - arrow_pts[i][1];
        double la = (ax < 0 ? -ax : ax) + (ay < 0 ? -ay : ay);
        double lb = (bx < 0 ? -bx : bx) + (by < 0 ? -by : by);
        if (la < 0.001) la = 0.001;
        if (lb < 0.001) lb = 0.001;
        double nx = (-ay / la) + (-by / lb);
        double ny = ( ax / la) + ( bx / lb);
        double len = (nx < 0 ? -nx : nx) + (ny < 0 ? -ny : ny);
        if (len < 0.001) len = 0.001;
        arrow_out[i][0] = arrow_pts[i][0] + nx / len * 1.15;
        arrow_out[i][1] = arrow_pts[i][1] + ny / len * 1.15;
    }
}

static void cursor_build(void)
{
    arrow_inflate();
    for (int y = 0; y < CUR_H; y++) {
        for (int x = 0; x < CUR_W; x++) {
            int black = 0, white = 0;
            for (int b = 0; b < 4; b++)
                for (int a = 0; a < 4; a++) {
                    double px = x - 0.5 + (a + 0.5) / 4.0;
                    double py = y - 0.5 + (b + 0.5) / 4.0;
                    if (in_poly(arrow_out, px, py)) {
                        if (in_poly(arrow_pts, px, py)) black++;
                        else white++;
                    }
                }
            int cov = black + white;
            if (!cov) { cur_a[y * CUR_W + x] = 0; continue; }
            cur_a[y * CUR_W + x] = (uint8_t)(cov * 255 / 16);
            int mix = white * 255 / cov;
            cur_col[y * CUR_W + x] = RGB((uint32_t)mix, (uint32_t)mix, (uint32_t)mix);
        }
    }
}

static void draw_cursor(int mx, int my)
{
    for (int y = 0; y < CUR_H; y++) {
        for (int x = 0; x < CUR_W; x++) {
            uint8_t a = cur_a[y * CUR_W + x];
            if (!a) continue;
            gfx_blend(mx + x, my + y, 1, 1, cur_col[y * CUR_W + x], a);
        }
    }
}

static uint32_t cur_back[CUR_W * CUR_H];
static int cur_bx = -1, cur_by = -1;

static void cursor_place(int mx, int my)
{
    if (cur_bx >= 0)
        gfx_blit_region(cur_back, CUR_W, 0, 0, CUR_W, CUR_H, cur_bx - 1, cur_by - 1);
    cur_bx = -1;
    gfx_read_region(cur_back, mx - 1, my - 1, CUR_W, CUR_H);
    draw_cursor(mx, my);
    cur_bx = mx;
    cur_by = my;
}

static void cursor_forget(void) { cur_bx = -1; }

/* ------------------------------------------------------------------ dock */
static char drag_file_buf[128];
const char *gui_drag_file(void) { return drag_file_buf; }
void gui_clear_drag_file(void) { drag_file_buf[0] = 0; }

static int icon_sz(void);
static int dock_apps[APP_MAX];
static int dock_app_n;
static int dock_menu_app = -1, dock_menu_x, dock_menu_y;
static void dock_metrics(void);
static int dock_drag_app = -1, dock_drag_moved, dock_drag_sx, dock_drag_sy;
static int ctx_open, ctx_x, ctx_y;
#define CTX_W 224
#define CTX_H 174
#define CTX_ITEM_H 30

/* Desktop shortcuts survive a reboot as app-id + pixel position.  Keeping
   the id (not the registry index) means a newly installed app cannot shift
   an old shortcut onto the wrong icon. */
#define DESK_MAX 16
typedef struct { int app; int x, y; } desk_icon_t;
static desk_icon_t desk_icons[DESK_MAX];
static int desk_n;

static void desk_save(void)
{
    char buf[512]; int n = 0;
    for (int i = 0; i < desk_n && n < (int)sizeof(buf) - 64; i++) {
        const char *id = wins[desk_icons[i].app].app->id;
        int k = 0;
        while (id[k] && n < (int)sizeof(buf) - 1) buf[n++] = id[k++];
        buf[n++] = ' ';
        int v = desk_icons[i].x;
        char t[12]; int q = 0;
        if (v == 0) t[q++] = '0';
        while (v) { t[q++] = (char)('0' + v % 10); v /= 10; }
        while (q) buf[n++] = t[--q];
        buf[n++] = ' ';
        v = desk_icons[i].y; q = 0;
        if (v == 0) t[q++] = '0';
        while (v) { t[q++] = (char)('0' + v % 10); v /= 10; }
        while (q) buf[n++] = t[--q];
        buf[n++] = '\n';
    }
    fs_writefile("/home/user/.desktop", buf, (uint32_t)n);
}

static void desk_load(void)
{
    char buf[512]; uint32_t sz = 0;
    desk_n = 0;
    if (fs_readfile("/home/user/.desktop", buf, sizeof(buf) - 1, &sz) != 0) return;
    buf[sz] = 0;
    int p = 0;
    while (buf[p] && desk_n < DESK_MAX) {
        char id[40]; int k = 0;
        while (buf[p] == ' ' || buf[p] == '\n') p++;
        while (buf[p] && buf[p] != ' ' && buf[p] != '\n' && k < 39) id[k++] = buf[p++];
        id[k] = 0;
        if (!k) break;
        while (buf[p] == ' ') p++;
        int x = 0, y = 0;
        while (buf[p] >= '0' && buf[p] <= '9') x = x * 10 + (buf[p++] - '0');
        while (buf[p] == ' ') p++;
        while (buf[p] >= '0' && buf[p] <= '9') y = y * 10 + (buf[p++] - '0');
        while (buf[p] && buf[p] != '\n') p++;
        if (buf[p] == '\n') p++;
        int a = app_index(id);
        if (a >= 0) {
            desk_icons[desk_n].app = a;
            desk_icons[desk_n].x = x;
            desk_icons[desk_n].y = y;
            desk_n++;
        }
    }
}

static void desk_add(int app, int x, int y)
{
    if (desk_n >= DESK_MAX) return;
    dock_metrics();
    for (int i = 0; i < desk_n; i++)
        if (desk_icons[i].app == app) { desk_icons[i].x = x; desk_icons[i].y = y; desk_save(); return; }
    int W = gfx_width();
    if (x < 24) x = 24;
    if (x > W - 92) x = W - 92;
    if (y < 48) y = 48;
    if (y > dock_y - 96) y = dock_y - 96;
    desk_icons[desk_n].app = app;
    desk_icons[desk_n].x = x;
    desk_icons[desk_n].y = y;
    desk_n++;
    desk_save();
}

static void desk_arrange(void)
{
    dock_metrics();
    int x = gfx_width() - 96, y = 54;
    for (int i = 0; i < desk_n; i++) {
        desk_icons[i].x = x;
        desk_icons[i].y = y;
        y += 92;
        if (y > dock_y - 92) { y = 54; x -= 86; }
    }
    desk_save();
}

static void draw_desk_icons(void)
{
    int mx = mouse_x(), my = mouse_y();
    for (int i = 0; i < desk_n; i++) {
        int x = desk_icons[i].x, y = desk_icons[i].y;
        int hov = in_rect(mx, my, x, y, 64, 78);
        if (hov) gfx_rrect_aa(x + 2, y + 2, 60, 60, 12, RGB(255, 255, 255), 26);
        icon_draw(wins[desk_icons[i].app].app->icon, x + 12, y + 8, 40);
        const char *nm = wins[desk_icons[i].app].app->dock_name;
        if (!nm) nm = wins[desk_icons[i].app].app->title;
        int tw = gfx_text_width(nm, 1);
        int tx = x + 32 - tw / 2;
        if (tx < x - 10) tx = x - 10;
        gfx_text_clipped(tx, y + 54, 84, nm, RGB(255, 255, 255), 1);
    }
}

static int desk_hit(int mx, int my)
{
    for (int i = desk_n - 1; i >= 0; i--)
        if (in_rect(mx, my, desk_icons[i].x, desk_icons[i].y, 64, 78)) return i;
    return -1;
}

static void ctx_action(int i)
{
    if (i == 0) {
        char p[80];
        ksnprintf(p, sizeof(p), "/home/user/新建文件夹");
        fs_mkdir(p);
        notify_post("桌面", "已创建 /home/user/新建文件夹", ICON_FOLDER);
    } else if (i == 1) {
        desk_arrange(); dirty = 1;
        notify_post("桌面", "桌面图标已整理", ICON_FOLDER);
    } else if (i == 2) {
        gset.wallpaper = (gset.wallpaper + 1) & 3;
        settings_save();
        gui_rebuild_bg();
        notify_post("桌面", wallpaper_name(gset.wallpaper), ICON_SETTINGS);
    } else {
        app_launch("settings");
    }
}

/* Dock shows only what fits with a real gutter.  Everything else stays
   reachable in Launchpad; nothing is squashed or overlapped. */
#define DOCK_MARGIN 12
static int dock_cap(void)
{
    int slot = icon_sz() + 2;          /* smallest allowed gutter */
    int avail = gfx_width() - 2 * DOCK_MARGIN - 32;
    int slots = avail / slot;
    int cap = slots - 2;
    if (cap < 1) cap = 1;
    if (cap > APP_MAX - 2) cap = APP_MAX - 2;
    return cap;
}

static int dock_rank(int idx)
{
    const char *id = wins[idx].app->id;
    if (!strcmp(id, "terminal") || !strcmp(id, "files") ||
        !strcmp(id, "editor") || !strcmp(id, "settings") ||
        !strcmp(id, "system") || !strcmp(id, "aonrope-store") ||
        !strcmp(id, "appinstaller") || !strcmp(id, "dev")) return 1000;
    if (!strcmp(id, "about")) return 700;
    if (!strcmp(id, "photos")) return 320;
    if (!strcmp(id, "paint")) return 280;
    if (!strcmp(id, "mines")) return 220;
    if (!strcmp(id, "calendar")) return 200;
    if (!strcmp(id, "activity")) return 180;
    if (!strcmp(id, "clock")) return 160;
    if (!strcmp(id, "notes")) return 140;
    if (!strcmp(id, "calc")) return 120;
    return 800;                        /* installed .copk apps */
}

static void dock_sync(void)
{
    dock_app_n = 0;
    for (int i = 0; i < win_n && dock_app_n < APP_MAX; i++)
        if (!(gset.dock_hide & (1u << i))) dock_apps[dock_app_n++] = i;

    int cap = dock_cap();
    while (dock_app_n > cap) {
        int pick = -1, pick_rank = 10000;
        for (int i = 0; i < dock_app_n; i++) {
            int r = dock_rank(dock_apps[i]);
            if (r < pick_rank) { pick_rank = r; pick = i; }
        }
        if (pick < 0) break;
        for (int i = pick; i + 1 < dock_app_n; i++) dock_apps[i] = dock_apps[i + 1];
        dock_app_n--;
    }
}

static int dock_app_index(int slot) { return (slot >= 2 && slot - 2 < dock_app_n) ? dock_apps[slot - 2] : -1; }
static int dock_slot(int app) { for (int i = 0; i < dock_app_n; i++) if (dock_apps[i] == app) return i + 2; return -1; }
static int dock_items(void) { dock_sync(); return 2 + dock_app_n; }

static int icon_sz(void)
{
    return gset.dock_size == 0 ? 40 : (gset.dock_size == 2 ? 54 : 46);
}

/* Gutter is a constant, the icon gives way instead: with 17 slots on a
   1024 px screen the old "shrink the gap to fit" rule squeezed it to 10 px
   and the dock looked packed. Air matters more than 4 px of icon. */
#define DOCK_GAP 14

static int dock_gap(void) { return DOCK_GAP; }

static int dock_icon(void)
{
    int items = dock_items();
    int avail = gfx_width() - 2 * DOCK_MARGIN - 32;
    int sz = icon_sz();
    int fit = avail / items - DOCK_GAP;   /* widest icon that still fits */
    if (sz > fit) sz = fit;
    if (sz < 34) sz = 34;
    return sz;
}

static int dock_h(void) { return dock_icon() + 42; }

static int dock_item_w(void) { return dock_icon() + dock_gap(); }
static int dock_w(void) { return 32 + dock_items() * dock_item_w(); }

static int dock_item_x(int i) { return dock_x + 16 + i * dock_item_w(); }

static void dock_metrics(void)
{
    dock_x = (gfx_width() - dock_w()) / 2;
    dock_y = gfx_height() - dock_h() - 12;
}

int gui_dock_visible(void) { return !dock_hidden; }
int gui_screen_h(void) { return dock_hidden ? gfx_height() : dock_y; }

static void dock_dot(int cx, int y, uint32_t color)
{
    gfx_circle_aa(cx, y, 3, color, 220);
}

static void draw_dock(void)
{
    if (dock_hidden) return;
    dock_metrics();

    int alpha = 128;
    if (gset.transparency < 100) alpha = 128 - (100 - gset.transparency) * 100 / 100;
    if (alpha < 60) alpha = 60;

    /* flat dock: one translucent slab, no gloss, no gradient halves */
    if (bg_blur) gfx_frost_cache(bg_blur, gfx_width(), gfx_height(),
                                 dock_x, dock_y, dock_w(), dock_h(), 18,
                                 RGB(12, 18, 30), (uint8_t)alpha);
    else gfx_frost_live(dock_x, dock_y, dock_w(), dock_h(), 18, 26, RGB(12, 18, 30), (uint8_t)alpha);
    gfx_rrect_aa(dock_x, dock_y, dock_w(), dock_h(), 18, RGB(18, 24, 36), 26);
    gfx_border_aa(dock_x, dock_y, dock_w(), dock_h(), 18, RGB(255, 255, 255), 34);

    int mx = mouse_x(), my = mouse_y();
    int focus = focused_window();
    int items = dock_items();
    int base = dock_icon();

    for (int i = 0; i < items; i++) {
        int ix = dock_item_x(i);
        int hov = in_rect(mx, my, ix, dock_y - 6, dock_item_w(), dock_h() + 6);

        /* mac-style magnify: the hovered icon grows, its neighbours a little */
        float target = hov ? 1.0f : 0.0f;
        dock_tgt[i] = target;
        dock_mag[i] += (target - dock_mag[i]) * 0.45f;

        int grow = dock_gap() - 2;
        if (grow > 6) grow = 6;
        if (grow < 0) grow = 0;
        int size = base + (int)(grow * dock_mag[i]);
        int icon = ICON_LOGO;
        int running = 0, active = 0;
        if (i == 0) {
            active = apple_open;
        } else if (i == 1) {
            icon = ICON_LPAD;
            active = lp_open;
        } else {
            int a = dock_app_index(i);
            if (a < 0) continue;
            icon = wins[a].app->icon;
            running = wins[a].running;
            active = wins[a].visible && focus == a;
        }

        if (active) {
            /* the highlight hugs the icon, not the whole slot, so a wider
               gutter does not turn it into a stripe */
            int pw = dock_icon() + 12;
            int px = ix + (dock_item_w() - pw) / 2;
            gfx_rrect_aa(px, dock_y + 3, pw, dock_h() - 6, 14, RGB(255, 255, 255), 32);
        }
        int hop = (i >= 2 && dock_app_index(i) >= 0) ? launch_hop_px(dock_app_index(i)) : 0;
        icon_draw(icon, ix + (dock_item_w() - size) / 2,
                  dock_y + (dock_h() - size) / 2 - (int)(4 * dock_mag[i]) - hop, size);

        if (running)
            dock_dot(ix + dock_item_w() / 2, dock_y + dock_h() - 11,
                     active ? RGB(190, 220, 255) : RGB(150, 180, 220));
    }

    int sep = dock_x + 16 + items * dock_item_w() + 6;
    gfx_blend(sep, dock_y + 18, 1, dock_h() - 36, RGB(255, 255, 255), 34);

}

static int dock_right_down(int mx, int my)
{
    if (dock_hidden) return 0;
    dock_metrics();
    for (int i = 2; i < dock_items(); i++) {
        if (!in_rect(mx, my, dock_item_x(i), dock_y, dock_item_w(), dock_h())) continue;
        int a = dock_app_index(i);
        if (a < 0) return 0;
        dock_menu_app = a;
        dock_menu_x = dock_item_x(i) - 60;
        dock_menu_y = dock_y - 98;
        if (dock_menu_x < 8) dock_menu_x = 8;
        if (dock_menu_x > gfx_width() - 218) dock_menu_x = gfx_width() - 218;
        gui_invalidate();
        return 1;
    }
    return 0;
}

static void draw_dock_menu(void)
{
    if (dock_menu_app < 0) return;
    int w = 210, h = 84;
    int x = dock_menu_x, y = dock_menu_y;
    gfx_frost_live(x, y, w, h, 14, 20, RGB(246, 249, 255), 210);
    gfx_border_aa(x, y, w, h, 14, RGB(255, 255, 255), 100);
    const app_t *a = wins[dock_menu_app].app;
    gfx_text_clipped(x + 14, y + 10, w - 28, a->dock_name ? a->dock_name : a->title, C_TEXT_DIM, 1);
    gfx_hline(x + 12, y + 28, w - 24, RGB(220, 226, 238));
    gfx_text(x + 14, y + 38, "打开", C_TEXT, 1);
    int hidden = (gset.dock_hide & (1u << dock_menu_app)) ? 1 : 0;
    gfx_text(x + 14, y + 60, hidden ? "在程序坞中保留" : "从程序坞中移除", C_TEXT, 1);
}

static const char *ctx_names[4] = { "新建文件夹", "整理桌面图标", "更换壁纸", "系统设置" };

static void draw_ctx_menu(void)
{
    if (!ctx_open) return;
    int x = ctx_x, y = ctx_y, w = CTX_W, h = CTX_H;
    gfx_frost_live(x, y, w, h, 14, 22, RGB(246, 249, 255), 214);
    gfx_border_aa(x, y, w, h, 14, RGB(255, 255, 255), 115);
    gfx_text(x + 14, y + 10, "桌面", C_TEXT_DIM, 1);
    gfx_hline(x + 12, y + 30, w - 24, RGB(212, 220, 233));
    int mx = mouse_x(), my = mouse_y();
    for (int i = 0; i < 4; i++) {
        int iy = y + 34 + i * CTX_ITEM_H;
        int hov = in_rect(mx, my, x + 6, iy, w - 12, CTX_ITEM_H - 2);
        if (hov) gfx_rrect_aa(x + 6, iy, w - 12, CTX_ITEM_H - 2, 8, RGB(46, 120, 220), 56);
        gfx_text(x + 16, iy + 6, ctx_names[i], C_TEXT, 1);
    }
}

/* ----------------------------------------------------------------- topbar */
static int menus_x[4] = { 132, 0, 0, 0 };
static const char *menu_names[4] = { "文件", "视图", "窗口", "帮助" };

static void topbar_layout(void)
{
    int x = 132;
    for (int i = 0; i < 4; i++) {
        menus_x[i] = x;
        x += gfx_text_width(menu_names[i], 1) + 20;
    }
}

static void draw_topbar(void)
{
    int W = gfx_width();
    int H = 30;
    topbar_layout();

    if (bg_blur) gfx_frost_cache(bg_blur, gfx_width(), gfx_height(),
                                 0, 0, W, H, 0, RGB(10, 16, 28), 120);
    else { gfx_blur_rect(0, 0, W, H, 0); gfx_blend(0, 0, W, H, RGB(10, 16, 28), 120); }
    gfx_blend(0, H - 1, W, 1, RGB(255, 255, 255), 26);

    int mx = mouse_x(), my = mouse_y();

    if (apple_open) gfx_rrect_aa(6, 4, 24, 22, 7, RGB(255, 255, 255), 60);
    icon_draw(ICON_LOGO, 10, 6, 18);
    gfx_text(30, 7, "Omerata", RGB(245, 250, 255), 1);
    gfx_text(30 + 8 * 7, 7, "OS", RGB(180, 215, 255), 1);

    for (int i = 0; i < 4; i++) {
        int mw0 = gfx_text_width(menu_names[i], 1) + 14;
        int hov = in_rect(mx, my, menus_x[i] - 6, 3, mw0, 24);
        if (bar_open == i) gfx_rrect_aa(menus_x[i] - 6, 3, mw0, 24,
                                        6, RGB(255, 255, 255), 60);
        else if (hov) gfx_rrect_aa(menus_x[i] - 6, 3, mw0, 24,
                                   6, RGB(255, 255, 255), 30);
        gfx_text(menus_x[i], 7, menu_names[i], RGB(222, 235, 252), 1);
    }

    int f = focused_window();
    if (f >= 0)
        text_center(0, W, 7, wins[f].app->title, RGB(240, 246, 255));

    int h, m, sec;
    time_now(&h, &m, &sec);
    char clk[8];
    int hh = h;
    int ampm = 0;
    if (!gset.clock24) { ampm = hh >= 12; hh = hh % 12; if (!hh) hh = 12; }
    fmt2(clk, hh); clk[2] = ':';
    fmt2(clk + 3, m); clk[5] = 0;

    int right = W - 14;
    if (!gset.clock24) {
        right -= 42;
        gfx_text(W - 14 - 32, 7, ampm ? "下午" : "上午", RGB(190, 210, 240), 1);
    }
    int tw = (int)strlen(clk) * 8;
    gfx_text(right - tw, 7, clk, RGB(250, 252, 255), 1);

    /* menu-bar extras: battery + wifi, kept to the left of the clock */
    int ex = right - tw - 18;
    gfx_rrect_aa(ex - 20, 12, 15, 8, 3, RGB(240, 248, 255), 120);
    gfx_rrect_aa(ex - 18, 13, 3, 6, 1, RGB(120, 240, 150), 220);
    gfx_rrect_aa(ex - 15, 13, 3, 6, 1, RGB(120, 240, 150), 220);
    gfx_rrect_aa(ex - 12, 13, 3, 6, 1, RGB(250, 220, 120), 200);
    gfx_rrect(ex - 4, 12, 2, 8, 1, RGB(230, 240, 255));
    gfx_circle_aa(ex - 60, 16, 6, RGB(235, 245, 255), 150);
    gfx_circle_aa(ex - 60, 16, 4, RGB(20, 30, 50), 210);
    for (int gi = 0; gi < 6; gi++) gfx_pixel(ex - 55 + gi, 21 + gi, RGB(235, 245, 255));
    gfx_circle_aa(ex - 34, 17, 5, RGB(235, 245, 255), 140);
    gfx_circle_aa(ex - 34, 17, 3, RGB(20, 30, 50), 200);
}

/* --------------------------------------------------------------- apple menu */
static int apple_rows(void) { return win_n + 5; }
static int apple_h(void) { return 44 + apple_rows() * MENU_ROW + 12; }

static void draw_apple_menu(void)
{
    if (!apple_open) return;
    float t = ease(anim_p(menu_t0, 130));
    int mx = 8, my = 30;
    int mw = 268, mh = apple_h();
    int dy = -(int)((1.0f - t) * 12);

    gfx_rrect_aa(mx + 6, my + dy + 10, mw, mh, 14, 0x000000, 46);
    gfx_frost_live(mx, my + dy, mw, mh, 14, 20, C_WHITE, 236);
    gfx_rrect_aa(mx, my + dy, mw, mh, 14, RGB(255, 255, 255), 60);
    gfx_border_aa(mx, my + dy, mw, mh, 14, RGB(120, 150, 195), 40);

    int mxs = mouse_x(), mys = mouse_y();
    int y = my + dy + 10;

    for (int i = 0; i < win_n; i++) {
        const app_t *a = wins[i].app;
        int hov = in_rect(mxs, mys, mx + 6, y - 4, mw - 12, MENU_ROW - 2);
        if (hov) gfx_rrect_aa(mx + 6, y - 4, mw - 12, MENU_ROW - 2, 7, C_ACCENT, 40);
        icon_draw(a->icon, mx + 12, y + 1, 22);
        gfx_text(mx + 42, y + 4, a->title, C_TEXT, 1);
        if (wins[i].running) {
            gfx_circle_aa(mx + mw - 16, y + 12, 4, RGB(120, 130, 145), 220);
        }
        y += MENU_ROW;
    }

    gfx_hline(mx + 10, y + 4, mw - 20, RGB(210, 218, 230));
    y += 12;

    static const char *tail[4] = { "系统设置…", "睡眠", "重新启动…", "关机…" };
    for (int i = 0; i < 4; i++) {
        int hov = in_rect(mxs, mys, mx + 6, y - 4, mw - 12, MENU_ROW - 2);
        if (hov) gfx_rrect_aa(mx + 6, y - 4, mw - 12, MENU_ROW - 2, 7, C_ACCENT, 40);
        gfx_text(mx + 14, y + 4, tail[i], C_TEXT, 1);
        if (i == 0) {
            int tw = 8 * (int)strlen(tail[i]);
            gfx_text(mx + mw - 22 - tw, y + 4, "", C_TEXT_FAINT, 1);
        }
        y += MENU_ROW;
    }
}

/* ------------------------------------------------------------- menu bar menus */
static const char *bar_items[4][5] = {
    { "新建终端", "新建备忘录", "关闭窗口", 0, 0 },
    { "进入全屏", "显示程序坞", "启动台", 0, 0 },
    { "最小化", "缩放", "前置所有窗口", 0, 0 },
    { "系统设置", "关于本机", 0, 0, 0 },
};

static int bar_item_n(int m) { int n = 0; while (n < 5 && bar_items[m][n]) n++; return n; }

static void draw_bar_menu(void)
{
    if (bar_open < 0) return;
    float t = ease(anim_p(bar_t0, 130));
    int m = bar_open;
    int mx = menus_x[m] - 8;
    int mw = 232, mh = 12 + bar_item_n(m) * MENU_ROW;
    int my = 30 - (int)((1.0f - t) * 10);

    gfx_rrect_aa(mx + 5, my + 8, mw, mh, 12, 0x000000, 40);
    gfx_frost_live(mx, my, mw, mh, 12, 18, C_WHITE, 238);
    gfx_rrect_aa(mx, my, mw, mh, 12, RGB(255, 255, 255), 56);
    gfx_border_aa(mx, my, mw, mh, 12, RGB(120, 150, 195), 40);

    int mxs = mouse_x(), mys = mouse_y();
    for (int i = 0; i < bar_item_n(m); i++) {
        int y = my + 7 + i * MENU_ROW;
        int hov = in_rect(mxs, mys, mx + 6, y - 4, mw - 12, MENU_ROW - 2);
        if (hov) gfx_rrect_aa(mx + 6, y - 4, mw - 12, MENU_ROW - 2, 7, C_ACCENT, 40);
        gfx_text(mx + 14, y + 4, bar_items[m][i], C_TEXT, 1);
    }
}

static void bar_action(int m, int i);

/* --------------------------------------------------------------- launchpad */
static void launchpad_layout(int *cols_out, int *cw_out, int *ch_out,
                             int *ox_out, int *oy_out)
{
    int W = gfx_width(), H = gfx_height();
    int cols = win_n > 12 ? 6 : 5;
    int rows = win_n ? (win_n + cols - 1) / cols : 1;
    int cell_w = (W - 80) / cols;
    if (cell_w > 148) cell_w = 148;
    int cell_h = (H - 220) / rows;
    if (cell_h > 128) cell_h = 128;
    if (cell_h < 96) cell_h = 96;
    int total_w = cols * cell_w;
    *cols_out = cols; *cw_out = cell_w; *ch_out = cell_h;
    *ox_out = (W - total_w) / 2 + (cell_w - 72) / 2;
    *oy_out = 112;
}

static void draw_launchpad(void)
{
    if (!lp_open) return;
    int W = gfx_width(), H = gfx_height();
    float t = ease(anim_p(lp_t0, 200));

    gfx_reset_clip();
    (void)t;
    if (bg_blur) {
        gfx_blit(bg_blur, W);
        gfx_blend(0, 0, W, H, RGB(8, 12, 20), 58);
    } else {
        gfx_fill(0, 0, W, H, RGB(12, 17, 27));
    }

    int cols, cell_w, cell_h, ox, oy;
    launchpad_layout(&cols, &cell_w, &cell_h, &ox, &oy);
    if (lp_sel >= win_n) lp_sel = win_n ? win_n - 1 : 0;
    if (lp_sel < 0) lp_sel = 0;

    int mx = mouse_x(), my = mouse_y();
    for (int i = 0; i < win_n; i++) {
        int r = i / cols, c = i % cols;
        int cx = ox + c * cell_w;
        int cy = oy + r * cell_h;
        int size = 64;
        int dx = cx + (72 - size) / 2;
        int dy = cy + (72 - size) / 2;
        int hov = in_rect(mx, my, cx, cy, 72, 78);
        if (i == lp_sel) {
            gfx_rrect_aa(cx - 10, cy - 12, 92, 104, 16, RGB(255, 255, 255), 40);
            gfx_border_aa(cx - 10, cy - 12, 92, 104, 16, RGB(255, 255, 255), 195);
        } else if (hov) {
            gfx_rrect_aa(cx - 8, cy - 10, 88, 100, 14, RGB(255, 255, 255), 26);
        }
        icon_draw(wins[i].app->icon, dx, dy, size);
        const char *name = wins[i].app->dock_name ? wins[i].app->dock_name : wins[i].app->title;
        text_center(cx - 8, 88, cy + 78, name, RGB(240, 246, 255));
    }
}

/* ------------------------------------------------------------------ window */
static int light_cx(win_t *w, int i)
{
    return w->x + 22 + i * 22;
}

static int lights_hot(int mx, int my, win_t *w)
{
    for (int i = 0; i < 3; i++)
        if (near_circle(mx, my, light_cx(w, i), w->y + 17, 11)) return 1;
    return 0;
}

static void draw_lights(win_t *w, int mx, int my)
{
    int cy = w->y + 17;
    int hot = lights_hot(mx, my, w);
    uint32_t cols[3] = { RGB(255, 95, 87), RGB(254, 188, 46), RGB(40, 200, 64) };
    int glyph_hot = hot && (mx >= light_cx(w, 0) - 9);
    for (int i = 0; i < 3; i++) {
        int cx = light_cx(w, i);
        gfx_circle_aa(cx, cy, 7, cols[i], 255);
        gfx_circle_aa(cx, cy, 7, RGB(255, 255, 255), 22);
        gfx_border_aa(cx - 7, cy - 7, 14, 14, 7, RGB(0, 0, 0), 18);
        if (!glyph_hot) continue;
        uint32_t gc = RGB(40, 30, 20);
        if (i == 0) {
            gfx_line(cx - 3, cy - 3, cx + 3, cy + 3, 3, gc, 200);
            gfx_line(cx + 3, cy - 3, cx - 3, cy + 3, 3, gc, 200);
        } else if (i == 1) {
            gfx_line(cx - 4, cy, cx + 4, cy, 3, gc, 200);
        } else {
            gfx_line(cx, cy - 4, cx, cy + 4, 3, gc, 200);
            gfx_line(cx - 4, cy, cx + 4, cy, 3, gc, 200);
        }
    }
}

/* rect of a window during its current animation; returns the wash alpha */
static void win_rect(win_t *w, int *rx, int *ry, int *rw, int *rh, int *wash)
{
    *rx = w->x; *ry = w->y; *rw = w->w; *rh = w->h; *wash = 0;

    if (w->anim == 1) {
        float t = ease_out_cubic(anim_p((float)w->t0, 320));
        float u = 1.0f - t;
        *wash = (int)(u * 150);
        int cx = w->ox + w->ow / 2;
        int cy = w->oy + w->oh / 2;
        int tx = w->x + w->w / 2;
        int ty = w->y + w->h / 2;
        /* quadratic arc: starts at the dock icon, peaks slightly above the
           straight line, settles into the window frame */
        *rw = w->ow + (int)((w->w - w->ow) * t);
        *rh = w->oh + (int)((w->h - w->oh) * t);
        int ncx = cx + (int)((tx - cx) * t);
        int ncy = cy + (int)((ty - cy) * t) - (int)(u * t * 46);
        *rx = ncx - *rw / 2;
        *ry = ncy - *rh / 2;
    } else if (w->anim == 2) {
        float t = ease_in_cubic(anim_p(w->t0, 230));
        *wash = (int)(t * 160);
        int cx = w->x + w->w / 2, cy = w->y + w->h / 2;
        int tx = w->ox + w->ow / 2, ty = w->oy + w->oh / 2;
        *rw = w->w - (int)((w->w - w->ow) * t);
        *rh = w->h - (int)((w->h - w->oh) * t);
        *rx = cx + (int)((tx - cx) * t) - *rw / 2;
        *ry = cy + (int)((ty - cy) * t) - *rh / 2;
    } else if (w->anim == 3) {
        float t = ease(anim_p(w->t0, 240));
        *wash = (int)(t * 150);
        *ry = w->y + (int)(t * (dock_y - w->y));
        int shrink = ease_px(t, w->w / 3);
        *rx = w->x + shrink; *rw = w->w - 2 * shrink;
    } else if (w->anim == 4) {
        float t = ease(anim_p(w->t0, 240));
        *rx = w->ax + (int)((w->x - w->ax) * t);
        *ry = w->ay + (int)((w->y - w->ay) * t);
        *rw = w->aw + (int)((w->w - w->aw) * t);
        *rh = w->ah + (int)((w->h - w->ah) * t);
    }
}

static void draw_window(int id, int mx, int my)
{
    win_t *w = &wins[id];
    if (!w->visible) return;

    int rx, ry, rw, rh, wash;
    win_rect(w, &rx, &ry, &rw, &rh, &wash);
    if (rw < 60 || rh < 40) return;

    /* 阴影改成 6 层等间距的低透明度外扩（每层 alpha 6，从 1px 铺到 11px）。
       原来只有 3 层、alpha 8/14/24，层与层之间差 4~6px、透明度差一倍，
       在窗口下沿会露出三条硬边 —— 放大看就是一圈圈的"断层"。
       现在每层只差 2px、alpha 一样，叠加出来的过渡是连续的。 */
    for (int i = 0; i < 6; i++) {
        int s = 1 + i * 2;                          /* 1,3,5,7,9,11 */
        gfx_rrect_aa(rx - s, ry + 8 + s, rw + 2 * s, rh + s, 14 + s,
                     0x000000, 6);
    }
    int tr = gset.transparency;
    int body_a = 252 - (100 - tr) * 40 / 100;
    if (body_a >= 250)
        gfx_rrect(rx, ry, rw, rh, 14, RGB(252, 253, 255));   /* opaque fast path */
    else
        gfx_rrect_aa(rx, ry, rw, rh, 14, RGB(252, 253, 255), (uint8_t)body_a);
    gfx_border_aa(rx, ry, rw, rh, 14, RGB(120, 150, 195), 70);
    gfx_rrect_aa(rx, ry, rw, 40, 14, RGB(255, 255, 255), 30);
    gfx_blend(rx + 12, ry + TITLE_H, rw - 24, 1, RGB(190, 203, 222), 190);

    const app_t *a = w->app;
    if (rw >= 340) icon_draw(a->icon, rx + 84, ry + 8, 18);
    text_center(rx, rw, ry + 9, a->title, C_TEXT);

    /* the traffic lights live in a copy of the window rect for hit maths */
    win_t tmp = *w;
    tmp.x = rx; tmp.y = ry; tmp.w = rw; tmp.h = rh;
    draw_lights(&tmp, mx, my);

    int cx = rx + 14, cy = ry + TITLE_H + 10;
    int cw = rw - 28, ch = rh - TITLE_H - 22;
    gfx_set_clip(cx, cy, cw, ch);
    app_bind_priv(a->priv);
    gui_content_ox = cx;
    gui_content_oy = cy;
    if (a->draw) a->draw(cx, cy, cw, ch);
    app_bind_priv(0);
    gfx_reset_clip();

    if (wash > 0)
        gfx_rrect_aa(rx, ry, rw, rh, 14, RGB(6, 10, 20), (uint8_t)(wash > 255 ? 255 : wash));
}

/* ------------------------------------------------------------------ paint */
/* ---- Control Center: menu-bar panel with toggles and a level bar ------ */
static int cc_open = 0;
static int cc_wifi = 1, cc_dnd = 0, cc_night = 0, cc_level = 62;

static void draw_control_center(void)
{
    int W = gfx_width();
    int w = 300, x = W - w - 12, y = 34, h = 258;
    gfx_rrect_aa(x, y, w, h, 18, RGB(250, 252, 255), 238);
    gfx_text(x + 18, y + 12, "控制中心", RGB(96, 106, 122), 1);

    const char *names[4] = { "无线网络", "勿扰模式", "夜览", "舞台管理器" };
    int st[4] = { cc_wifi, cc_dnd, cc_night, gui_stage_state() };
    for (int i = 0; i < 4; i++) {
        int bx = x + 14 + (i % 2) * 146;
        int by = y + 38 + (i / 2) * 62;
        gfx_rrect_aa(bx, by, 138, 54, 12, st[i] ? RGB(47, 107, 255) : RGB(232, 238, 248), 255);
        gfx_text(bx + 12, by + 10, names[i], st[i] ? RGB(255, 255, 255) : RGB(40, 48, 62), 1);
        gfx_text(bx + 12, by + 30, st[i] ? "开" : "关",
                 st[i] ? RGB(210, 226, 255) : RGB(140, 148, 162), 1);
    }

    int sy = y + h - 46;
    gfx_text(x + 16, sy, "亮度", RGB(96, 106, 122), 1);
    gfx_rrect_aa(x + 120, sy + 4, w - 140, 8, 4, RGB(212, 220, 234), 255);
    gfx_rrect_aa(x + 120, sy + 4, (w - 140) * cc_level / 100, 8, 4, RGB(47, 107, 255), 255);
}

/* ---- Spotlight: menu-bar search over installed apps ------------------- */
static int  sp_open = 0, sp_len = 0;
static char sp_q[32];

static int sp_lc(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static int sp_has(const char *hay, const char *needle)
{
    if (!needle[0]) return 1;
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (hay[i + k] && needle[k] && sp_lc(hay[i + k]) == sp_lc(needle[k])) k++;
        if (!needle[k]) return 1;
    }
    return 0;
}

#define SP_IDX   200
#define SP_MAXR  9

static char     sp_ipath[SP_IDX][96];
static char     sp_ititle[SP_IDX][28];      /* app display name */
static uint8_t  sp_ikind[SP_IDX];           /* 0 app, 1 file, 2 dir */
static uint32_t sp_isize[SP_IDX];
static int      sp_i_n;
static int      sp_res_i[SP_MAXR];
static int      sp_res_n, sp_sel;

static void sp_push(const char *path, int kind, uint32_t size)
{
    if (sp_i_n >= SP_IDX) return;
    int k = 0;
    while (path[k] && k < 95) { sp_ipath[sp_i_n][k] = path[k]; k++; }
    sp_ipath[sp_i_n][k] = 0;
    sp_ikind[sp_i_n] = (uint8_t)kind;
    sp_isize[sp_i_n] = size;
    sp_i_n++;
}

static void sp_scan(const char *dir, int depth, int maxd)
{
    if (depth > maxd || sp_i_n >= SP_IDX) return;
    fs_dirent_t e[20];
    int n = 0;
    if (fs_listdir(dir, e, 20, &n) != 0) return;
    for (int i = 0; i < n && sp_i_n < SP_IDX; i++) {
        if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
        if (e[i].name[0] == '.') continue;
        if (depth == 0 && (!strcmp(e[i].name, "proc") || !strcmp(e[i].name, "dev"))) continue;
        char full[96];
        if (!strcmp(dir, "/")) ksnprintf(full, sizeof(full), "/%s", e[i].name);
        else ksnprintf(full, sizeof(full), "%s/%s", dir, e[i].name);
        sp_push(full, e[i].type == FS_TYPE_DIR ? 2 : 1, e[i].size);
        if (e[i].type == FS_TYPE_DIR) sp_scan(full, depth + 1, maxd);
    }
}

/* one pass while the panel opens: apps first, then /home deep and / shallow */
static void sp_build(void)
{
    sp_i_n = 0;
    for (int i = 0; i < win_n && sp_i_n < SP_IDX; i++) {
        int before = sp_i_n;
        sp_push(wins[i].app->id, 0, 0);
        if (sp_i_n > before) {
            const char *tt = wins[i].app->title ? wins[i].app->title : "";
            int k = 0;
            while (tt[k] && k < 27) { sp_ititle[sp_i_n - 1][k] = tt[k]; k++; }
            sp_ititle[sp_i_n - 1][k] = 0;
        }
    }
    sp_scan("/home", 0, 4);
    sp_scan("/", 0, 1);
}

static void sp_filter(void)
{
    sp_res_n = 0; sp_sel = 0;
    for (int i = 0; i < sp_i_n && sp_res_n < SP_MAXR; i++) {
        const char *path = sp_ipath[i];
        const char *base = path;
        for (const char *q = path; *q; q++) if (*q == '/') base = q + 1;
        int hit = sp_has(base, sp_q) || sp_has(path, sp_q);
        if (!hit && sp_ikind[i] == 0) hit = sp_has(sp_ititle[i], sp_q);
        if (hit) sp_res_i[sp_res_n++] = i;
    }
}

static void sp_run(int r)
{
    if (r < 0 || r >= sp_res_n) return;
    int i = sp_res_i[r];
    if (sp_ikind[i] == 0) { app_launch(sp_ipath[i]); sp_open = 0; dirty = 1; return; }
    if (sp_ikind[i] == 1) { gui_quicklook(sp_ipath[i]); return; }   /* closes the panel */
    notify_post("文件夹", sp_ipath[i], ICON_FOLDER);
    sp_open = 0; dirty = 1;
}

static void draw_spotlight(void)
{
    if (!sp_open) return;
    int W = gfx_width();
    int w = 600;
    if (w > W - 60) w = W - 60;
    int x = (W - w) / 2, y = 92;
    int rows = sp_res_n;
    if (rows > SP_MAXR) rows = SP_MAXR;
    int h = 56 + (rows ? rows * 34 + 12 : 44) + 30;

    gfx_rrect_aa(x, y, w, h, 16, RGB(252, 253, 255), 244);
    gfx_border_aa(x, y, w, h, 16, RGB(206, 216, 232), 200);

    gfx_text(x + 22, y + 14, "聚焦搜索", RGB(120, 132, 152), 1);
    gfx_text(x + w - 20 - gfx_text_width("esc 关闭", 1), y + 14, "esc 关闭", RGB(150, 158, 172), 1);
    if (sp_q[0]) gfx_text_clipped(x + 22, y + 31, w - 44, sp_q, RGB(24, 32, 48), 2);
    else         gfx_text(x + 22, y + 36, "搜索应用、文件、文件夹", RGB(150, 158, 172), 1);
    gfx_hline(x + 1, y + 55, w - 2, RGB(222, 228, 238));

    for (int i = 0; i < rows; i++) {
        int ix = sp_res_i[i];
        int ry = y + 62 + i * 34;
        if (i == sp_sel) gfx_rrect_aa(x + 8, ry - 4, w - 16, 30, 8, RGB(232, 240, 255), 245);
        uint32_t bc = sp_ikind[ix] == 0 ? RGB(47, 107, 255)
                     : sp_ikind[ix] == 1 ? RGB(122, 134, 154) : RGB(86, 106, 136);
        gfx_rrect_aa(x + 16, ry + 2, 18, 18, 5, bc, 255);
        const char *bl = sp_ikind[ix] == 0 ? "A" : sp_ikind[ix] == 1 ? "F" : "D";
        gfx_text(x + 22, ry + 6, bl, RGB(255, 255, 255), 1);

        const char *path = sp_ipath[ix];
        const char *base = path;
        for (const char *q = path; *q; q++) if (*q == '/') base = q + 1;
        gfx_text_clipped(x + 44, ry + 5, w - 200, base, RGB(24, 32, 48), 1);

        char meta[32];
        if (sp_ikind[ix] == 0) ksnprintf(meta, sizeof(meta), "app  %s", sp_ititle[ix]);
        else if (sp_ikind[ix] == 1) ksnprintf(meta, sizeof(meta), "%u B", (unsigned)sp_isize[ix]);
        else strcpy(meta, "文件夹");
        gfx_text(x + w - 20 - gfx_text_width(meta, 1), ry + 6, meta, RGB(150, 158, 172), 1);
    }
    if (!rows) {
        char m[72];
        if (sp_q[0]) ksnprintf(m, sizeof(m), "no match for \"%s\"", sp_q);
        else strcpy(m, "输入以搜索应用、文件与文件夹");
        gfx_text_clipped(x + 22, y + 68, w - 44, m, RGB(150, 158, 172), 1);
    }

    char f[64];
    ksnprintf(f, sizeof(f), "%d 个结果   回车打开   ↑↓ 移动", sp_res_n);
    gfx_text(x + 22, y + h - 22, f, RGB(150, 158, 172), 1);
}

static int pb_open, pb_sel;          /* Cmd+Shift+V pasteboard picker */

static void draw_pasteboard(void)
{
    int W = gfx_width();
    int n = clip_count();
    int w = 540, h = 62 + (n ? n * 30 + 10 : 46);
    int x = (W - w) / 2, y = 96;
    gfx_rrect_aa(x, y, w, h, 16, RGB(255, 255, 255), 255);
    gfx_text(x + 20, y + 14, "剪贴板", RGB(120, 132, 152), 1);
    gfx_text(x + w - 20 - gfx_text_width("Cmd+Shift+V 回车粘贴", 1), y + 14, "Cmd+Shift+V 回车粘贴", RGB(150, 158, 172), 1);
    if (!n) {
        gfx_text(x + 20, y + 50, "剪贴板为空", RGB(150, 158, 172), 1);
        return;
    }
    for (int i = 0; i < n; i++) {
        int ry = y + 52 + i * 30;
        if (i == pb_sel) gfx_rrect_aa(x + 8, ry - 5, w - 16, 26, 8, RGB(232, 240, 255), 235);
        char num[8]; ksnprintf(num, sizeof(num), "%d", i + 1);
        gfx_text(x + 18, ry, num, RGB(150, 158, 172), 1);
        char line[72];
        clip_history(i, line, sizeof(line));
        for (int k = 0; line[k]; k++) if (line[k] == '\n' || line[k] == '\t') line[k] = ' ';
        gfx_text_clipped(x + 44, ry, w - 60, line, RGB(24, 32, 48), 1);
    }
}

/* ===================================================== system interaction == *
 * Mission Control, the Cmd+Tab switcher, Quick Look and screenshots. All of
 * them are overlays that live above the window manager but below the lock
 * screen, and every one of them is driven by the key-event API in drivers.h.
 */
#define MC_MAX   4
#define MC_CAP_W 400
#define MC_CAP_H 300

/* window-manager helpers defined further down; the overlays above call them */
static void app_close(int id);
static void app_minimize(int id);
static void app_zoom(int id);
static void bring_front(int id);
static void notify_focus(int id);
static int  focused_window(void);

static int mc_open, mc_t0, mc_n;
static int mc_slot[MC_MAX];
static uint32_t *mc_thumb[MC_MAX];
static int mc_tw[MC_MAX], mc_th[MC_MAX];

static int sw_open, sw_sel;
static uint32_t sw_t0;

static int ql_open, ql_scroll;
static char ql_path[200];
static uint32_t ql_t0;



static int shot_pending, shot_n = 1;
static char sel_path[200];
static int sel_is_dir;

static int dbl_click;

void gui_selection(const char *path, int is_dir)
{
    int i = 0;
    if (path) while (path[i] && i < (int)sizeof(sel_path) - 1) { sel_path[i] = path[i]; i++; }
    sel_path[i] = 0;
    sel_is_dir = is_dir;
}

void gui_quicklook(const char *path)
{
    if (!path || !path[0]) return;
    int i = 0;
    while (path[i] && i < (int)sizeof(ql_path) - 1) { ql_path[i] = path[i]; i++; }
    ql_path[i] = 0;
    ql_open = 1; ql_scroll = 0; ql_t0 = now_ms();
    mc_open = 0; sw_open = 0; sp_open = 0; lp_open = 0;
    dirty = 1;
}

static void mc_toast_shot(const char *path)
{
    notify_post("截图已保存", path, ICON_PHOTOS);
}

/* Snapshot every visible window out of the frame that is already on screen.
   Mission Control then scales these, the way macOS freezes live windows. */
static void mc_capture(void)
{
    int fw, fh, fp;
    const uint32_t *front = gfx_front(&fw, &fh, &fp);
    mc_n = 0;
    if (!front) return;
    for (int i = win_n - 1; i >= 0 && mc_n < MC_MAX; i--) {
        int id = zorder[i];
        win_t *w = &wins[id];
        if (!w->visible || w->anim || w->w < 40 || w->h < 40) continue;
        int tw = w->w / 2, th = w->h / 2;
        if (tw > MC_CAP_W) tw = MC_CAP_W;
        if (th > MC_CAP_H) th = MC_CAP_H;
        if (tw < 24) tw = 24;
        if (th < 18) th = 18;
        if (!mc_thumb[mc_n] || mc_tw[mc_n] != tw || mc_th[mc_n] != th) {
            uint32_t *buf = (uint32_t *)kmalloc((size_t)tw * th * 4);
            if (!buf) break;
            mc_thumb[mc_n] = buf;
            mc_tw[mc_n] = tw;
            mc_th[mc_n] = th;
        }
        uint32_t *dst = mc_thumb[mc_n];
        for (int y = 0; y < th; y++) {
            int sy0 = w->y + (int)((long)y * w->h / th);
            int sy1 = w->y + (int)((long)(y + 1) * w->h / th);
            if (sy1 <= sy0) sy1 = sy0 + 1;
            if (sy0 < 0 || sy0 >= fh) { for (int x = 0; x < tw; x++) dst[y * tw + x] = RGB(24, 28, 38); continue; }
            for (int x = 0; x < tw; x++) {
                int sx0 = w->x + (int)((long)x * w->w / tw);
                int sx1 = w->x + (int)((long)(x + 1) * w->w / tw);
                if (sx1 <= sx0) sx1 = sx0 + 1;
                int rs = 0, gs = 0, bs = 0, cnt = 0;
                for (int yy = sy0; yy < sy1 && yy < fh; yy++) {
                    const uint32_t *srow = front + (uint32_t)yy * (uint32_t)fp;
                    for (int xx = sx0; xx < sx1 && xx < fw; xx++) {
                        uint32_t px = srow[xx];
                        rs += (px >> 16) & 0xFF; gs += (px >> 8) & 0xFF; bs += px & 0xFF; cnt++;
                    }
                }
                dst[y * tw + x] = cnt ? RGB(rs / cnt, gs / cnt, bs / cnt) : RGB(24, 28, 38);
            }
        }
        mc_slot[mc_n] = id;
        mc_n++;
    }
}

static void mc_open_now(void)
{
    int fw, fh, fp; (void)fw; (void)fh; (void)fp;
    mc_capture();
    mc_open = 1; mc_t0 = now_ms();
    sw_open = 0; ql_open = 0; sp_open = 0; lp_open = 0;
    apple_open = 0; bar_open = -1;
    dirty = 1;
}

static void draw_mission_control(void)
{
    if (!mc_open) return;
    int W = gfx_width(), H = gfx_height();
    gfx_reset_clip();
    if (bg_blur) gfx_blit(bg_blur, W);
    else gfx_fill(0, 0, W, H, RGB(10, 14, 22));
    gfx_blend(0, 0, W, H, RGB(6, 9, 16), 120);

    int cols = mc_n > 1 ? 2 : 1;
    int rows = (mc_n + cols - 1) / cols;
    if (rows < 1) rows = 1;
    int gap = 26, margin_x = 70, margin_top = 78, margin_bot = 64;
    int cw = (W - margin_x * 2 - gap * (cols - 1)) / cols;
    int ch = (H - margin_top - margin_bot - gap * (rows - 1)) / rows;
    int mx = mouse_x(), my = mouse_y();

    for (int i = 0; i < mc_n; i++) {
        int r = i / cols, c = i % cols;
        int x = margin_x + c * (cw + gap);
        int y = margin_top + r * (ch + gap);
        int id = mc_slot[i];
        int hov = in_rect(mx, my, x, y, cw, ch);
        gfx_frost_live(x, y, cw, ch, 14, 18, RGB(244, 248, 255), 168);
        gfx_border_aa(x, y, cw, ch, 14, RGB(255, 255, 255), hov ? 210 : 96);

        int pad = 12, cap_h = ch - 52;
        int tw = mc_tw[i], th = mc_th[i];
        int dw = cw - pad * 2, dh = cap_h - pad;
        int fit_w = dw, fit_h = (int)((long)dw * th / tw);
        if (fit_h > dh) { fit_h = dh; fit_w = (int)((long)dh * tw / th); }
        int ix = x + pad + (dw - fit_w) / 2;
        int iy = y + pad + (dh - fit_h) / 2;
        gfx_blit_scaled(mc_thumb[i], tw, th, ix, iy, fit_w, fit_h);
        gfx_border_aa(ix - 1, iy - 1, fit_w + 2, fit_h + 2, 4, RGB(10, 14, 22), 120);

        int ly = y + ch - 38;
        icon_draw(wins[id].app->icon, x + 14, ly, 22);
        gfx_text_clipped(x + 42, ly + 6, cw - 56, wins[id].app->title, RGB(246, 250, 255), 1);
    }

    if (!mc_n) {
        gfx_text_large((W - gfx_text_width("调度中心", 2)) / 2, H / 2 - 30,
                       "调度中心", RGB(236, 244, 255));
        gfx_text((W - gfx_text_width("没有打开的窗口", 1)) / 2, H / 2 + 34,
                 "没有打开的窗口", RGB(170, 186, 206), 1);
    }
    gfx_text(margin_x, H - 34, "调度中心", RGB(232, 240, 252), 1);
    gfx_text(W - margin_x - gfx_text_width("F3 / Esc 关闭", 1), H - 34,
             "F3 / Esc 关闭", RGB(150, 168, 190), 1);
}

static void mc_click(int mx, int my)
{
    int W = gfx_width(), H = gfx_height();
    int cols = mc_n > 1 ? 2 : 1;
    int rows = (mc_n + cols - 1) / cols;
    if (rows < 1) rows = 1;
    int gap = 26, margin_x = 70, margin_top = 78, margin_bot = 64;
    int cw = (W - margin_x * 2 - gap * (cols - 1)) / cols;
    int ch = (H - margin_top - margin_bot - gap * (rows - 1)) / rows;
    for (int i = 0; i < mc_n; i++) {
        int r = i / cols, c = i % cols;
        int x = margin_x + c * (cw + gap);
        int y = margin_top + r * (ch + gap);
        if (in_rect(mx, my, x, y, cw, ch)) {
            mc_open = 0;
            bring_front(mc_slot[i]);
            notify_focus(mc_slot[i]);
            dirty = 1;
            return;
        }
    }
    mc_open = 0;
    dirty = 1;
}

/* ---- Cmd+Tab switcher ---------------------------------------------------- */
static int sw_count(int *ids)
{
    int n = 0;
    for (int i = 0; i < win_n; i++) if (wins[i].running) ids[n++] = i;
    return n;
}

static void sw_step(int back)
{
    int ids[APP_MAX];
    int n = sw_count(ids);
    if (!n) { sw_open = 0; return; }
    if (!sw_open) {
        sw_open = 1; sw_t0 = now_ms();
        int f = focused_window();
        sw_sel = 0;
        for (int i = 0; i < n; i++) if (ids[i] == f) sw_sel = i;
        sw_sel = back ? (sw_sel + n - 1) % n : (sw_sel + 1) % n;
        return;
    }
    sw_sel = back ? (sw_sel + n - 1) % n : (sw_sel + 1) % n;
}

static void sw_commit(void)
{
    int ids[APP_MAX];
    int n = sw_count(ids);
    sw_open = 0;
    if (n && sw_sel < n) {
        bring_front(ids[sw_sel]);
        notify_focus(ids[sw_sel]);
    }
    dirty = 1;
}

static void draw_app_switcher(void)
{
    if (!sw_open) return;
    int ids[APP_MAX];
    int n = sw_count(ids);
    if (!n) { sw_open = 0; return; }
    if (sw_sel >= n) sw_sel = n - 1;
    int W = gfx_width(), H = gfx_height();
    int cell = 82, pad = 20;
    int pw = n * cell + pad * 2, ph = 118;
    int x = (W - pw) / 2, y = H / 2 - 40 - ph / 2;
    gfx_reset_clip();
    gfx_frost_live(x, y, pw, ph, 20, 26, RGB(30, 36, 50), 205);
    gfx_border_aa(x, y, pw, ph, 20, RGB(255, 255, 255), 84);
    for (int i = 0; i < n; i++) {
        int cx = x + pad + i * cell + cell / 2;
        if (i == sw_sel) gfx_rrect_aa(cx - 34, y + 10, 68, 68, 14, RGB(255, 255, 255), 52);
        icon_draw(wins[ids[i]].app->icon, cx - 26, y + 16, 52);
    }
    const char *name = wins[ids[sw_sel]].app->title;
    int tw = gfx_text_width(name, 1);
    gfx_text((W - tw) / 2, y + ph - 30, name, RGB(236, 244, 255), 1);
}

/* ---- Quick Look ---------------------------------------------------------- */
static uint8_t ql_buf[3072];

static int ql_is_bmp(void)
{
    int n = (int)strlen(ql_path);
    return n > 4 && !strcmp(ql_path + n - 4, ".bmp");
}

static int ql_is_image(void)
{
    int n = (int)strlen(ql_path);
    if (n < 4) return 0;
    const char *e = ql_path + n - 4;
    return !strcmp(e, ".bmp") || !strcmp(e, ".raw") || !strcmp(e, ".png");
}

static const char *ql_name(void)
{
    int n = (int)strlen(ql_path);
    while (n > 0 && ql_path[n - 1] != '/' && ql_path[n - 1] != '\\') n--;
    return ql_path + n;
}

/* 24-bit uncompressed BMP, which is what our own screenshot writer emits */
static int draw_bmp_preview(int x, int y, int w, int h, const char *path)
{
    static uint8_t *raw;
    uint32_t sz = 0;
    if (!raw) { raw = (uint8_t *)kmalloc(3u * 1024u * 1024u); if (!raw) return 0; }
    if (fs_readfile(path, raw, 3u * 1024u * 1024u, &sz) != 0 || sz < 54) {
        return 0;
    }
    uint32_t off = *(uint32_t *)(raw + 10);
    int32_t bw = *(int32_t *)(raw + 18), bh = *(int32_t *)(raw + 22);
    uint16_t bpp = *(uint16_t *)(raw + 28);
    if (bpp != 24 || bw <= 0 || bh == 0) { return 0; }
    int abs_h = bh < 0 ? -bh : bh;
    uint32_t row = (uint32_t)((bw * 3 + 3) & ~3);
    if (off + row * (uint32_t)abs_h > sz) { return 0; }
    int dw = w, dh = (int)((long)w * abs_h / bw);
    if (dh > h) { dh = h; dw = (int)((long)h * bw / abs_h); }
    int ox = x + (w - dw) / 2, oy = y + (h - dh) / 2;
    for (int py = 0; py < dh; py++) {
        int sy = (int)((long)py * abs_h / dh);
        if (bh > 0) sy = abs_h - 1 - sy;         /* bottom-up unless negative */
        const uint8_t *srow = raw + off + (size_t)sy * row;
        for (int px = 0; px < dw; px++) {
            int sx = (int)((long)px * bw / dw);
            const uint8_t *p = srow + (size_t)sx * 3;
            gfx_pixel(ox + px, oy + py, RGB(p[2], p[1], p[0]));
        }
    }
    return 1;
}

static void draw_quicklook(void)
{
    if (!ql_open) return;
    int W = gfx_width(), H = gfx_height();
    int pw = 620, ph = 460;
    if (pw > W - 60) pw = W - 60;
    if (ph > H - 60) ph = H - 60;
    int x = (W - pw) / 2, y = (H - ph) / 2 - 20;
    gfx_reset_clip();
    gfx_frost_live(x, y, pw, ph, 18, 26, RGB(250, 252, 255), 208);
    gfx_border_aa(x, y, pw, ph, 18, RGB(255, 255, 255), 130);

    /* title bar */
    gfx_text_clipped(x + 22, y + 16, pw - 160, ql_name(), RGB(20, 28, 42), 1);
    gfx_text(x + pw - 140, y + 16, "空格 / Esc", RGB(120, 132, 150), 1);
    gfx_hline(x + 1, y + 40, pw - 2, RGB(206, 214, 228));

    int bx = x + 18, by = y + 52, bw = pw - 36, bh = ph - 70;

    if (ql_is_image() && ql_is_bmp()) {
        gfx_set_clip(bx, by, bw, bh);
        int drew = draw_bmp_preview(bx, by, bw, bh, ql_path);
        gfx_reset_clip();
        if (drew) return;
    }

    uint32_t sz = 0;
    if (fs_readfile(ql_path, ql_buf, sizeof(ql_buf), &sz) != 0) sz = 0;
    int texty = 1;
    for (uint32_t i = 0; i < sz; i++) {
        uint8_t c = ql_buf[i];
        if (c == 0 || (c < 0x09 && c != '\n' && c != '\r' && c != '\t')) { texty = 0; break; }
    }
    if (texty && sz) {
        gfx_set_clip(bx, by, bw, bh);
        int line = 0, ix = 0;
        char lb[80];
        int skip = ql_scroll;
        for (uint32_t i = 0; i <= sz; i++) {
            uint8_t c = (i < sz) ? ql_buf[i] : '\n';
            if (c == '\n' || ix >= 78) {
                lb[ix] = 0;
                if (line >= skip && line - skip < bh / 14 + 1)
                    gfx_text(bx + 4, by + 2 + (line - skip) * 14, lb, RGB(28, 36, 50), 1);
                line++; ix = 0;
                if (by + 2 + (line - skip) * 14 > by + bh) break;
                continue;
            }
            if (c == '\t') c = ' ';
            if (c != '\r') lb[ix++] = (char)c;
        }
        gfx_reset_clip();
        if (sz >= sizeof(ql_buf))
            gfx_text(bx + 4, by + bh - 14, "(预览为文件开头部分)", RGB(140, 150, 166), 1);
        return;
    }

    /* binary: big icon plus what we know */
    int cy = by + bh / 2 - 40;
    icon_draw(ICON_FILE, W / 2 - 26, cy, 52);
    char meta[64];
    ksnprintf(meta, sizeof(meta), "%u bytes · binary", (unsigned)sz);
    gfx_text((W - gfx_text_width(meta, 1)) / 2, cy + 66, meta, RGB(60, 72, 90), 1);
    gfx_text((W - gfx_text_width("无内置预览", 1)) / 2, cy + 88, "无内置预览", RGB(140, 150, 166), 1);
}

/* ---- screenshot: 24-bit BMP of the frame that is on screen ---------------- */
static void shot_save(void)
{
    int w, h, p;
    const uint32_t *front = gfx_front(&w, &h, &p);
    if (!front || w <= 0 || h <= 0) return;
    uint32_t row = (uint32_t)((w * 3 + 3) & ~3);
    uint32_t need = 54 + row * (uint32_t)h;
    uint8_t *bmp = (uint8_t *)kmalloc(need);
    if (!bmp) return;
    memset(bmp, 0, 54);
    *(uint16_t *)(bmp + 0) = 0x4D42;
    *(uint32_t *)(bmp + 2) = need;
    *(uint32_t *)(bmp + 10) = 54;
    *(uint32_t *)(bmp + 14) = 40;
    *(int32_t *)(bmp + 18) = w;
    *(int32_t *)(bmp + 22) = h;
    *(uint16_t *)(bmp + 26) = 1;
    *(uint16_t *)(bmp + 28) = 24;
    *(uint32_t *)(bmp + 34) = row * (uint32_t)h;
    for (int y = 0; y < h; y++) {
        uint8_t *d = bmp + 54 + (size_t)(h - 1 - y) * row;
        const uint32_t *srow = front + (uint32_t)y * (uint32_t)p;
        for (int x = 0; x < w; x++) {
            uint32_t c = srow[x];
            d[x * 3 + 0] = (uint8_t)(c & 0xFF);
            d[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
            d[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFF);
        }
    }
    char path[64];
    for (int n = shot_n; n < shot_n + 60; n++) {
        ksnprintf(path, sizeof(path), "/home/user/Screenshot-%d.bmp", n);
        if (fs_writefile(path, bmp, need) == 0) {
            shot_n = n + 1;
            klog("shot: saved %s", path);   /* permanent: helps when a ticket says "no file" */
            mc_toast_shot(path);
            break;
        }
    }
}

/* ---- one place for every desktop shortcut -------------------------------- */
static int overlay_key(uint16_t ev)
{
    uint16_t code = ev & K_CODE;
    uint16_t mod = ev & K_MODS;
    int cmd = (mod & (K_GUI | K_ALT)) != 0;
    int shift = (mod & K_SHIFT) != 0;

    /* letting go of Cmd commits the switcher */
    if (code == K_RELEASE) {
        if ((mod & (K_GUI | K_ALT)) && sw_open) { sw_commit(); return 1; }
        return 0;
    }

    if (pb_open) {
        if (code == K_ESC) { pb_open = 0; dirty = 1; return 1; }
        if (code == K_UP) { if (pb_sel > 0) pb_sel--; dirty = 1; return 1; }
        if (code == K_DOWN) { if (pb_sel + 1 < clip_count()) pb_sel++; dirty = 1; return 1; }
        if (code == K_ENTER) {
            pb_open = 0; dirty = 1;
            clip_copy(pb_sel);
            int f = focused_window();
            if (f >= 0 && wins[f].app->key) wins[f].app->key(0x16);   /* paste */
            return 1;
        }
        return 1;
    }

    if (!cmd) {
        if (code == K_F(3) || code == K_F(4)) {
            if (mc_open) { mc_open = 0; dirty = 1; }
            else { mc_open_now(); }
            return 1;
        }
        if (code == K_F(6)) { gui_stage_manager(!gui_stage_state()); return 1; }
        if (code == K_ESC) {
            if (mc_open) { mc_open = 0; dirty = 1; return 1; }
            if (ql_open) { ql_open = 0; dirty = 1; return 1; }
            if (sw_open) { sw_open = 0; dirty = 1; return 1; }
            return 0;
        }
        if (ql_open) {
            if (code == K_SPACE || code == K_ENTER) { ql_open = 0; dirty = 1; return 1; }
            if (code == K_UP)   { if (ql_scroll > 0) ql_scroll -= 2; dirty = 1; return 1; }
            if (code == K_DOWN) { ql_scroll += 2; dirty = 1; return 1; }
            return 1;   /* swallow the rest while previewing */
        }
        if (code == K_SPACE) {
            if (sel_path[0] && !sel_is_dir && focused_window() >= 0 &&
                !strcmp(wins[focused_window()].app->id, "files")) {
                gui_quicklook(sel_path);
                return 1;
            }
            return 0;
        }
        return 0;
    }

    /* ---- Cmd chords ---- */
    if (code == K_TAB) { sw_step(shift); dirty = 1; return 1; }

    if ((code == KEV_CHAR('v') || code == KEV_CHAR('V')) && shift) {
        pb_open = 1; pb_sel = 0; dirty = 1;
        return 1;
    }

    /* Cmd chords that belong to the focused app: clipboard, save, trash.
       They travel as control bytes so app_t keeps its single-char key. */
    if (!(sp_open || ql_open || mc_open || sw_open || cc_open || bar_open >= 0 ||
          lp_open || apple_open)) {
        int f = focused_window();
        char kc = 0;
        if (code == KEV_CHAR('c')) kc = 0x03;            /* Cmd+C copy   */
        else if (code == KEV_CHAR('v')) kc = 0x16;       /* Cmd+V paste  */
        else if (code == KEV_CHAR('s')) kc = 0x13;       /* Cmd+S save   */
        else if (code == KEV_CHAR('f')) kc = 0x06;       /* Cmd+F find   */
        else if (code == K_DEL) kc = 0x7f;               /* Cmd+Del trash*/
        if (kc && f >= 0 && wins[f].app->key) {
            wins[f].app->key(kc);
            dirty = 1;
            return 1;
        }
    }
    if (code == KEV_CHAR('w')) {
        int f = focused_window();
        if (f >= 0) app_close(f);
        return 1;
    }
    if (code == KEV_CHAR('m')) {
        int f = focused_window();
        if (f >= 0) app_minimize(f);
        return 1;
    }
    if (code == KEV_CHAR('q')) {
        int f = focused_window();
        if (f >= 0) {
            const char *id = wins[f].app->id;
            for (int i = 0; i < win_n; i++)
                if (wins[i].running && !strcmp(wins[i].app->id, id)) app_close(i);
        }
        return 1;
    }
    /* Shift+3 arrives as '#' on a US layout; accept both spellings */
    if ((code == KEV_CHAR('3') || code == KEV_CHAR('#')) && shift) {
        shot_pending = 1; dirty = 1; return 1;
    }
    if (code == K_F(3)) { if (mc_open) { mc_open = 0; dirty = 1; } else mc_open_now(); return 1; }
    return 0;
}

static void paint(void)
{
    int gpu = vgpu_active();
    static uint32_t *bb; static int bbw, bbh;
    int use_bb = 0;
    if (gpu) {
        gfx_target_begin(vgpu_framebuffer(), vgpu_width(), vgpu_height());
    } else {
        int ww = gfx_width(), hh = gfx_height();
        if (!bb || bbw != ww || bbh != hh) { bb = gfx_back_alloc(ww, hh); bbw = ww; bbh = hh; }
        if (bb) { gfx_target_begin(bb, ww, hh); use_bb = 1; }
    }
    cursor_forget();
    gfx_reset_clip();
    if (bg) gfx_blit(bg, gfx_width());
    gfx_reset_clip();
    if (!stage_visible()) draw_desk_icons();

    int mx = mouse_x(), my = mouse_y();
    int stage = stage_visible();
    int sfocus = focused_window();
    for (int i = 0; i < win_n; i++) {
        if (stage && zorder[i] != sfocus) continue;
        draw_window(zorder[i], mx, my);
    }

    gfx_reset_clip();
    draw_topbar();
    draw_stage_rail();
    if (sp_open) draw_spotlight();
    if (pb_open) draw_pasteboard();
    if (cc_open) draw_control_center();
    gfx_reset_clip();
    draw_dock();
    gfx_reset_clip();
    draw_apple_menu();
    draw_bar_menu();
    draw_launchpad();
    notify_draw(gfx_width(), gfx_height());
    draw_dock_menu();
    draw_ctx_menu();
    if (dock_drag_app >= 0 && dock_drag_moved) {
        int gx = mx + 12, gy = my - 28;
        if (gx + 52 > gfx_width()) gx = gfx_width() - 56;
        if (gy < 34) gy = 34;
        gfx_frost_live(gx, gy, 54, 54, 12, 16, RGB(246, 249, 255), 210);
        gfx_border_aa(gx, gy, 54, 54, 12, RGB(255, 255, 255), 120);
        icon_draw(wins[dock_drag_app].app->icon, gx + 9, gy + 9, 36);
    }

    if (gset.brightness < 100) {
        int a = (100 - gset.brightness) * 150 / 70;
        if (a > 160) a = 160;
        gfx_blend(0, 0, gfx_width(), gfx_height(), 0x000000, (uint8_t)a);
    }
    if (screen_off)
        gfx_blend(0, 0, gfx_width(), gfx_height(), 0x000000, 240);
    if (drag_file_buf[0]) {
        const char *nm = drag_file_buf; int n = (int)strlen(nm);
        while (n > 0 && nm[n-1] != '/') n--;
        if (n) nm += n;
        int tw = 8 * (int)strlen(nm) + 34;
        int dx = mouse_x() + 14, dy = mouse_y() + 10;
        if (dx + tw > gfx_width()) dx = gfx_width() - tw - 4;
        gfx_frost_live(dx, dy, tw, 30, 9, 14, RGB(250,252,255), 215);
        gfx_border_aa(dx, dy, tw, 30, 9, RGB(255,255,255), 120);
        icon_draw(ICON_FILE, dx + 8, dy + 6, 18);
        gfx_text_clipped(dx + 30, dy + 8, tw - 36, nm, C_TEXT, 1);
    }
    gfx_reset_clip();
    draw_mission_control();
    draw_quicklook();
    draw_app_switcher();
    lock_draw(gfx_width(), gfx_height());

    cursor_place(mx, my);
    if (gpu) { gfx_target_end(); vgpu_present(); }
    else if (use_bb) { gfx_target_end(); gfx_present(bb); }
    dirty = dirty_after_paint;
    dirty_after_paint = 0;
    if (shot_pending) { shot_pending = 0; shot_save(); dirty = 1; }
}

/* ------------------------------------------------------------------ anim */
static int animating(void)
{
    if (notify_animating()) return 1;
    if (launch_pending >= 0) return 1;
    if (apple_open && anim_p(menu_t0, 130) < 1.0f) return 1;
    if (bar_open >= 0 && anim_p(bar_t0, 130) < 1.0f) return 1;
    if (lp_open && anim_p(lp_t0, 260) < 1.0f) return 1;
    for (int i = 0; i < win_n; i++)
        if (wins[i].anim && anim_p(wins[i].t0, wins[i].anim == 1 ? 320 : 260) < 1.0f) return 1;
    for (int i = 0; i < dock_items(); i++) {
        /* compare against the target, not zero: a dock icon resting under the
           pointer sits at 1.0, and the old absolute test kept the compositor
           repainting the whole screen at tick rate for as long as it was hovered */
        float d = dock_mag[i] - dock_tgt[i];
        if (d > 0.02f || d < -0.02f) return 1;
    }
    return 0;
}

static void anim_step(void)
{
    if (launch_pending >= 0 && anim_p((float)launch_t0, LAUNCH_MS) >= 1.0f) {
        int i = launch_pending;
        win_t *w = &wins[i];
        w->visible = 1; w->running = 1;
        w->t0 = now_ms(); if (!w->t0) w->t0 = 1;
        w->anim = 1;
        if (w->app && w->app->init && !win_inited[i]) { win_inited[i] = 1; w->app->init(); }
        bring_front(i);
        notify_focus(i);
        klog("gui: launch %s: window opens", w->app ? w->app->id : "external");
        launch_pending = -1;
        dirty = 1;
    }
    for (int i = 0; i < win_n; i++) {
        win_t *w = &wins[i];
        if (!w->anim) continue;
        int dur = w->anim == 1 ? 320 : (w->anim == 2 ? 230 : (w->anim == 3 ? 240 : 260));
        if (anim_p(w->t0, dur) < 1.0f) continue;
        if (w->anim == 2 || w->anim == 3) { w->visible = 0; w->running = 1; }
        if (w->anim == 4) { w->zoomed = !w->zoomed; }
        w->anim = 0;
        w->t0 = 0;
        notify_focus(focused_window());
    }
}

/* ------------------------------------------------------------------ input */
static void app_close(int id)
{
    win_t *w = &wins[id];
    w->anim = 2;
    w->t0 = now_ms();
    dirty = 1;
}

static void app_minimize(int id)
{
    win_t *w = &wins[id];
    w->anim = 3;
    w->t0 = now_ms();
    notify_focus(-1);
    dirty = 1;
}

static void app_zoom(int id)
{
    win_t *w = &wins[id];
    w->ax = w->x; w->ay = w->y; w->aw = w->w; w->ah = w->h;
    if (!w->zoomed) {
        w->x = 8;
        w->y = 38;
        w->w = gfx_width() - 16;
        w->h = gui_screen_h() - 46;
    } else {
        w->x = w->zx; w->y = w->zy; w->w = w->zw; w->h = w->zh;
    }
    w->anim = 4;
    w->t0 = now_ms();
    dirty = 1;
}

static int desk_on;
static int desk_saved[APP_MAX];
static int stage_on;

int gui_win_minimize(const char *id)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].visible) return -1;
    app_minimize(i);
    return 0;
}

int gui_win_close(const char *id)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].visible) return -1;
    app_close(i);
    return 0;
}

int gui_win_zoom(const char *id)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].visible) return -1;
    app_zoom(i);
    return 0;
}

int gui_win_state(const char *id)
{
    int i = app_index(id);
    if (i < 0) return -1;
    return wins[i].visible ? 1 : 0;
}

int gui_show_desktop(int on)
{
    on = on ? 1 : 0;
    if (on == desk_on) return desk_on;
    if (on) {
        for (int i = 0; i < win_n; i++) {
            desk_saved[i] = wins[i].visible ? 1 : 0;
            if (wins[i].visible) {
                wins[i].visible = 0;
                wins[i].running = 1;
                wins[i].anim = 0;
            }
        }
        desk_on = 1;
        notify_focus(-1);
    } else {
        int top = -1;
        for (int i = 0; i < win_n; i++) {
            if (desk_saved[i]) {
                wins[i].visible = 1;
                wins[i].running = 1;
                top = i;
            }
            desk_saved[i] = 0;
        }
        if (top >= 0) { bring_front(top); notify_focus(top); }
        desk_on = 0;
    }
    dirty = 1;
    return desk_on;
}

int gui_mission_control(void)
{
    if (!mc_open) mc_open_now();
    return 0;
}

int gui_win_activate(const char *id)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].running) return -1;
    wins[i].visible = 1;
    wins[i].anim = 0;
    bring_front(i);
    notify_focus(i);
    dirty = 1;
    return 0;
}

int gui_win_move(const char *id, int x, int y)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].running) return -1;
    int W = gfx_width(), H = gui_screen_h();
    if (x < 8) x = 8;
    if (y < 38) y = 38;
    if (x > W - 120) x = W - 120;
    if (y > H - 80) y = H - 80;
    wins[i].ax = wins[i].x; wins[i].ay = wins[i].y;
    wins[i].aw = wins[i].w; wins[i].ah = wins[i].h;
    wins[i].anim = 0;
    if (wins[i].zoomed) { wins[i].zx = x; wins[i].zy = y; }
    else { wins[i].x = x; wins[i].y = y; }
    dirty = 1;
    return 0;
}

int gui_win_resize(const char *id, int w, int h)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].running) return -1;
    int W = gfx_width(), H = gui_screen_h();
    if (w < 180) w = 180;
    if (h < 120) h = 120;
    if (w > W - 16) w = W - 16;
    if (h > H - 46) h = H - 46;
    wins[i].ax = wins[i].x; wins[i].ay = wins[i].y;
    wins[i].aw = wins[i].w; wins[i].ah = wins[i].h;
    wins[i].anim = 0;
    if (wins[i].zoomed) { wins[i].zw = w; wins[i].zh = h; }
    else { wins[i].w = w; wins[i].h = h; }
    if (wins[i].x + wins[i].w > W - 8) wins[i].x = W - 8 - wins[i].w;
    if (wins[i].y + wins[i].h > H - 8) wins[i].y = H - 8 - wins[i].h;
    dirty = 1;
    return 0;
}

int gui_win_center(const char *id)
{
    int i = app_index(id);
    if (i < 0 || !wins[i].running) return -1;
    int W = gfx_width(), H = gui_screen_h();
    int x = (W - wins[i].w) / 2, y = (H - wins[i].h) / 2;
    if (y < 38) y = 38;
    return gui_win_move(id, x, y);
}

int gui_stage_manager(int on)
{
    on = on ? 1 : 0;
    if (on && desk_on) gui_show_desktop(0);
    stage_on = on;
    dirty = 1;
    return stage_on;
}

int gui_stage_state(void) { return stage_on; }

static int stage_visible(void)
{
    return stage_on && !desk_on && !mc_open && !sw_open && !lp_open &&
           !apple_open && bar_open < 0 && !lock_is_locked() && !screen_off;
}

static int stage_apps(int *ids, int max)
{
    int n = 0, f = focused_window();
    for (int i = win_n - 1; i >= 0 && n < max; i--) {
        int id = zorder[i];
        if (id == f || !wins[id].running) continue;
        ids[n++] = id;
    }
    return n;
}

static int stage_rail_top(void) { return 62; }
static int stage_rail_bottom(void)
{
    int b = gui_screen_h() - 12;
    if (b > gfx_height() - 12) b = gfx_height() - 12;
    return b;
}

static void draw_stage_rail(void)
{
    if (!stage_visible()) return;
    int top = 42, bot = stage_rail_bottom();
    if (bot - top < 80) return;
    gfx_rrect_aa(6, top, 56, bot - top, 14, RGB(244, 248, 255), 205);
    gfx_border_aa(6, top, 56, bot - top, 14, RGB(255, 255, 255), 150);
    gfx_text(12, top + 8, "舞台", C_TEXT_DIM, 1);

    int ids[APP_MAX];
    int n = stage_apps(ids, APP_MAX);
    int y = stage_rail_top(), sz = 40;
    for (int i = 0; i < n; i++) {
        if (y + sz > bot - 8) break;
        if (in_rect(mouse_x(), mouse_y(), 12, y, sz, sz))
            gfx_rrect_aa(10, y - 2, 44, 44, 8, RGB(47, 107, 255), 235);
        icon_draw(wins[ids[i]].app->icon, 14, y + 2, sz);
        y += 48;
    }
}

static int stage_click(int mx, int my)
{
    if (!stage_visible()) return 0;
    int top = 42, bot = stage_rail_bottom();
    if (!in_rect(mx, my, 4, top, 60, bot - top)) return 0;
    int ids[APP_MAX];
    int n = stage_apps(ids, APP_MAX);
    int y = stage_rail_top(), sz = 40;
    for (int i = 0; i < n; i++) {
        if (y + sz > bot - 8) break;
        if (in_rect(mx, my, 12, y, sz, sz)) {
            int id = ids[i];
            wins[id].visible = 1;
            wins[id].anim = 0;
            bring_front(id);
            notify_focus(id);
            dirty = 1;
            return 1;
        }
        y += 48;
    }
    return 1;
}

/* macOS-style hot corners: top-left opens Mission Control, bottom-right
   shows the desktop.  A short dwell prevents accidental activation while
   sweeping across the menu bar or Dock. */
static void hot_corners_poll(int mx, int my, int left)
{
    static int corner = -1, armed = 1;
    static uint32_t t0;
    if (left || mc_open || lp_open || ql_open || sw_open || sp_open ||
        cc_open || apple_open || bar_open >= 0) { corner = -1; armed = 1; return; }
    int W = gfx_width(), H = gfx_height();
    int c = -1;
    if (mx < 4 && my < 4) c = 0;
    else if (mx >= W - 4 && my >= H - 4) c = 1;
    if (c < 0) { corner = -1; armed = 1; return; }
    uint32_t now = timer_uptime_ms();
    if (c != corner) { corner = c; t0 = now; return; }
    if (!armed || now - t0 < 280) return;
    armed = 0;
    if (c == 0) { if (!mc_open) mc_open_now(); }
    else gui_show_desktop(!desk_on);
    dirty = 1;
}

static void bar_action(int m, int i)
{
    int f = focused_window();
    if (m == 0) {
        if (i == 0) app_launch("terminal");
        else if (i == 1) app_launch("notes");
        else if (i == 2 && f >= 0) app_close(f);
    } else if (m == 1) {
        if (i == 0 && f >= 0) app_zoom(f);
        else if (i == 1) { dock_hidden = !dock_hidden; dock_y = gfx_height(); }
        else if (i == 2) { lp_open = 1; lp_t0 = now_ms(); }
    } else if (m == 2) {
        if (i == 0 && f >= 0) app_minimize(f);
        else if (i == 1 && f >= 0) app_zoom(f);
        else if (i == 2) for (int k = 0; k < win_n; k++) if (wins[k].visible) bring_front(k);
    } else {
        if (i == 0) app_launch("settings");
        else if (i == 1) app_launch("system");
    }
    bar_open = -1;
    dirty = 1;
}

static void apple_action(int row)
{
    apple_open = 0;
    dirty = 1;
    if (row < win_n) {
        app_launch(wins[row].app->id);
        return;
    }
    row -= win_n;
    if (row == 0) app_launch("settings");
    else if (row == 1) { screen_off = 1; }
    else if (row == 2) { power_reboot(); }
    else { power_off(); }
}

static void mouse_down(int mx, int my)
{
    if (lock_is_locked()) { lock_click(mx, my); return; }
    if (ctx_open) {
        int x = ctx_x, y = ctx_y;
        int hit = -1;
        for (int i = 0; i < 4; i++)
            if (in_rect(mx, my, x + 6, y + 34 + i * CTX_ITEM_H, CTX_W - 12, CTX_ITEM_H - 2)) hit = i;
        ctx_open = 0;
        if (hit >= 0) ctx_action(hit);
        dirty = 1;
        return;
    }
    if (mc_open) { mc_click(mx, my); return; }
    if (sw_open) { sw_commit(); return; }
    if (ql_open) {
        int W = gfx_width(), H = gfx_height();
        int pw = 620, ph = 460;
        if (pw > W - 60) pw = W - 60;
        if (ph > H - 60) ph = H - 60;
        int x = (W - pw) / 2, y = (H - ph) / 2 - 20;
        if (!in_rect(mx, my, x, y, pw, ph)) { ql_open = 0; dirty = 1; }
        return;
    }
    if (dock_menu_app >= 0) {
        int x = dock_menu_x, y = dock_menu_y, w = 210;
        if (in_rect(mx, my, x, y + 32, w, 24)) {
            int a = dock_menu_app; dock_menu_app = -1;
            app_launch(wins[a].app->id);
            dirty = 1; return;
        }
        if (in_rect(mx, my, x, y + 54, w, 26)) {
            int a = dock_menu_app; dock_menu_app = -1;
            gset.dock_hide ^= (1u << a);
            settings_save();
            dock_sync();
            dirty = 1; return;
        }
        dock_menu_app = -1;
        dirty = 1;
        if (my < dock_y) return;
    }
    if (screen_off) { screen_off = 0; dirty = 1; return; }
    if (stage_click(mx, my)) { dirty = 1; return; }
    if (in_rect(mx, my, gfx_width() - 150, 2, 60, 26)) {
        cc_open = !cc_open; dirty = 1; return;
    }
    if (cc_open) {
        int W = gfx_width(), x = W - 312, y = 34;
        for (int i = 0; i < 4; i++) {
            int bx = x + 14 + (i % 2) * 146, by = y + 38 + (i / 2) * 62;
            if (in_rect(mx, my, bx, by, 138, 54)) {
                if (i == 0) cc_wifi = !cc_wifi;
                else if (i == 1) cc_dnd = !cc_dnd;
                else if (i == 2) cc_night = !cc_night;
                else gui_stage_manager(!gui_stage_state());
                dirty = 1; return;
            }
        }
        if (in_rect(mx, my, x + 120, y + 212, W - 140, 14)) {
            cc_level = (mx - (x + 120)) * 100 / 160;
            if (cc_level < 5) cc_level = 5;
            if (cc_level > 100) cc_level = 100;
            dirty = 1; return;
        }
        cc_open = 0; dirty = 1; return;
    }
    if (in_rect(mx, my, gfx_width() - 236, 2, 26, 26)) {
        sp_open = !sp_open; sp_len = 0; sp_q[0] = 0;
        if (sp_open) { sp_build(); sp_filter(); }
        dirty = 1; return;
    }
    if (sp_open) {
        int W = gfx_width(), w = 600;
        if (w > W - 60) w = W - 60;
        int x = (W - w) / 2, y = 92;
        for (int i = 0; i < sp_res_n && i < SP_MAXR; i++) {
            if (in_rect(mx, my, x + 8, y + 58 + i * 34, w - 16, 30)) {
                sp_run(i);
                return;
            }
        }
        sp_open = 0; dirty = 1; return;
    }

    if (lp_open) {
        int cols, cell_w, cell_h, ox, oy;
        launchpad_layout(&cols, &cell_w, &cell_h, &ox, &oy);
        for (int i = 0; i < win_n; i++) {
            int r = i / cols, c = i % cols;
            if (in_rect(mx, my, ox + c * cell_w, oy + r * cell_h, 72, 78)) {
                lp_open = 0;
                app_launch(wins[i].app->id);
                return;
            }
        }
        lp_open = 0;
        dirty = 1;
        return;
    }

    /* menu bar */
    if (my < 30) {
        topbar_layout();
        if (mx < 30) {
            apple_open = !apple_open;
            menu_t0 = now_ms();
            bar_open = -1;
            dirty = 1;
            return;
        }
        for (int i = 0; i < 4; i++) {
            int w = 8 * (int)strlen(menu_names[i]) + 12;
            if (in_rect(mx, my, menus_x[i] - 6, 3, w, 24)) {
                bar_open = (bar_open == i) ? -1 : i;
                bar_t0 = now_ms();
                apple_open = 0;
                dirty = 1;
                return;
            }
        }
        apple_open = 0;
        bar_open = -1;
        dirty = 1;
        return;
    }

    if (apple_open) {
        int mw = 268, mh = apple_h(), my0 = 30;
        if (in_rect(mx, my, 8, my0, mw, mh)) {
            int y = my0 + 10;
            if (my >= y && my < y + win_n * MENU_ROW) {
                apple_action((my - y) / MENU_ROW);
                return;
            }
            y += win_n * MENU_ROW + 12;
            if (my >= y) {
                int row = (my - y) / MENU_ROW;
                if (row > 3) row = 3;
                apple_action(win_n + row);
            }
            return;
        }
        apple_open = 0;
        dirty = 1;
        return;
    }

    if (bar_open >= 0) {
        int m = bar_open;
        int mx0 = menus_x[m] - 8, mw = 232, my0 = 30;
        int n = bar_item_n(m);
        if (in_rect(mx, my, mx0, my0, mw, 12 + n * MENU_ROW)) {
            int idx = (my - my0 - 7) / MENU_ROW;
            if (idx >= 0 && idx < n) { bar_action(m, idx); return; }
            return;
        }
        bar_open = -1;
        dirty = 1;
        return;
    }

    if (my >= dock_y && !dock_hidden) {
        dock_metrics();
        for (int i = 0; i < dock_items(); i++) {
            if (!in_rect(mx, my, dock_item_x(i), dock_y, dock_item_w(), dock_h())) continue;
            if (i == 0) {
                apple_open = !apple_open;
                menu_t0 = now_ms();
                dirty = 1;
                return;
            }
            if (i == 1) {
                lp_open = !lp_open;
                lp_t0 = now_ms();
                dirty = 1;
                return;
            }
            int a = dock_app_index(i);
            if (a < 0) continue;
            dock_drag_app = a;
            dock_drag_moved = 0;
            dock_drag_sx = mx; dock_drag_sy = my;
            return;
        }
        return;
    }

    for (int i = win_n - 1; i >= 0; i--) {
        int id = zorder[i];
        win_t *w = &wins[id];
        if (!w->visible || w->anim) continue;
        if (!in_rect(mx, my, w->x, w->y, w->w, w->h)) continue;

        bring_front(id);
        notify_focus(id);
        dirty = 1;
        /* bottom-right resize grip, suppressed while zoomed */
        if (!w->zoomed && mx > w->x + w->w - 16 && my > w->y + w->h - 16) {
            resize_win = id; rs_w0 = w->w; rs_h0 = w->h; rs_mx = mx; rs_my = my;
            return;
        }
        if (my < w->y + TITLE_H) {
            if (near_circle(mx, my, light_cx(w, 0), w->y + 17, 10)) { app_close(id); return; }
            if (near_circle(mx, my, light_cx(w, 1), w->y + 17, 10)) { app_minimize(id); return; }
            if (near_circle(mx, my, light_cx(w, 2), w->y + 17, 10)) { app_zoom(id); return; }
            if (dbl_click) { app_zoom(id); return; }
            drag_win = id;
            drag_dx = mx - w->x;
            drag_dy = my - w->y;
        } else if (w->app->drag) {
            app_bind_priv(w->app->priv);
            const char *dp = w->app->drag(mx - (w->x + 14), my - (w->y + TITLE_H + 10));
            app_bind_priv(0);
            if (dp && dp[0]) {
                int n = (int)strlen(dp), j = 0;
                while (dp[j] && j < 127) { drag_file_buf[j] = dp[j]; j++; }
                drag_file_buf[j] = 0;
                if (n > 5 && !strcmp(dp + n - 5, ".copk")) { dirty = 1; return; }
                drag_file_buf[0] = 0;
            }
            if (w->app->click) {
                app_bind_priv(w->app->priv);
                w->app->click(mx - (w->x + 14), my - (w->y + TITLE_H + 10));
                app_bind_priv(0);
            }
        } else if (w->app->click) {
            app_bind_priv(w->app->priv);
            w->app->click(mx - (w->x + 14), my - (w->y + TITLE_H + 10));
            app_bind_priv(0);
        }
        return;
    }

    int sh = desk_hit(mx, my);
    if (sh >= 0) {
        app_launch(wins[desk_icons[sh].app].app->id);
        return;
    }
}

/* --------------------------------------------------------------------- run */
static void fade_in(void)
{
    if (vgpu_active()) return;          /* first GPU frame is already presented */
    static const int steps[6] = { 150, 115, 80, 50, 26, 8 };
    for (int i = 0; i < 6; i++) {
        gfx_blend(0, 0, gfx_width(), gfx_height(), 0x000000, (uint8_t)steps[i]);
        timer_delay_ms(28);
    }
    /* fade_in paints straight to the scanout surface after the first frame.
       The dirty-tile shadow is now stale; make the next paint resend all tiles. */
    gfx_front_dirty();
    dirty = 1;
}

/* ---- external apps: lazy load + autostart ----
   Nothing from /bin is mapped at boot. A slot is mapped the first time the
   dock (or autostart) asks for it, so the first frame never waits on ring3. */
static int ext_loaded[3];
static const char *ext_ids[3]   = { "browser", "scratch", "todos" };
static const char *ext_paths[3] = { "/bin/browser.app", "/bin/notes.app", "/bin/todo.app" };

/* An external app appears in the registry at run time, long after gui_run
   filled wins[] for the built-ins.  Without this the new window entry stays
   zeroed: app == NULL, geometry 0, and the dock-hop completion dereferences
   NULL when it logs the app id -- which froze the desktop on open. */
static void win_attach(int idx)
{
    if (idx < 0 || idx >= APP_MAX) return;
    const app_t *a = app_at(idx);
    if (!a) return;
    win_t *w = &wins[idx];
    memset(w, 0, sizeof(*w));
    w->app = a;
    w->w = a->w; w->h = a->h;
    w->x = a->x; w->y = a->y;
    w->zx = a->x; w->zy = a->y; w->zw = a->w; w->zh = a->h;
    w->ox = a->x + (a->w - 74) / 2;
    w->oy = a->y + (a->h - 56) / 2;
    w->ow = 74; w->oh = 56;
    w->visible = 0; w->running = 0; w->anim = 0;
    w->t0 = now_ms();
    zorder[idx] = idx;
    if (idx + 1 > win_n) win_n = idx + 1;
    if (a->init) a->init();
    win_inited[idx] = 1;
}

static int ext_try_load(const char *id)
{
    for (int i = 0; i < 3; i++) {
        if (strcmp(id, ext_ids[i])) continue;
        if (ext_loaded[i]) return 1;
        if (app_load_external(ext_paths[i]) == 0) {
            ext_loaded[i] = 1;
            win_n = app_count();
    klog("gui: app_count=%d", win_n);
            win_attach(app_index(id));
            klog("gui: lazy-mapped %s", ext_paths[i]);
            return 1;
        }
        klog("gui: %s failed to map", ext_paths[i]);
        return 0;
    }
    /* any other ring3 image installed as /bin/<id>.app can come up the same
       way, so a package or a hand-copied binary needs no table entry */
    char path[48];
    ksnprintf(path, sizeof(path), "/bin/%s.app", id);
    fs_node_t n;
    if (fs_stat(path, &n) != 0 || n.type == FS_TYPE_DIR) return 0;
    if (app_load_external(path) == 0) {
        win_n = app_count();
        win_attach(app_index(id));
        klog("gui: mapped %s on demand", path);
        return 1;
    }
    klog("gui: %s failed to map", path);
    return 0;
}

void autostart_run(void)
{
    char buf[512]; uint32_t sz = 0;
    if (fs_readfile("/home/user/autostart", buf, sizeof(buf) - 1, &sz) <= 0 || !sz) return;
    buf[sz] = 0;
    char *p = buf;
    while (*p) {
        char *e = p;
        while (*e && *e != '\n') e++;
        char line[128]; int n = 0;
        while (p < e && n < 127) line[n++] = *p++;
        line[n] = 0;
        while (p < e) p++;
        if (*p == '\n') p++;
        while (n > 0 && (line[n-1] == '\r' || line[n-1] == ' ')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        /* autostart is a trust boundary too: only hash-manifested /bin images */
        if (strncmp(line, "/bin/", 5) || strlen(line) < 9 ||
            strcmp(line + strlen(line) - 4, ".app") || strstr(line, "..")) {
            klog("autostart: rejected %s (not a /bin manifest image)", line);
            continue;
        }
        if (app_load_external(line) == 0) klog("autostart: mapped %s", line);
    }
}

int autostart_add(const char *path)
{
    char buf[1024]; uint32_t sz = 0;
    if (fs_readfile("/home/user/autostart", buf, 900, &sz) < 0) sz = 0;
    uint32_t len = strlen(path);
    if (sz + len + 2 > sizeof(buf)) return -1;
    memcpy(buf + sz, path, len); sz += len; buf[sz++] = '\n';
    return fs_writefile("/home/user/autostart", buf, sz);
}

void app_launch(const char *id)
{
    if (app_index(id) < 0) { if (!ext_try_load(id)) return; }
    int idx = app_index(id);
    if (idx < 0 || idx >= win_n) return;
    if (!wins[idx].visible) {
        if (launch_pending != idx) {
            dock_metrics();
            int slot = dock_slot(idx);
            int ix = slot >= 0 ? dock_item_x(slot) : (gfx_width() - dock_item_w()) / 2;
            wins[idx].ox = ix + (dock_item_w() - 74) / 2;
            wins[idx].oy = dock_y - 10;
            if (dock_hidden || slot < 0) wins[idx].oy = gfx_height() - 90;
            wins[idx].ow = 74;
            wins[idx].oh = 56;
            launch_pending = idx;
            launch_t0 = now_ms(); if (!launch_t0) launch_t0 = 1;
            klog("gui: launch %s: two dock hops", id);
            dirty = 1;
            return;                  /* two dock hops first */
        }
        return;
    }
    wins[idx].visible = 1;
    wins[idx].running = 1;
    if (!wins[idx].zoomed) {
        wins[idx].zx = wins[idx].x; wins[idx].zy = wins[idx].y;
        wins[idx].zw = wins[idx].w; wins[idx].zh = wins[idx].h;
    }
    bring_front(idx);
    notify_focus(idx);
    dirty = 1;
}

void gui_launch(const char *id) { app_launch(id); }

static int live_app_visible(void)
{
    for (int i = 0; i < win_n; i++) {
        if (!wins[i].visible) continue;
        const char *id = wins[i].app->id;
        if (id && (id[0] == 'c' || id[0] == 'a')) {
            if ((id[1] == 'l' && id[2] == 'o' && id[3] == 'c') ||
                (id[1] == 'c' && id[2] == 't'))
                return 1;   /* clock / activity */
        }
    }
    return 0;
}

int gui_app_dock_visible(const char *id)
{
    int i = app_index(id);
    if (i < 0 || i >= 32) return 0;
    return !(gset.dock_hide & (1u << i));
}

int gui_app_dock_set(const char *id, int visible)
{
    int i = app_index(id);
    if (i < 0 || i >= 32) return -1;
    if (visible) gset.dock_hide &= ~(1u << i);
    else gset.dock_hide |= (1u << i);
    settings_save();
    gui_invalidate();
    return 0;
}

int gui_remove_app(const char *id)
{
    int idx = app_unregister(id);
    if (idx < 0) return -1;
    if (launch_pending == idx) launch_pending = -1;
    else if (launch_pending > idx) launch_pending--;
    for (int i = idx; i + 1 < win_n; i++) {
        wins[i] = wins[i + 1];
        win_inited[i] = win_inited[i + 1];
    }
    memset(&wins[win_n - 1], 0, sizeof(win_t));
    win_inited[win_n - 1] = 0;
    win_n--;
    for (int i = 0; i < win_n; i++) if (zorder[i] > idx) zorder[i]--;
    for (int i = 0; i < dock_app_n; ) {
        if (dock_apps[i] == idx) {
            for (int k = i; k + 1 < dock_app_n; k++) dock_apps[k] = dock_apps[k + 1];
            dock_app_n--;
        } else {
            if (dock_apps[i] > idx) dock_apps[i]--;
            i++;
        }
    }
    notify_focus(focused_window());
    gui_invalidate();
    klog("gui: uninstalled app %s", id);
    return idx;
}

void gui_add_app(const app_t *a)
{
    int idx = app_index(a->id);
    if (idx < 0 || idx >= APP_MAX) return;
    win_t *w = &wins[idx];
    memset(w, 0, sizeof(*w));
    w->app = a; w->w = a->w; w->h = a->h;
    w->x = a->x; w->y = a->y;
    /* App defaults are authored for 1024x768.  Firmware may hand us 800x600
       (UEFI GOP) or a much larger panel; keep every window reachable. */
    if (w->w > gfx_width() - 16) w->w = gfx_width() - 16;
    if (w->h > gui_screen_h() - 70) w->h = gui_screen_h() - 70;
    if (w->x + w->w > gfx_width() - 8) w->x = gfx_width() - 8 - w->w;
    if (w->x < 8) w->x = 8;
    if (w->y + w->h > gui_screen_h() - 12) w->y = gui_screen_h() - 12 - w->h;
    if (w->y < 30) w->y = 30;
    w->zx = w->x; w->zy = w->y; w->zw = w->w; w->zh = w->h;
    w->ox = a->x + (a->w - 74) / 2; w->oy = a->y + (a->h - 56) / 2;
    w->ow = 74; w->oh = 56; w->t0 = now_ms();
    w->visible = 0; w->running = 0; w->anim = 0;
    zorder[idx] = idx;
    if (idx + 1 > win_n) win_n = idx + 1;
    if (a->init) a->init();
    app_launch(a->id);
}

/* Compact signature of the only chrome hover state that actually paints:
   which dock slot is magnified and which menu-bar title is highlighted.
   Moving inside the same slot used to force a full repaint per PS/2 packet. */
static int chrome_hover_key(int mx, int my)
{
    int key = 0;
    if (!dock_hidden) {
        dock_metrics();
        if (my >= dock_y - 6 && my <= dock_y + dock_h() + 6) {
            int items = dock_items();
            for (int i = 0; i < items; i++) {
                if (in_rect(mx, my, dock_item_x(i), dock_y - 6, dock_item_w(), dock_h() + 6)) {
                    key = 1 + i;
                    break;
                }
            }
        }
    }
    topbar_layout();
    for (int i = 0; i < 4; i++) {
        if (in_rect(mx, my, menus_x[i] - 6, 3, 8 * (int)strlen(menu_names[i]) + 12, 24)) {
            key += 100 * (i + 1);
            break;
        }
    }
    return key;
}

void gui_run(void)
{
    klog("gui: run enter");
    cursor_build();
    klog("gui: cursor built");
    settings_init();
    klog("gui: settings loaded");
    icons_init();
    klog("gui: icons ready");
    app_register(&app_terminal);
    app_register(&app_files);
    app_register(&app_editor);
    app_register(&app_notes);
    app_register(&app_calc);
    app_register(&app_settings);
    app_register(&app_system);
    app_register(&app_about);
    app_register(&app_clock);
    app_register(&app_activity);
    app_register(&app_calendar);
    app_register(&app_mines);
    app_register(&app_paint);
    app_register(&app_photos);
    app_register(&app_store);
    app_register(&app_installer);
    app_register(&app_dev);
    /* API 9 device manager: preload once so its dock tile exists on first paint */
    if (app_load_external("/bin/device.app") != 0)
        klog("gui: device.app not mapped");
    /* QuickJS engine (r8): freestanding ring-3 app, dock tile ready at boot */
    if (app_load_external("/bin/qjs.app") != 0)
        klog("gui: qjs.app not mapped");
    /* browser.app is 12 KiB and stalls the ring3 slot map on a cold cache:
       load it lazily from the dock instead of blocking first paint */
    /* /bin enumeration walks the whole ext4 tree; do it after the first frame */

    win_n = app_count();
    klog("gui: registered %d apps", win_n);
    for (int i = 0; i < win_n; i++) {
        const app_t *a = app_at(i);
        wins[i].app = a;
        wins[i].w = a->w;
        wins[i].h = a->h;
        wins[i].x = a->x;
        wins[i].y = a->y;
        if (wins[i].w > gfx_width() - 16) wins[i].w = gfx_width() - 16;
        if (wins[i].h > gfx_height() - 70) wins[i].h = gfx_height() - 70;
        if (wins[i].x + wins[i].w > gfx_width() - 8) wins[i].x = gfx_width() - 8 - wins[i].w;
        if (wins[i].x < 8) wins[i].x = 8;
        if (wins[i].y + wins[i].h > gfx_height() - 12) wins[i].y = gfx_height() - 12 - wins[i].h;
        if (wins[i].y < 30) wins[i].y = 30;
        wins[i].zx = wins[i].x; wins[i].zy = wins[i].y;
        wins[i].zw = wins[i].w; wins[i].zh = wins[i].h;
        wins[i].visible = 0;                     /* clean boot: no app auto-opens */
        wins[i].running = 0;
        wins[i].ox = a->x + (a->w - 74) / 2;
        wins[i].oy = a->y + (a->h - 56) / 2;
        wins[i].ow = 74;
        wins[i].oh = 56;
        wins[i].t0 = now_ms();
        wins[i].anim = 0;
        zorder[i] = i;
        /* Nothing is running yet: every app, including built-ins, is cold
           until the user clicks its Dock icon. */
        win_inited[i] = 0;
    }
    klog("gui: windows laid out");
    bring_front(0);
    vgpu_init();
    klog("gui: vgpu init done");
    build_bg();
    klog("gui: background built");
    desk_load();
    notify_init();
    klog("gui: first paint");
    paint();
    fade_in();
    /* Put Browser in the dock on first boot without blocking the first paint:
       the binary is mapped only after the desktop is already visible. */
    if (ext_try_load("browser")) { dock_sync(); dirty = 1; klog("gui: browser dock tile ready"); }
    klog("gui: desktop loop");

    int prev_left = 0, prev_right = 0;
    int last_mx = mouse_x(), last_my = mouse_y();
    char last_clk[10] = "";

    for (;;) {
        extern void xhci_service(void);
        xhci_service();              /* root-port hot plug, throttled inside */
        net_dhcp_tick();             /* poll NIC, T1/T2 renew, lease expiry */
        cron_tick();                 /* fire due crontab jobs once a minute */
        if (power_sleep_take()) { screen_off = 1; dirty = 1; }
        int mx = mouse_x(), my = mouse_y(), left = mouse_left();

        int moved = (mx != last_mx || my != last_my);
        if (screen_off) {
            if (moved || left) { screen_off = 0; dirty = 1; }
        } else if (moved) {
            /* Overlays paint their own hover rows, and a held button means an
               app is tracking the drag, so those still repaint every packet.
               Plain chrome only repaints when the magnified slot or the
               highlighted menu title changes; otherwise just move the cursor. */
            static int last_hover_key = -1;
            int overlay = apple_open || bar_open >= 0 || lp_open ||
                          cc_open || sp_open || mc_open || ql_open || sw_open;
            int hk = chrome_hover_key(mx, my);
            if (left || overlay) dirty = 1;
            else if (hk != last_hover_key) dirty = 1;
            else if (!dirty) cursor_place(mx, my);
            last_hover_key = hk;
            last_mx = mx; last_my = my;
        }
        if (!screen_off) hot_corners_poll(mx, my, left);
        int cx, cy;
        while (mouse_pop_click(&cx, &cy)) {
            static uint32_t last_ct; static int last_cx, last_cy, streak;
            uint32_t ct = now_ms();
            if (ct - last_ct < 420 && cx - last_cx < 6 && last_cx - cx < 6 &&
                cy - last_cy < 6 && last_cy - cy < 6) streak++;
            else streak = 0;
            last_ct = ct; last_cx = cx; last_cy = cy;
            dbl_click = streak >= 1;
            mouse_down(cx, cy);
            dbl_click = 0;
            dirty = 1;
        }

        /* wheel: overlays scroll, otherwise the app under the pointer gets it */
        int wy = mouse_wheel_pop();
        if (wy) {
            if (ql_open) {
                ql_scroll -= wy * 2;
                if (ql_scroll < 0) ql_scroll = 0;
                dirty = 1;
            } else if (!lock_is_locked() && !mc_open && !sw_open) {
                for (int wi = win_n - 1; wi >= 0; wi--) {
                    int id = zorder[wi];
                    win_t *w = &wins[id];
                    if (!w->visible || w->anim) continue;
                    if (!in_rect(mx, my, w->x, w->y + TITLE_H, w->w, w->h - TITLE_H)) continue;
                    if (w->app->wheel) {
                        app_bind_priv(w->app->priv);
                        w->app->wheel(wy);
                        app_bind_priv(0);
                    }
                    dirty = 1;
                    break;
                }
            }
        }
        if (!left && prev_left) {
            if (dock_drag_app >= 0) {
                int a = dock_drag_app;
                int was_drag = dock_drag_moved;
                dock_drag_app = -1;
                dock_drag_moved = 0;
                if (was_drag) {
                    if (my < dock_y - 6 && my > 30)
                        desk_add(a, mx - 32, my - 18);
                } else if (!wins[a].running || !wins[a].visible) {
                    app_launch(wins[a].app->id);
                } else {
                    bring_front(a); notify_focus(a);
                }
                dirty = 1;
            }
            if (drag_file_buf[0]) {
                for (int i = win_n - 1; i >= 0; i--) {
                    int id = zorder[i]; win_t *w = &wins[id];
                    if (!w->visible || w->anim || !in_rect(mx, my, w->x, w->y, w->w, w->h)) continue;
                    if (!strcmp(w->app->id, "appinstaller")) installer_drop(drag_file_buf);
                    break;
                }
                drag_file_buf[0] = 0;
            }
            if (drag_win >= 0) {
                /* edge snap: drop near the left/right border and the window
                   takes half the desktop, like macOS tiling */
                win_t *w = &wins[drag_win];
                int W = gfx_width(), H = dock_y;
                if (mx < W / 10) {
                    w->x = 8; w->y = 34;
                    w->w = W / 2 - 12; w->h = H - 44;
                    w->anim = 0;
                } else if (mx > W - W / 10) {
                    w->x = W / 2 + 4; w->y = 34;
                    w->w = W / 2 - 12; w->h = H - 44;
                    w->anim = 0;
                }
            }
            drag_win = -1;
            resize_win = -1;
            dirty = 1;
        }
        prev_left = left;
        int right = mouse_right();
        if (right && !prev_right && !lock_is_locked()) {
            ctx_open = 0;
            if (!dock_right_down(mx, my)) {
                int over_win = 0;
                for (int wi = win_n - 1; wi >= 0; wi--) {
                    int id = zorder[wi]; win_t *w = &wins[id];
                    if (w->visible && !w->anim && in_rect(mx, my, w->x, w->y, w->w, w->h)) { over_win = 1; break; }
                }
                if (!over_win && my > 30 && my < dock_y - 4) {
                    ctx_open = 1;
                    ctx_x = mx; ctx_y = my;
                    if (ctx_x + CTX_W > gfx_width() - 8) ctx_x = gfx_width() - CTX_W - 8;
                    if (ctx_y + CTX_H > dock_y - 8) ctx_y = dock_y - CTX_H - 8;
                }
            }
            dirty = 1;
        }
        prev_right = right;

        if (left && dock_drag_app >= 0) {
            int dx = mx - dock_drag_sx, dy = my - dock_drag_sy;
            if (dx > 8 || dx < -8 || dy > 8 || dy < -8) dock_drag_moved = 1;
            if (dock_drag_moved) dirty = 1;
        }
        if (left && resize_win >= 0) {
            win_t *w = &wins[resize_win];
            int nw = rs_w0 + (mx - rs_mx), nh = rs_h0 + (my - rs_my);
            if (nw < 220) nw = 220;
            if (nh < 160) nh = 160;
            if (w->x + nw > gfx_width() - 8) nw = gfx_width() - 8 - w->x;
            if (w->y + nh > gui_screen_h() - 4) nh = gui_screen_h() - 4 - w->y;
            if (nw != w->w || nh != w->h) { w->w = nw; w->h = nh; dirty = 1; }
        }

        if (left && drag_win >= 0) {
            win_t *w = &wins[drag_win];
            int nx = mx - drag_dx, ny = my - drag_dy;
            int max_x = gfx_width() - 120;
            int max_y = gui_screen_h() - 40;
            if (nx < -w->w + 120) nx = -w->w + 120;
            if (nx > max_x) nx = max_x;
            if (ny < 34) ny = 34;
            if (ny > max_y) ny = max_y;
            if (nx != w->x || ny != w->y) {
                w->x = nx; w->y = ny;
                if (!w->zoomed) { w->zx = nx; w->zy = ny; }
                dirty = 1;
            }
        }

        while (kbd_any_event()) {
            uint16_t ev = kbd_pop_event();
            if (ev == KEV_NONE) break;
            uint16_t kcode = ev & K_CODE;

            /* macOS chords: Cmd+Space opens Spotlight, Cmd+L opens Launchpad.
               They sit above the app handlers so a terminal cannot swallow them. */
            /* kernel-level chords: Ctrl+Alt+Del reboots at once, Ctrl+Cmd+Q
               locks the session the way macOS does. */
            if (kcode == K_DEL && (ev & K_CTRL) && (ev & K_ALT)) { power_reboot(); }
            /* Ctrl+letter is delivered as the legacy control byte (0x11 for
               Ctrl-Q), so the chord has to match that spelling too. */
            if (((kcode == 0x11 || kcode == KEV_CHAR('q')) && (ev & K_GUI) && (ev & K_CTRL)) ||
                (kcode == 0x0C && (ev & K_CTRL) && (ev & K_ALT))) {   /* Ctrl+Alt+L fallback */
                lock_show(); dirty = 1; continue;
            }
            if (kcode == K_SPACE && (ev & K_GUI)) {
                sp_open = !sp_open; sp_len = 0; sp_q[0] = 0;
                if (sp_open) { sp_build(); sp_filter(); }
                dirty = 1; continue;
            }
            if (kcode == 'l' && (ev & K_GUI)) {
                lp_open = !lp_open; lp_t0 = now_ms(); dirty = 1; continue;
            }
            /* Launchpad is keyboard driven: arrows walk the grid, Enter launches,
               anything else is swallowed so it cannot leak into the focus app. */
            if (lp_open) {
                if (kcode == K_ESC) { lp_open = 0; dirty = 1; continue; }
                if (kcode == K_ENTER) {
                    if (lp_sel < win_n) app_launch(wins[lp_sel].app->id);
                    lp_open = 0; dirty = 1; continue;
                }
                if (kcode == K_LEFT || kcode == K_RIGHT || kcode == K_UP || kcode == K_DOWN) {
                    int cols, cw, chh, ox, oy;
                    launchpad_layout(&cols, &cw, &chh, &ox, &oy);
                    if (kcode == K_LEFT  && lp_sel > 0) lp_sel--;
                    else if (kcode == K_RIGHT && lp_sel + 1 < win_n) lp_sel++;
                    else if (kcode == K_UP   && lp_sel - cols >= 0) lp_sel -= cols;
                    else if (kcode == K_DOWN && lp_sel + cols < win_n) lp_sel += cols;
                    dirty = 1; continue;
                }
                continue;
            }

            if (lock_is_locked()) {
                /* Enter/Backspace arrive as key codes, not bytes; the lock
                   prompt has to see them as 10/8 or it can never unlock. */
                int lc = -1;
                if (kcode == K_ENTER) lc = 10;
                else if (kcode == K_BACKSPACE) lc = 8;
                else if (kcode == K_ESC) lc = 27;
                else if (kcode && kcode < 0x100) lc = (int)kcode;
                if (lc < 0) continue;
                lock_key((char)lc); dirty = 1; continue;
            }
            if (overlay_key(ev)) { dirty = 1; continue; }

            int c;
            if (kcode == K_ESC) c = 27;
            else if (kcode == K_ENTER) c = 10;      /* apps expect '\n' */
            else if (kcode == K_BACKSPACE) c = 8;
            else if (kcode == K_TAB) c = '\t';
            else if (kcode == K_SPACE) c = ' ';
            /* legacy arrow markers so list apps keep their cursor keys */
            else if (kcode == K_UP)    c = (int)0x81;
            else if (kcode == K_DOWN)  c = (int)0x82;
            else if (kcode == K_LEFT)  c = (int)0x83;
            else if (kcode == K_RIGHT) c = (int)0x84;
            else if (kcode && kcode < 0x100) c = (int)kcode;
            else continue;
            if (c < 0) continue;
            if (sp_open) {
                if (c == 27) { sp_open = 0; dirty = 1; continue; }
                if (c == 0x81) { if (sp_sel > 0) sp_sel--; dirty = 1; continue; }
                if (c == 0x82) { if (sp_sel + 1 < sp_res_n) sp_sel++; dirty = 1; continue; }
                if (c == 13 || c == 10) { sp_run(sp_sel); continue; }
                if (c == 8) { if (sp_len > 0) { sp_q[--sp_len] = 0; sp_filter(); } dirty = 1; continue; }
                if (c >= 32 && sp_len < 30) { sp_q[sp_len++] = (char)c; sp_q[sp_len] = 0; sp_filter(); dirty = 1; }
                continue;
            }
            if (screen_off) { screen_off = 0; dirty = 1; continue; }
            if (c == 27) {
                if (lp_open) { lp_open = 0; dirty = 1; continue; }
                if (apple_open) { apple_open = 0; dirty = 1; continue; }
                if (bar_open >= 0) { bar_open = -1; dirty = 1; continue; }
            }
            int f = focused_window();
            if (f >= 0 && wins[f].app->key) wins[f].app->key((char)c);
            dirty = 1;
        }

        int h, m, s;
        time_now(&h, &m, &s);
        char clk[12];
        (void)s;
        fmt2(clk, h); clk[2] = ':';
        fmt2(clk + 3, m); clk[5] = 0;
        if (strcmp(clk, last_clk) != 0) { strcpy(last_clk, clk); dirty = 1; }

        static uint32_t last_live;
        if (live_app_visible() && timer_uptime_ms() - last_live >= 700) {
            last_live = timer_uptime_ms();
            dirty = 1;
        }

        static uint32_t idle_ms;
        static int was_locked;
        int now_locked = lock_is_locked();
        if (now_locked != was_locked) { idle_ms = timer_uptime_ms(); was_locked = now_locked; }
        if (left || right || mouse_x() != last_mx || mouse_y() != last_my) idle_ms = timer_uptime_ms();
        last_mx = mouse_x(); last_my = mouse_y();
        if (!now_locked && gset.autolock_min > 0 &&
            timer_uptime_ms() - idle_ms > (uint32_t)gset.autolock_min * 60000u) { lock_show(); idle_ms = timer_uptime_ms(); }
        anim_step();
        notify_tick();
        if (animating()) dirty = 1;

        /* 100 Hz animation ticks do not need 100 full software frames.
           Pace compositor output to a stable 50–60 fps and leave CPU for
           input, apps and the serial log. */
        static uint32_t last_paint_ms;
        uint32_t paint_now = timer_uptime_ms();
        if (dirty && paint_now - last_paint_ms >= 12) {
            paint();
            last_paint_ms = timer_uptime_ms();
        }

        /* Boot policy: no application opens itself.  The desktop starts with
           zero windows; even apps listed in /home/user/autostart wait for a
           user action.  autostart_run() stays available for explicit use. */
        hlt();
    }
}
