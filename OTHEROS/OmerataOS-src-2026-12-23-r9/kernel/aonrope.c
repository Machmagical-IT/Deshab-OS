#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "app.h"
#include "icons.h"
#include "ext4.h"
#include "cas.h"
#include "timer.h"

#define STORE_MAX 10

typedef struct {
    char path[112];
    cas_meta_t m;
} store_item_t;

static store_item_t items[STORE_MAX];
static int item_n;
static int tab;                    /* 0 discover, 1 apps, 2 installed, 3 updates */
static int msg_t;
static char msg[96];

static int installed(const store_item_t *it)
{
    return app_index(it->m.id) >= 0;
}

static int ends_copk(const char *s)
{
    int n = (int)strlen(s);
    return n > 5 && !strcmp(s + n - 5, ".copk");
}

static void store_scan(void)
{
    item_n = 0;
    fs_mkdir("/home/user/Apps");
    fs_dirent_t de[16]; int n = 0;
    if (fs_listdir("/home/user/Apps", de, 16, &n) != 0) return;
    for (int i = 0; i < n && item_n < STORE_MAX; i++) {
        if (!ends_copk(de[i].name)) continue;
        store_item_t *it = &items[item_n];
        strcpy(it->path, "/home/user/Apps/");
        strcat(it->path, de[i].name);
        char em[64];
        if (cas_meta_read(it->path, &it->m, em, sizeof(em)) == 0) item_n++;
        else klog("store: skip %s (%s)", de[i].name, em);
    }
}

static void store_init(void)
{
    tab = 0; msg_t = 0; msg[0] = 0;
    store_scan();
}

static void store_focus(int on)
{
    if (on) { store_scan(); gui_invalidate(); }
}

static void set_msg(const char *s)
{
    int i = 0; while (s[i] && i < 95) { msg[i] = s[i]; i++; } msg[i] = 0;
    msg_t = timer_uptime_ms();
}

static void store_act(int idx)
{
    if (idx < 0 || idx >= item_n) return;
    store_item_t *it = &items[idx];
    if (installed(it)) {
        app_launch(it->m.id);
        set_msg("Opened installed app");
    } else {
        installer_request(it->path);
        char b[96] = "App Installer opened for ";
        int n = (int)strlen(b), j = 0;
        while (it->m.name[j] && n < 94) b[n++] = it->m.name[j++];
        b[n] = 0;
        set_msg(b);
    }
}

static const char *tab_title(void)
{
    return tab == 2 ? "Installed" : tab == 3 ? "Updates" : tab == 1 ? "Apps" : "Discover";
}

static void nav(int x, int y, int w, const char *label, int active)
{
    if (active) {
        gfx_rrect(x, y, w, 30, 8, RGB(228, 238, 253));
        gfx_rrect_aa(x, y, w, 30, 8, RGB(160, 190, 240), 40);
    }
    gfx_text(x + 14, y + 7, label, active ? C_ACCENT : RGB(90, 96, 108), 1);
}

