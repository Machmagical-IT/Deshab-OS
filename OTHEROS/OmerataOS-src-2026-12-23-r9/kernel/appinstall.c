#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "app.h"
#include "icons.h"
#include "gui.h"
#include "ext4.h"
#include "settings.h"
#include "notify.h"
#include "cas.h"
#include "pkgsec.h"
#include "timer.h"

#define SRC_MAX 10
static char srcs[SRC_MAX][52];
static int src_n, sel, msg_t, iw, ih;
static char msg[72];
static char req[96];
static int stage;                 /* 0 idle, 1 installing animation, 2 done */
static uint32_t stage_t0, pct;
static char pending[96];

void installer_request(const char *path)
{
    int i = 0;
    while (path[i] && i < 95) { req[i] = path[i]; i++; }
    req[i] = 0; msg[0] = 0; msg_t = 0;
    app_launch("appinstaller");
}

void installer_drop(const char *path)
{
    installer_request(path);
    int i = 0; while (path[i] && i < 95) { pending[i] = path[i]; i++; } pending[i] = 0;
    msg[0] = 0; msg_t = 0; stage = 1; pct = 8;
    stage_t0 = timer_uptime_ms();
    gui_invalidate();
}

static int ends_copk(const char *s)
{
    int n = (int)strlen(s);
    return n > 5 && !strcmp(s + n - 5, ".copk");
}

static void inst_scan(void)
{
    src_n = 0; sel = 0;
    fs_dirent_t de[SRC_MAX];
    int n = 0;
    int lr = fs_listdir("/home/user/Apps", de, SRC_MAX, &n);
    if (lr == 0) {
        for (int i = 0; i < n && src_n < SRC_MAX; i++) {
            if (!ends_copk(de[i].name)) continue;
            int j = 0;
            while (de[i].name[j] && j < 51) { srcs[src_n][j] = de[i].name[j]; j++; }
            srcs[src_n][j] = 0; src_n++;
        }
    }
    if (req[0]) {
        int k = (int)strlen(req), e = k;
        while (e > 0 && req[e - 1] != '/') e--;
        for (int i = 0; i < src_n; i++) if (!strcmp(req + e, srcs[i])) sel = i;
    }
    if (sel >= src_n) sel = src_n ? src_n - 1 : 0;
}

static void inst_init(void)
{
    fs_mkdir("/home/user/Apps");
    inst_scan();
}

static void dashed_rect(int x, int y, int w, int h, uint32_t color)
{
    for (int i = 0; i < w; i += 10) {
        gfx_fill(x + i, y, (i + 6 < w ? 6 : w - i), 1, color);
        gfx_fill(x + i, y + h - 1, (i + 6 < w ? 6 : w - i), 1, color);
    }
    for (int i = 0; i < h; i += 10) {
        gfx_fill(x, y + i, 1, (i + 6 < h ? 6 : h - i), color);
        gfx_fill(x + w - 1, y + i, 1, (i + 6 < h ? 6 : h - i), color);
    }
}

static const char *cur_path(char *out, int cap)
{
    if (req[0]) {
        int i = 0; while (req[i] && i < cap - 1) { out[i] = req[i]; i++; } out[i] = 0; return out;
    }
    strcpy(out, "/home/user/Apps/");
    if (src_n) {
        int n = (int)strlen(out), j = 0;
        while (srcs[sel][j] && n < cap - 1) out[n++] = srcs[sel][j++];
        out[n] = 0;
    }
    return out;
}

static void do_install(const char *path)
{
    char m[64];
    int rc = cas_install(path, m, sizeof(m));
    int p = 0; while (m[p] && p < 63) { msg[p] = m[p]; p++; }
    msg[p] = 0; msg_t = rc == 0 ? 70 : -70;
    stage = rc == 0 ? 2 : 0;
    pct = rc == 0 ? 100 : 0;
    stage_t0 = timer_uptime_ms();
    notify_post(rc == 0 ? "软件包已安装" : "安装失败", msg, rc == 0 ? ICON_FOLDER : ICON_BELL);
    inst_scan();
}

static int sel_id(char *id)
{
    id[0] = 0;
    if (!src_n || sel < 0 || sel >= src_n) return 0;
    int i = 0;
    while (srcs[sel][i] && i < 23) { id[i] = srcs[sel][i]; i++; }
    id[i] = 0;
    if (i > 5 && !strcmp(id + i - 5, ".copk")) id[i - 5] = 0;
    return id[0] != 0;
}

static int sel_installed(void)
{
    char id[24], path[64];
    if (!sel_id(id)) return 0;
    ksnprintf(path, sizeof(path), "/bin/%s.copk", id);
    return fs_stat(path, &(fs_node_t){0}) == 0;
}

static void inst_draw(int x, int y, int w, int h)
{
    iw = w; ih = h;
    uint32_t now = timer_uptime_ms();

    /* Flat installer chrome: white sheet, black logo, single blue action. */
    gfx_fill(x, y, w, h, RGB(250, 250, 252));
    draw_logo_mark(x + 16, y + 12, 34, 0);
    gfx_text_aa(x + 62, y + 12, "应用安装器", RGB(18, 18, 20));
    gfx_fill(x + 16, y + 64, w - 32, 1, RGB(218, 220, 226));

    int dz_y = y + 68, dz_h = 80;
    gfx_rrect(x + 16, dz_y, w - 32, dz_h, 10, RGB(255,255,255));
    dashed_rect(x + 17, dz_y + 1, w - 34, dz_h - 2, RGB(160, 178, 205));
    gfx_text(x + 32, dz_y + 8, "把 .COPK 软件包拖到这里", RGB(40, 100, 210), 1);
    gfx_text(x + 32, dz_y + 24, "或从 /home/user/Apps 选择一个包", C_TEXT_FAINT, 1);
    gfx_text(x + 32, dz_y + 42, "软件包不压缩；安装前校验 SHA-256 与签名。", C_TEXT_FAINT, 1);
    char cp[100]; cur_path(cp, 100);
    gfx_text_clipped(x + 32, dz_y + 58, w - 64, cp, C_TEXT_DIM, 1);

    int ly = dz_y + dz_h + 12;
    gfx_text(x + 16, ly, "软件包（SHA-256 + 签名）", C_TEXT_DIM, 1);
    gfx_text(x + w - 150, ly, gset.install_on ? "允许安装" : "安装已禁用",
             gset.install_on ? RGB(30, 140, 80) : RGB(190, 55, 55), 1);
    ly += 20;
    int list_h = 140;
    gfx_fill(x + 16, ly, w - 32, list_h, RGB(255,255,255));
    for (int i = 0; i < src_n && i < 6; i++) {
        int ry = ly + 4 + i * 22;
        if (i == sel) gfx_fill(x + 18, ry - 2, w - 36, 20, RGB(232, 240, 253));
        icon_draw(ICON_FILE, x + 24, ry, 18);
        gfx_text_clipped(x + 48, ry + 2, w - 180, srcs[i], C_TEXT, 1);
        char id[24], bp[64];
        int k = 0; while (srcs[i][k] && k < 23) { id[k] = srcs[i][k]; k++; } id[k] = 0;
        if (k > 5 && !strcmp(id + k - 5, ".copk")) id[k - 5] = 0;
        ksnprintf(bp, sizeof(bp), "/bin/%s.copk", id);
        int has = fs_stat(bp, &(fs_node_t){0}) == 0;
        gfx_text(x + w - 112, ry + 2, has ? "已安装" : ".copk", has ? RGB(30,140,80) : C_TEXT_FAINT, 1);
    }
    if (!src_n) gfx_text(x + 30, ly + 18, "暂无 .copk 软件包，可从文件拖入。", C_TEXT_FAINT, 1);

    int by = ly + list_h + 8;
    app_button(x + 16, by, 196, 32, "安装选中的软件包", src_n ? 1 : 0);
    app_button(x + 222, by, 120, 32, "开发工具", 0);
    int can_un = sel_installed();
    gfx_rrect(x + 352, by, 124, 32, 8, can_un ? RGB(255, 241, 241) : RGB(244, 245, 248));
    gfx_text_clipped(x + 352, by + 8, 124, "卸载选中软件", can_un ? RGB(190,55,55) : RGB(160,164,172), 1);

    int py = by + 34;
    char path[100] = "";
    pkg_sec_t sec;
    memset(&sec, 0, sizeof(sec));
    if (req[0] || src_n) {
        cur_path(path, 100);
        pkg_verify_file(path, &sec);
    }
    gfx_text(x + 16, py, "安全检测", C_TEXT_DIM, 1);
    char hx[65]; pkg_hex32(sec.digest, hx);
    char sl[96];
    if (!path[0]) strcpy(sl, "SHA-256  /  未选择软件包");
    else {
        char shorthex[17]; memcpy(shorthex, hx, 16); shorthex[16] = 0;
        ksnprintf(sl, sizeof(sl), "SHA-256  %s...  /  %u B", shorthex, (unsigned)sec.size);
    }
    gfx_text_clipped(x + 86, py, w - 102, sl, C_TEXT_FAINT, 1);

    const char *sigmsg;
    uint32_t sigcol;
    if (!path[0]) { sigmsg = "签名  等待软件包"; sigcol = C_TEXT_FAINT; }
    else if (sec.level >= PKG_LEVEL_SIGNED) { sigmsg = "签名  已校验（内置发布密钥）"; sigcol = RGB(30, 140, 80); }
    else if (sec.level == PKG_LEVEL_SHA) { sigmsg = "签名  缺失，严格模式拒绝安装"; sigcol = RGB(190, 55, 55); }
    else if (sec.level == PKG_LEVEL_LEGACY) { sigmsg = "签名  仅 CRC32，严格模式拒绝安装"; sigcol = RGB(190, 55, 55); }
    else { sigmsg = sec.error[0] ? sec.error : "签名  无法读取"; sigcol = RGB(190, 55, 55); }
    gfx_text_clipped(x + 16, py + 17, w - 32, sigmsg, sigcol, 1);

    int pw = w - 32;
    gfx_rrect(x + 16, py + 38, pw, 10, 5, RGB(226, 229, 236));
    if (pct) gfx_rrect(x + 16, py + 38, pw * (int)pct / 100, 10, 5, RGB(38, 118, 240));
    char ps[40]; ksnprintf(ps, sizeof(ps), "caps %x  /  %s", (unsigned)sec.caps,
                            stage == 2 ? "installed" : "strict");
    gfx_text(x + pw - 132, py + 33, ps, C_TEXT_FAINT, 1);

    if (msg_t) gfx_text_clipped(x + 20, y + h - 22, w - 40, msg, msg_t > 0 ? RGB(30, 140, 80) : RGB(190, 55, 55), 1);

    if (stage == 1) {
        uint32_t dt = now - stage_t0;
        if (dt < 260) pct = 12;
        else if (dt < 560) pct = 36;
        else if (dt < 860) pct = 68;
        else if (dt < 1120) pct = 90;
        else {
            char path[100]; cur_path(path, 100);
            char m[64]; int rc = cas_install(path, m, sizeof(m));
            int p = 0; while (m[p] && p < 63) { msg[p] = m[p]; p++; } msg[p] = 0;
            msg_t = rc == 0 ? 70 : -70; stage = rc == 0 ? 2 : 0; pct = rc == 0 ? 100 : 0; stage_t0 = now;
            notify_post(rc == 0 ? "软件包已安装" : "安装失败", msg, rc == 0 ? ICON_FOLDER : ICON_BELL);
            inst_scan();
        }
        gui_invalidate();
    } else if (stage == 2 && now - stage_t0 > 900) {
        stage = 0; pct = 0; gui_invalidate();
    }
}