static void store_draw(int x, int y, int w, int h)
{
    int oy = y;
    gfx_fill(x, oy, w, h, RGB(248, 249, 251));
    /* sidebar */
    gfx_fill(x, oy, 188, h, RGB(242, 243, 246));
    gfx_fill(x + 187, oy, 1, h, RGB(219, 222, 228));

    draw_logo_mark(x + 14, oy + 12, 34, 0);
    gfx_text_aa(x + 58, oy + 14, "AONROPE", RGB(18, 18, 22));
    gfx_text(x + 59, oy + 34, "商店", RGB(120, 125, 136), 1);

    int ny = oy + 74;
    nav(x, ny, 164, "发现", tab == 0); ny += 36;
    nav(x, ny, 164, "应用", tab == 1); ny += 36;
    nav(x, ny, 164, "更新", tab == 3); ny += 36;
    nav(x, ny, 164, "已安装", tab == 2);

    gfx_text_clipped(x + 14, oy + h - 42, 158, "纯 .copk 文件", RGB(130, 136, 148), 1);
    gfx_text_clipped(x + 14, oy + h - 26, 158, "由你决定安装", RGB(130, 136, 148), 1);

    int cx = x + 208, cw = w - 228;
    gfx_text_aa(cx, oy + 16, tab_title(), RGB(24, 24, 28));
    gfx_text(cx, oy + 46, "来自 AONROPE 精选的应用集合", RGB(130, 136, 148), 1);

    /* build the visible set for the current tab */
    int visible[STORE_MAX], vn = 0;
    for (int i = 0; i < item_n; i++) {
        if (tab == 2 && !installed(&items[i])) continue;
        visible[vn++] = i;
    }
    int feat = vn ? visible[0] : -1;

    if (feat >= 0) {
        store_item_t *it = &items[feat];
        gfx_rrect_vgrad(cx, oy + 68, cw, 118, 14, RGB(18, 104, 236), RGB(82, 102, 226));
        gfx_rrect_aa(cx, oy + 68, cw, 118, 14, C_WHITE, 30);
        gfx_fill(cx + 1, oy + 69, cw - 2, 38, RGB(8, 92, 218));
        gfx_text(cx + 18, oy + 78, "精选  /  AONROPE 推荐", RGB(225, 238, 255), 1);
        icon_draw(it->m.icon, cx + 18, oy + 112, 52);
        gfx_text_aa(cx + 82, oy + 104, it->m.name, C_WHITE);
        gfx_text(cx + 82, oy + 128, it->m.version[0] ? it->m.version : "1.0", RGB(220, 232, 255), 1);
        gfx_text_clipped(cx + 82, oy + 148, cw - 190, it->m.body, RGB(232, 241, 255), 1);
        app_button(cx + cw - 106, oy + 142, 86, 30, installed(it) ? "打开" : "获取", 1);
    } else {
        gfx_rrect(cx, oy + 68, cw, 118, 14, C_WHITE);
        gfx_text(cx + 20, oy + 98, tab == 2 ? "还没有安装任何应用" : "货架是空的",
                 RGB(60, 64, 72), 1);
        gfx_text(cx + 20, oy + 120, "把 .copk 放进 /home/user/Apps 后刷新。",
                 RGB(130, 136, 148), 1);
    }

    if (tab == 3) {
        gfx_text(cx, oy + 210, "全部为最新", RGB(30, 140, 80), 1);
        gfx_text(cx, oy + 232, "每次安装前都校验软件包 CRC32。", RGB(130, 136, 148), 1);
        gfx_text(cx, oy + 254, "没有后台下载，也不会强制更新。", RGB(130, 136, 148), 1);
    } else {
        gfx_text(cx, oy + 208, tab == 2 ? "已安装应用" : "全部应用", RGB(120, 126, 138), 1);
        int ry = oy + 226;
        int shown = 0;
        for (int vi = 0; vi < vn && shown < 5; vi++, shown++) {
            store_item_t *it = &items[visible[vi]];
            gfx_rrect(cx, ry, cw, 54, 10, C_WHITE);
            gfx_rrect_aa(cx, ry, cw, 54, 10, RGB(160, 175, 200), 28);
            icon_draw(it->m.icon, cx + 14, ry + 11, 32);
            gfx_text(cx + 58, ry + 7, it->m.name, RGB(28, 28, 32), 1);
            gfx_text(cx + 58, ry + 24, it->m.author[0] ? it->m.author : "Omerata", RGB(125, 130, 142), 1);
            gfx_text_clipped(cx + 58, ry + 39, cw - 158, it->m.body, RGB(90, 96, 108), 1);
            app_button(cx + cw - 88, ry + 14, 72, 26, installed(it) ? "打开" : "获取", installed(it) ? 0 : 1);
            ry += 60;
        }
    }

    if (msg_t && timer_uptime_ms() - msg_t < 6000)
        gfx_text_clipped(cx, oy + h - 28, cw, msg, RGB(40, 100, 210), 1);
    else
        gfx_text(cx, oy + h - 28, "AONROPE 商店  /  软件包不压缩", RGB(150, 155, 166), 1);
}

static void store_click(int x, int y)
{
    int cx = 208, cw = 800 - 228;
    if (x < 188) {
        if (y >= 74 && y < 104) tab = 0;
        else if (y >= 110 && y < 140) tab = 1;
        else if (y >= 146 && y < 176) tab = 3;
        else if (y >= 182 && y < 212) tab = 2;
        else return;
        msg_t = 0; gui_invalidate(); return;
    }

    int visible[STORE_MAX], vn = 0;
    for (int i = 0; i < item_n; i++) {
        if (tab == 2 && !installed(&items[i])) continue;
        visible[vn++] = i;
    }
    int feat = vn ? visible[0] : -1;
    if (feat >= 0 && x >= cx + cw - 106 && x < cx + cw - 20 && y >= 142 && y < 172) {
        store_act(feat); gui_invalidate(); return;
    }
    if (tab != 3) {
        int ry = 226;
        for (int vi = 0; vi < vn && vi < 5; vi++, ry += 60) {
            if (y >= ry + 14 && y < ry + 40 && x >= cx + cw - 88 && x < cx + cw - 16) {
                store_act(visible[vi]); gui_invalidate(); return;
            }
        }
    }
}

const app_t app_store = {
    "aonrope-store", "AONROPE 商店", "A", ICON_STORE, "商店", 800, 610, 150, 70,
    store_init, store_draw, 0, store_click, 0, store_focus, 0, 0, 0
};