static void do_uninstall(void)
{
    char id[24];
    if (!sel_id(id) || !sel_installed()) return;
    char m[64];
    int rc = cas_uninstall(id, m, sizeof(m));
    int p = 0; while (m[p] && p < 63) { msg[p] = m[p]; p++; } msg[p] = 0;
    msg_t = rc == 0 ? 70 : -70; stage = 0; pct = 0; stage_t0 = timer_uptime_ms();
    notify_post(rc == 0 ? "软件已卸载" : "卸载失败", msg, rc == 0 ? ICON_FOLDER : ICON_BELL);
    inst_scan();
    app_launch("appinstaller");
    gui_invalidate();
}

static void start_install(void)
{
    if (!src_n) return;
    cur_path(pending, 96);
    stage = 1; stage_t0 = timer_uptime_ms(); pct = 8;
    msg[0] = 0; msg_t = 0;
    gui_invalidate();
}

static void inst_click(int x, int y)
{
    /* Dragging a .copk from Files and releasing here installs it. */
    if (gui_drag_file()[0]) {
        installer_drop(gui_drag_file());
        gui_clear_drag_file();
        start_install();
        return;
    }
    int dz_y = 68;
    if (y >= dz_y && y < dz_y + 80) {
        if (!req[0] && src_n) { cur_path(req, 96); }
        return;
    }
    int ly = dz_y + 80 + 12 + 20;
    if (y >= ly && y < ly + 140) {
        int s = (y - ly) / 22;
        if (s >= 0 && s < src_n) { sel = s; req[0] = 0; msg_t = 0; gui_invalidate(); }
        return;
    }
    int by = ly + 140 + 8;
    if (x >= 16 && x < 212 && y >= by && y < by + 32) { start_install(); return; }
    if (x >= 222 && x < 342 && y >= by && y < by + 32) app_launch("dev");
    if (x >= 352 && x < 476 && y >= by && y < by + 32) do_uninstall();
}

static void inst_key(char k)
{
    if (k == 'u' || k == 'U') do_uninstall();
    else if (k == 'i' || k == 'I') start_install();
}

const app_t app_installer = {
    "appinstaller", "应用安装器", "I", ICON_FOLDER, "安装器", 720, 500, 180, 100,
    inst_init, inst_draw, inst_key, inst_click, 0, 0, 0, 0, 0
};
