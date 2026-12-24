#include "kstd.h"
#include "app.h"
#include "icons.h"
#include "gfx.h"
#include "theme.h"
#include "ext4.h"
#include "shell.h"
#include "timer.h"
#include "drivers.h"
#include "settings.h"
#include "gui.h"
#include "lock.h"
#include "notify.h"
#include "power.h"

/* --------------------------------------------------------------- widgets */
void app_switch_draw(int x, int y, int on)
{
    uint32_t track = on ? C_ACCENT : RGB(214, 219, 228);
    gfx_rrect_aa(x, y, 44, 24, 12, track, 255);
    gfx_rrect_aa(x, y, 44, 24, 12, RGB(255, 255, 255), 30);
    gfx_border_aa(x, y, 44, 24, 12, RGB(140, 156, 178), 40);
    int kx = on ? x + 22 : x + 2;
    gfx_rrect_aa(kx, y + 2, 20, 20, 10, RGB(255, 255, 255), 255);
    gfx_border_aa(kx, y + 2, 20, 20, 10, RGB(150, 160, 175), 60);
}

void app_slider_draw(int x, int y, int w, int v)
{
    gfx_rrect(x, y + 3, w, 6, 3, RGB(222, 226, 234));
    gfx_rrect(x, y + 3, (w * v) / 100, 6, 3, C_ACCENT);
    int kx = x + (w * v) / 100 - 7;
    if (kx < x - 2) kx = x - 2;
    if (kx > x + w - 12) kx = x + w - 12;
    gfx_rrect_aa(kx, y, 14, 14, 7, RGB(255, 255, 255), 255);
    gfx_border_aa(kx, y, 14, 14, 7, RGB(150, 162, 178), 70);
    gfx_border_aa(kx, y, 14, 14, 7, RGB(255, 255, 255), 90);
}

void app_swatch_draw(int x, int y, int r, uint32_t color, int selected)
{
    gfx_circle_aa(x + r, y + r, r, color, 255);
    if (selected) {
        gfx_circle_aa(x + r, y + r, r + 3, RGB(255, 255, 255), 255);
        gfx_circle_aa(x + r, y + r, r + 3, color, 120);
        gfx_circle_aa(x + r, y + r, r, color, 255);
    }
}

static void u32_to_str(uint32_t v, char *out)
{
    char buf[16];
    int n = 0;
    if (!v) buf[n++] = '0';
    while (v) { buf[n++] = (char)('0' + v % 10); v /= 10; }
    int i = 0;
    while (n) out[i++] = buf[--n];
    out[i] = 0;
}

/* forward declarations for the local helpers */
uint32_t accents_runtime(int i);
uint32_t wallpaper_top(int i);
uint32_t wallpaper_bot(int i);
void fmt2s(char *out, int v);
static void tz_label(int minutes, char *out);
static void tz_step(void);
static void notes_scan(void);
static void notes_open(int i);
static void notes_save(void);

/* ---------------------------------------------------------------- settings */
#define SIDEBAR_W 196
static int set_pane = 0;
static int set_w, set_h;
static char set_msg[40];

static const char *pane_names[13] = {
    "外观", "桌面", "显示器", "声音", "网络", "存储",
    "日期与时间", "通知", "用户与锁定", "应用与安装", "关于",
    "电源", "快捷键"
};

static void set_store(void)
{
    settings_apply();
    settings_save();
    gui_invalidate();
}

static void set_app_init(void)
{
    set_pane = 0;
    set_msg[0] = 0;
}

static void seg(int x, int y, int w, int h, const char **labels, int n, int sel)
{
    gfx_rrect(x, y, w, h, 8, RGB(236, 239, 245));
    int cw = w / n;
    gfx_rrect(x + sel * cw, y, cw, h, 8, C_ACCENT);
    for (int i = 0; i < n; i++) {
        int tw = 8 * (int)strlen(labels[i]);
        gfx_text(x + i * cw + (cw - tw) / 2, y + (h - 16) / 2, labels[i],
                 i == sel ? C_WHITE : RGB(60, 70, 88), 1);
    }
}

/* small macOS-style pane badges for the settings sidebar ---------------- */
static void pane_icon(int i, int x, int y, int s)
{
    int r = s / 4;
    switch (i) {
    case 0:  /* appearance: colour wheel */
        gfx_rrect(x, y, s, s, r, ui_accent);
        gfx_circle(x + s / 2, y + s / 2, s / 3, RGB(255, 255, 255));
        gfx_circle(x + s / 2, y + s / 2, s / 5, ui_accent_dark);
        break;
    case 1:  /* desktop: tiny wallpaper */
        gfx_rrect(x, y, s, s, r, RGB(58, 92, 190));
        gfx_rrect(x + 3, y + 3, s - 6, s - 9, r, RGB(120, 170, 255));
        gfx_circle(x + s - 6, y + 6, 2, RGB(255, 236, 150));
        break;
    case 2:  /* display: monitor */
        gfx_rrect(x, y, s, s, r, RGB(44, 48, 58));
        gfx_rrect(x + 2, y + 3, s - 4, s - 8, 2, RGB(130, 200, 255));
        gfx_rrect(x + s / 2 - 2, y + s - 4, 4, 2, 1, RGB(200, 210, 224));
        break;
    case 3:  /* sound: equaliser */
        gfx_rrect(x, y, s, s, r, RGB(255, 149, 0));
        for (int k = 0; k < 4; k++) {
            int hgt = 4 + (k * 3) % 9;
            gfx_rrect(x + 3 + k * 4, y + s - 3 - hgt, 2, hgt, 1, RGB(255, 255, 255));
        }
        break;
    case 4:  /* network: signal bars */
        gfx_rrect(x, y, s, s, r, RGB(10, 132, 255));
        for (int k = 0; k < 3; k++)
            gfx_rrect(x + 3 + k * 5, y + s - 4 - (k + 1) * 4, 3, (k + 1) * 4, 1,
                      RGB(255, 255, 255));
        break;
    case 5:  /* storage: drive stack */
        gfx_rrect(x, y, s, s, r, RGB(142, 142, 147));
        gfx_rrect(x + 3, y + 4, s - 6, 5, 2, RGB(240, 244, 250));
        gfx_rrect(x + 3, y + 11, s - 6, 5, 2, RGB(240, 244, 250));
        break;
    case 6:  /* date and time: calendar page */
        gfx_rrect(x, y, s, s, r, RGB(255, 255, 255));
        gfx_rrect(x, y, s, 7, r, RGB(255, 69, 72));
        gfx_rrect(x + 4, y + 10, s - 8, 2, 1, RGB(196, 204, 216));
        gfx_rrect(x + 4, y + 14, s - 8, 2, 1, RGB(196, 204, 216));
        break;
    case 7:  /* notifications: bell */
        gfx_rrect(x, y, s, s, r, RGB(255, 159, 10));
        gfx_rrect(x + 7, y + 4, s - 14, s - 9, s / 3, RGB(255, 255, 255));
        gfx_rrect(x + 5, y + s - 7, s - 10, 3, 1, RGB(255, 255, 255));
        gfx_circle(x + s / 2, y + s - 2, 2, RGB(255, 255, 255));
        break;
    case 11: /* power */
        gfx_rrect(x, y, s, s, r, RGB(32, 36, 46));
        gfx_circle_aa(x + s / 2, y + s / 2, s / 3, RGB(255, 255, 255), 230);
        gfx_rrect(x + s / 2 - 1, y + s / 4, 2, s / 3, 1, RGB(32, 36, 46));
        break;
    case 12: /* shortcuts: keyboard */
        gfx_rrect(x, y, s, s, r, RGB(118, 130, 150));
        gfx_rrect(x + 4, y + 5, 5, 5, 2, RGB(255, 255, 255));
        gfx_rrect(x + 11, y + 5, 5, 5, 2, RGB(255, 255, 255));
        gfx_rrect(x + 4, y + 12, 12, 4, 2, RGB(255, 255, 255));
        break;
    default: /* about: info */
        gfx_rrect(x, y, s, s, r, RGB(90, 200, 250));
        gfx_circle(x + s / 2, y + s / 2 - 4, 2, RGB(255, 255, 255));
        gfx_rrect(x + s / 2 - 1, y + s / 2, 2, 7, 1, RGB(255, 255, 255));
        break;
    }
}

static void settings_draw(int x, int y, int w, int h)
{
    set_w = w; set_h = h;

    /* sidebar */
    gfx_rrect(x, y, SIDEBAR_W, h, 10, RGB(242, 245, 250));
    gfx_blend(x + SIDEBAR_W - 1, y + 8, 1, h - 16, RGB(210, 218, 230), 120);
    int row = (h - 16) / 13;
    if (row > 34) row = 34;
    if (row < 24) row = 24;
    int isz = row - 12;
    if (isz > 20) isz = 20;
    if (isz < 14) isz = 14;
    for (int i = 0; i < 13; i++) {
        int ry = y + 8 + i * row;
        if (i == set_pane) {
            gfx_rrect_aa(x + 6, ry, SIDEBAR_W - 12, row - 4, 8, C_ACCENT, 255);
        }
        pane_icon(i, x + 10, ry + (row - isz) / 2, isz);
        gfx_text(x + 38, ry + (row - 16) / 2, pane_names[i], i == set_pane ? C_WHITE : C_TEXT, 1);
    }

    int cx = x + SIDEBAR_W + 18;
    int cw = w - SIDEBAR_W - 30;
    int cy = y + 6;

    gfx_text(cx, cy, pane_names[set_pane], C_TEXT, 1);
    gfx_text(cx, cy + 2, "", C_TEXT, 1);
    gfx_hline(cx, cy + 22, cw, RGB(230, 234, 241));

    int yy = cy + 38;

    if (set_pane == 0) {                     /* appearance */
        gfx_text(cx, yy, "强调色", C_TEXT_DIM, 1);
        yy += 22;
        for (int i = 0; i < 6; i++)
            app_swatch_draw(cx + i * 40, yy, 12, accents_runtime(i), i == gset.accent);
        yy += 40;
        gfx_text(cx, yy, "窗口透明度", C_TEXT_DIM, 1);
        yy += 22;
        app_slider_draw(cx, yy, cw - 20, gset.transparency);
        yy += 34;
        gfx_text(cx, yy, "程序坞尺寸", C_TEXT_DIM, 1);
        yy += 22;
        static const char *dl[3] = { "小", "中", "大" };
        seg(cx, yy, 240, 28, dl, 3, gset.dock_size);
        yy += 44;
        gfx_text(cx, yy, "更改会写入 /home/user/.omerata", C_TEXT_FAINT, 1);
    } else if (set_pane == 1) {              /* desktop */
        gfx_text(cx, yy, "墙纸", C_TEXT_DIM, 1);
        yy += 22;
        for (int i = 0; i < 4; i++) {
            int tx = cx + i * 118;
            if (i == gset.wallpaper) {
                gfx_rrect_aa(tx - 4, yy - 4, 100, 68, 10, C_ACCENT, 255);
            }
            gfx_rrect(tx, yy, 92, 60, 8, wallpaper_top(i));
            gfx_vgradient(tx, yy + 30, 92, 30, wallpaper_top(i), wallpaper_bot(i));
            gfx_rrect_aa(tx, yy, 92, 60, 8, C_WHITE, 18);
            gfx_text(tx, yy + 68, wallpaper_name(i), C_TEXT_DIM, 1);
        }
        yy += 100;
        gfx_text(cx, yy, "墙纸实时重绘，毛玻璃表面", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "会对它做实时模糊。", C_TEXT_FAINT, 1);
    } else if (set_pane == 2) {              /* display */
        gfx_text(cx, yy, "亮度", C_TEXT_DIM, 1);
        yy += 22;
        app_slider_draw(cx, yy, cw - 20, gset.brightness);
        yy += 36;
        char b[32];
        u32_to_str((uint32_t)gset.brightness, b);
        strcat(b, " %");
        gfx_text(cx, yy, b, C_TEXT_FAINT, 1);
        yy += 30;
        app_kv(cx, yy, cw - 20, "分辨率", "1024 x 768");
        yy += 22;
        app_kv(cx, yy, cw - 20, "色深", "32 bit");
        yy += 22;
        app_kv(cx, yy, cw - 20, "刷新率", "60 Hz (vbe)");
        yy += 26;
        gfx_text(cx, yy, "亮度是对合成画面的真实叠加。", C_TEXT_FAINT, 1);
    } else if (set_pane == 3) {              /* sound */
        gfx_text(cx, yy, "输出", C_TEXT_DIM, 1);
        yy += 22;
        gfx_text(cx, yy, "内置扬声器（未检测到）", C_TEXT, 1);
        yy += 26;
        gfx_text(cx, yy, "输入", C_TEXT_DIM, 1);
        yy += 22;
        gfx_text(cx, yy, "无输入设备", C_TEXT, 1);
        yy += 30;
        gfx_text(cx, yy, "此版本没有音频驱动，混音器", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "面板仅为占位。", C_TEXT_FAINT, 1);
    } else if (set_pane == 4) {              /* network */
        gfx_text(cx, yy, "无线网络", C_TEXT_DIM, 1);
        yy += 22;
        gfx_text(cx, yy, "未检测到网卡", C_TEXT, 1);
        yy += 26;
        app_kv(cx, yy, cw - 20, "以太网", "未检测到");
        yy += 22;
        app_kv(cx, yy, cw - 20, "IP 地址", "-");
        yy += 22;
        app_kv(cx, yy, cw - 20, "主机名", "omerata");
        yy += 28;
        gfx_text(cx, yy, "PCI 扫描在本次 QEMU 配置中", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "没有发现网络控制器。", C_TEXT_FAINT, 1);
    } else if (set_pane == 5) {              /* storage */
        const fs_info_t *fi = fs_info();
        char b[40];
        gfx_text(cx, yy, "OMERATA", C_TEXT, 1);
        gfx_text(cx, yy + 20, "ext4，卷已读写挂载", C_TEXT_DIM, 1);
        yy += 48;
        int used = (int)(fi->blocks - fi->free_blocks);
        int pct = (int)((uint32_t)used * 100u / (fi->blocks ? fi->blocks : 1));
        app_slider_draw(cx, yy, cw - 20, pct);
        yy += 30;
        u32_to_str((uint32_t)used, b);
        strcat(b, " blocks used of ");
        char b2[16];
        u32_to_str(fi->blocks, b2);
        strcat(b, b2);
        gfx_text(cx, yy, b, C_TEXT_DIM, 1);
        yy += 26;
        u32_to_str(fi->free_inodes, b);
        strcat(b, " inodes free of ");
        u32_to_str(fi->inodes, b2);
        strcat(b, b2);
        gfx_text(cx, yy, b, C_TEXT_DIM, 1);
        yy += 30;
        gfx_text(cx, yy, "每次写入都经由 ATA PIO 直达磁盘，", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "没有页缓存。", C_TEXT_FAINT, 1);
    } else if (set_pane == 6) {              /* date & time */
        int hh, mm, ss;
        time_now(&hh, &mm, &ss);
        char t[16];
        fmt2s(t, hh); t[2] = ':'; fmt2s(t + 3, mm); t[5] = ':'; fmt2s(t + 6, ss); t[8] = 0;
        gfx_text_large(cx, yy, t, C_TEXT);
        yy += 52;
        gfx_text(cx, yy, "24 小时制", C_TEXT_DIM, 1);
        app_switch_draw(cx + cw - 60, yy - 4, gset.clock24);
        yy += 40;
        gfx_text(cx, yy, "时区", C_TEXT_DIM, 1);
        {
            char tzb[16];
            tz_label(gset.tz_min, tzb);
            gfx_text(cx + cw - 20 - gfx_text_width(tzb, 1), yy, tzb, C_TEXT, 1);
        }
        yy += 40;
        int d, mo, yv;
        date_now(&d, &mo, &yv);
        char dt[24];
        u32_to_str((uint32_t)yv, dt);
        strcat(dt, "-");
        char b[8];
        fmt2s(b, mo); strcat(dt, b); strcat(dt, "-");
        fmt2s(b, d); strcat(dt, b);
        app_kv(cx, yy, cw - 20, "今天", dt);
        yy += 24;
        gfx_text(cx, yy, "CMOS 按 UTC 读取，显示时加上时区偏移。", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "跨日、跨月、跨年会自动进位。", C_TEXT_FAINT, 1);
    } else if (set_pane == 8) {
        if (y >= cy - 4 && y < cy + 20 && x > SIDEBAR_W + 18 + cw - 70) {
            gset.lock_on = !gset.lock_on; set_store();
            strcpy(set_msg, gset.lock_on ? "login at startup enabled" : "login at startup off");
            return;
        }
        if (y >= cy + 38 && y < cy + 64 && x > SIDEBAR_W + 18 + cw - 96) {
            if (gset.autolock_min == 0) gset.autolock_min = 5;
            else if (gset.autolock_min == 5) gset.autolock_min = 15;
            else if (gset.autolock_min == 15) gset.autolock_min = 30;
            else gset.autolock_min = 0;
            set_store(); return;
        }
        if (y >= cy + 86 && y < cy + 116 && x >= SIDEBAR_W + 18 && x < SIDEBAR_W + 138) {
            lock_show(); strcpy(set_msg, "locking now");
        }
    } else if (set_pane == 9) {
        if (y >= cy - 4 && y < cy + 20 && x > SIDEBAR_W + 18 + cw - 70) {
            gset.install_on = !gset.install_on; set_store();
            strcpy(set_msg, gset.install_on ? "installer enabled" : "installer disabled");
            return;
        }
        if (y >= cy + 138 && y < cy + 168) {
            if (x >= SIDEBAR_W + 18 && x < SIDEBAR_W + 188) app_launch("appinstaller");
            else if (x >= SIDEBAR_W + 200 && x < SIDEBAR_W + 350) app_launch("dev");
        }
    } else if (set_pane == 7) {              /* notifications */
        gfx_text(cx, yy, "允许通知横幅", C_TEXT_DIM, 1);
        app_switch_draw(cx + cw - 60, yy - 4, gset.notif_on);
        yy += 44;
        app_kv(cx, yy, cw - 20, "横幅动画", "弹簧滑入 + 回弹"); yy += 22;
        app_kv(cx, yy, cw - 20, "背景", "实时高斯模糊"); yy += 22;
        app_kv(cx, yy, cw - 20, "队列", "4 条横幅 / 14 条历史"); yy += 34;
        app_button(cx, yy, 190, 30, "发送测试通知", 1);
        yy += 46;
        gfx_text(cx, yy, "应用调用 appapi.notify_post(标题, 正文, 图标)。", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "可在此静音横幅，历史仍会保留。", C_TEXT_FAINT, 1);
    } else if (set_pane == 8) {              /* users & lock */
        gfx_text(cx, yy, "启动时要求密码", C_TEXT_DIM, 1);
        app_switch_draw(cx + cw - 60, yy - 4, gset.lock_on); yy += 40;
        gfx_text(cx, yy, "闲置后自动锁定", C_TEXT_DIM, 1);
        char al[16];
        if (!gset.autolock_min) strcpy(al, "关闭");
        else { if (gset.autolock_min < 10) { al[0] = (char)('0' + gset.autolock_min); al[1] = ' '; al[2] = 'm'; al[3] = 0; } else { al[0] = (char)('0' + gset.autolock_min / 10); al[1] = (char)('0' + gset.autolock_min % 10); al[2] = ' '; al[3] = 'm'; al[4] = 0; } }
        app_button(cx + cw - 90, yy - 6, 72, 26, al, 0); yy += 44;
        app_button(cx, yy, 120, 30, "立即锁定", 1); yy += 48;
        app_kv(cx, yy, cw - 20, "账户", gset.acct_user); yy += 22;
        app_kv(cx, yy, cw - 20, "密码", "本地，存于 ext4"); yy += 22;
        app_kv(cx, yy, cw - 20, "登录", "模糊锁屏 + 本地账户"); yy += 30;
        gfx_text(cx, yy, "默认账户为 omerata / omerata。", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "锁屏使用实时高斯模糊与抗锯齿文字。", C_TEXT_FAINT, 1);
    } else if (set_pane == 9) {              /* apps & installer */
        gfx_text(cx, yy, "允许应用安装器安装软件包", C_TEXT_DIM, 1);
        app_switch_draw(cx + cw - 60, yy - 4, gset.install_on); yy += 40;
        app_kv(cx, yy, cw - 20, "安装策略", "仅安装器，/bin 写入锁定"); yy += 22;
        app_kv(cx, yy, cw - 20, "发布路径", "/bin/<id>.app"); yy += 22;
        app_kv(cx, yy, cw - 20, "应用 API", "install_request() → 应用安装器"); yy += 22;
        app_kv(cx, yy, cw - 20, "制作", "Omerata Dev 将 .copk 写入 ~/Apps"); yy += 34;
        app_button(cx, yy, 170, 30, "打开应用安装器", 1);
        app_button(cx + 182, yy, 150, 30, "打开开发工具", 0);
        yy += 42;
        gfx_text(cx, yy, gset.install_on ? "安装器已启用。" : "安装器已被此开关禁用。",
                 gset.install_on ? RGB(40, 140, 80) : RGB(190, 60, 60), 1);
    } else if (set_pane == 11) {              /* power */
        app_button(cx, yy, 128, 34, "睡眠", 0);
        app_button(cx + 140, yy, 128, 34, "重新启动", 0);
        app_button(cx + 280, yy, 132, 34, "关机", 1);
        yy += 48;
        gfx_text(cx, yy, "按键：1 睡眠   2 重启   3 关机", C_TEXT_FAINT, 1);
        yy += 30;
        char b[32];
        u32_to_str(timer_uptime_s(), b);
        strcat(b, " s");
        app_kv(cx, yy, cw - 20, "运行时长", b); yy += 22;
        u32_to_str(heap_used_bytes() / 1024u, b);
        strcat(b, " KiB");
        app_kv(cx, yy, cw - 20, "内核堆", b); yy += 22;
        u32_to_str(heap_capacity_bytes() / 1024u, b);
        strcat(b, " KiB");
        app_kv(cx, yy, cw - 20, "堆上限", b); yy += 22;
        app_kv(cx, yy, cw - 20, "ACPI S5", "port 0x604 / 0xb004 / 0x4004"); yy += 30;
        gfx_text(cx, yy, "睡眠会熄屏并停转 CPU，任意按键", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "可唤醒。关机会发出真正的 ACPI S5。", C_TEXT_FAINT, 1);
    } else if (set_pane == 12) {              /* shortcuts */
        gfx_text(cx, yy, "合成器快捷键", C_TEXT_DIM, 1);
        yy += 24;
        static const char *ks[] = {
            "Cmd Space", "Cmd L", "Cmd Tab", "Cmd C / Cmd V", "Cmd S",
            "Cmd Shift V", "Cmd Shift 3", "Cmd Shift 4"
        };
        static const char *ws[] = {
            "聚焦搜索：应用、文件、文件夹",
            "启动台：全屏应用网格",
            "在已打开窗口间循环",
            "复制 / 粘贴（文本编辑）",
            "保存当前文档",
            "剪贴板历史选择器",
            "截图：拖选区域",
            "截图：当前焦点窗口"
        };
        for (int i = 0; i < 8; i++) {
            gfx_text(cx, yy + i * 26, ks[i], C_ACCENT, 1);
            gfx_text(cx + 112, yy + i * 26, ws[i], C_TEXT, 1);
        }
        yy += 8 * 26 + 12;
        gfx_text(cx, yy, "快捷键在应用之前由合成器处理，", C_TEXT_FAINT, 1);
        gfx_text(cx, yy + 18, "终端聚焦时同样有效。", C_TEXT_FAINT, 1);
        yy += 44;
        gfx_text(cx, yy, "本面板：↑↓ 可从任意处切换面板。", C_TEXT_FAINT, 1);
    } else if (set_pane == 10) {              /* about */
        icon_draw(ICON_LOGO, cx, yy, 48);
        gfx_text_aa(cx + 60, yy + 4, "Omerata", C_TEXT);
        gfx_text(cx + 62, yy + 44, "预览构建流程", C_TEXT_DIM, 1);
        yy += 68;
        extern volatile uint32_t g_lm_active;
        app_kv(cx, yy, cw - 20, "内核",
               (g_lm_active & 1) ? "x86_64 LM" : "C / i386");
        yy += 22;
        app_kv(cx, yy, cw - 20, "引导", "stage1 → stage2 → 内核"); yy += 22;
        app_kv(cx, yy, cw - 20, "显示", "1024 x 768 x 32"); yy += 22;
        app_kv(cx, yy, cw - 20, "文件系统", "ext4，读写"); yy += 22;
        app_kv(cx, yy, cw - 20, "应用", "已内置 8 个"); yy += 26;
        gfx_text(cx, yy, "从零实现：NASM、C、VBE、PS/2、ATA、ext4。", C_TEXT_FAINT, 1);
    }

    if (set_msg[0])
        gfx_text(cx, y + h - 22, set_msg, C_TEXT_FAINT, 1);
}

/* helpers used above but declared later would be cleaner; they live here */
uint32_t accents_runtime(int i)
{
    static const uint32_t a[6] = { 0x0A84FF, 0xBF5AF2, 0xFF375F, 0xFF9F0A, 0x30D158, 0x8E8E93 };
    return (i >= 0 && i < 6) ? a[i] : a[0];
}

uint32_t wallpaper_top(int i)
{
    static const uint32_t a[4] = { 0x08142E, 0x22082C, 0x0A0C10, 0x041C20 };
    return (i >= 0 && i < 4) ? a[i] : a[0];
}

uint32_t wallpaper_bot(int i)
{
    static const uint32_t a[4] = { 0x1C5298, 0x842060, 0x2A2E38, 0x0A5C60 };
    return (i >= 0 && i < 4) ? a[i] : a[0];
}

void fmt2s(char *out, int v)
{
    out[0] = (char)('0' + (v / 10) % 10);
    out[1] = (char)('0' + v % 10);
    out[2] = 0;
}

static void tz_label(int minutes, char *out)
{
    int a = minutes < 0 ? -minutes : minutes;
    int h = a / 60, m = a % 60;
    out[0] = 'U'; out[1] = 'T'; out[2] = 'C';
    out[3] = minutes < 0 ? '-' : '+';
    out[4] = (char)('0' + (h / 10) % 10);
    out[5] = (char)('0' + h % 10);
    out[6] = ':';
    out[7] = (char)('0' + (m / 10) % 10);
    out[8] = (char)('0' + m % 10);
    out[9] = 0;
}

static void tz_step(void)
{
    static const int z[13] = {
        -720, -480, -300, -240, 0, 60, 120, 330,
        480, 540, 570, 600, 720
    };
    int i = -1;
    for (int k = 0; k < 13; k++) if (z[k] == gset.tz_min) { i = k; break; }
    gset.tz_min = (i < 0) ? 480 : z[(i + 1) % 13];
    timer_set_timezone(gset.tz_min);
    set_store();
}

static void settings_click(int x, int y)
{
    if (x < SIDEBAR_W) {
        int row = (set_h - 16) / 13;
        if (row > 34) row = 34;
        if (row < 24) row = 24;
        int idx = (y - 8) / row;
        if (idx >= 0 && idx < 13) { set_pane = idx; set_msg[0] = 0; }
        return;
    }
    int cx = SIDEBAR_W + 18;
    int cw = set_w - SIDEBAR_W - 30;
    int cy = 6 + 38;
    (void)cx;

    if (set_pane == 11) {                    /* power: three buttons */
        if (y >= cy + 38 && y < cy + 72) {
            if (x >= SIDEBAR_W + 18 && x < SIDEBAR_W + 146) { power_sleep_request(); strcpy(set_msg, "sleeping, press any key"); }
            else if (x >= SIDEBAR_W + 158 && x < SIDEBAR_W + 286) { power_reboot(); }
            else if (x >= SIDEBAR_W + 298 && x < SIDEBAR_W + 430) { power_off(); }
        }
        return;
    }
    if (set_pane == 12) return;              /* shortcuts pane is read only */

    if (set_pane == 0) {
        if (y >= cy + 22 && y < cy + 56) {
            int i = (x - (SIDEBAR_W + 18)) / 40;
            if (i >= 0 && i < 6) {
                gset.accent = i;
                set_store();
                icons_init();
                gui_invalidate();
                strcpy(set_msg, "accent updated");
            }
            return;
        }
        if (y >= cy + 78 && y < cy + 100) {
            int v = (x - (SIDEBAR_W + 18)) * 100 / (cw - 20);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            gset.transparency = v;
            set_store();
            return;
        }
        if (y >= cy + 134 && y < cy + 162) {
            int i = (x - (SIDEBAR_W + 18)) / 80;
            if (i >= 0 && i < 3) { gset.dock_size = i; set_store(); }
        }
    } else if (set_pane == 1) {
        if (y >= cy + 22 && y < cy + 82) {
            int i = (x - (SIDEBAR_W + 18)) / 118;
            if (i >= 0 && i < 4) {
                gset.wallpaper = i;
                set_store();
                gui_rebuild_bg();
            }
        }
    } else if (set_pane == 2) {
        if (y >= cy + 22 && y < cy + 40) {
            int v = (x - (SIDEBAR_W + 18)) * 100 / (cw - 20);
            if (v < 30) v = 30;
            if (v > 100) v = 100;
            gset.brightness = v;
            set_store();
        }
    } else if (set_pane == 6) {
        if (y >= cy + 86 && y < cy + 110 && x > SIDEBAR_W + 18 + cw - 80) {
            gset.clock24 = !gset.clock24;
            set_store();
            return;
        }
        if (y >= cy + 122 && y < cy + 148 && x > SIDEBAR_W + 18 + cw - 120) {
            tz_step();
            return;
        }
    } else if (set_pane == 8) {
        if (y >= cy - 4 && y < cy + 20 && x > SIDEBAR_W + 18 + cw - 70) {
            gset.lock_on = !gset.lock_on; set_store();
            strcpy(set_msg, gset.lock_on ? "login at startup enabled" : "login at startup off");
            return;
        }
        if (y >= cy + 38 && y < cy + 64 && x > SIDEBAR_W + 18 + cw - 96) {
            if (gset.autolock_min == 0) gset.autolock_min = 5;
            else if (gset.autolock_min == 5) gset.autolock_min = 15;
            else if (gset.autolock_min == 15) gset.autolock_min = 30;
            else gset.autolock_min = 0;
            set_store(); return;
        }
        if (y >= cy + 86 && y < cy + 116 && x >= SIDEBAR_W + 18 && x < SIDEBAR_W + 138) {
            lock_show(); strcpy(set_msg, "locking now");
        }
    } else if (set_pane == 9) {
        if (y >= cy - 4 && y < cy + 20 && x > SIDEBAR_W + 18 + cw - 70) {
            gset.install_on = !gset.install_on; set_store();
            strcpy(set_msg, gset.install_on ? "installer enabled" : "installer disabled");
            return;
        }
        if (y >= cy + 138 && y < cy + 168) {
            if (x >= SIDEBAR_W + 18 && x < SIDEBAR_W + 188) app_launch("appinstaller");
            else if (x >= SIDEBAR_W + 200 && x < SIDEBAR_W + 350) app_launch("dev");
        }
    } else if (set_pane == 7) {
        if (y >= cy - 4 && y < cy + 20 && x > SIDEBAR_W + 18 + cw - 70) {
            gset.notif_on = !gset.notif_on;
            set_store();
            strcpy(set_msg, gset.notif_on ? "banners enabled" : "banners muted");
            return;
        }
        if (y >= cy + 144 && y < cy + 174 && x >= SIDEBAR_W + 18 &&
            x < SIDEBAR_W + 18 + 190) {
            notify_post("System Settings", "This is a test notification with live blur.", ICON_BELL);
            strcpy(set_msg, "notification posted");
        }
    }
}

static void settings_key(char c)
{
    /* whole pane: Up/Down walk the sidebar, so settings is usable from the
       keyboard alone. Digits and letters act on the active pane. */
    if (c == (char)0x81) { if (set_pane > 0) set_pane--; set_msg[0] = 0; gui_invalidate(); return; }
    if (c == (char)0x82) { if (set_pane < 12) set_pane++; set_msg[0] = 0; gui_invalidate(); return; }
    if (set_pane == 11) {
        if (c == '1') { power_sleep_request(); strcpy(set_msg, "sleeping, press any key"); }
        else if (c == '2') power_reboot();
        else if (c == '3') power_off();
        return;
    }
    if (set_pane == 0 && c >= '1' && c <= '6') {
        gset.accent = c - '1'; set_store(); icons_init();
        strcpy(set_msg, "accent updated");
        return;
    }
    if (set_pane == 6 && c == 't') {
        gset.clock24 = !gset.clock24; set_store();
        strcpy(set_msg, gset.clock24 ? "24 小时制" : "12-hour clock");
        return;
    }
    if (set_pane == 6 && (c == 'z' || c == 'Z')) {
        tz_step();
        strcpy(set_msg, "时区已更新");
        return;
    }
    if (set_pane == 1 && c >= '1' && c <= '4') {
        gset.wallpaper = c - '1'; set_store();
        strcpy(set_msg, "wallpaper updated");
        return;
    }
}

const app_t app_settings = {
    "settings", "系统设置", "S", ICON_SETTINGS, "设置", 700, 520, 170, 90,
    set_app_init, settings_draw, settings_key, settings_click, 0, 0, 0
};

/* -------------------------------------------------------------- calculator */
static char calc_disp[20] = "0";
static int calc_acc, calc_val, calc_op;   /* op: 0 none, 1 +, 2 -, 3 *, 4 / */
static int calc_typing, calc_err;

static void calc_reset(void)
{
    strcpy(calc_disp, "0");
    calc_acc = 0;
    calc_val = 0;
    calc_op = 0;
    calc_typing = 0;
    calc_err = 0;
}

static void calc_show(int v)
{
    char b[20];
    int neg = v < 0;
    unsigned int a = neg ? (unsigned int)(-v) : (unsigned int)v;
    int n = 0;
    char tmp[16];
    if (!a) tmp[n++] = '0';
    while (a) { tmp[n++] = (char)('0' + a % 10); a /= 10; }
    int p = 0;
    if (neg) b[p++] = '-';
    while (n) b[p++] = tmp[--n];
    b[p] = 0;
    strcpy(calc_disp, b);
}

static void calc_init(void) { calc_reset(); }

static void calc_key(char c);

static void calc_press(char k)
{
    calc_key(k);
}

static int calc_btn(int x, int y, int w, int h, const char *label, uint32_t fill, uint32_t text)
{
    gfx_rrect(x, y, w, h, 10, fill);
    gfx_rrect_aa(x, y, w, h, 10, RGB(255, 255, 255), 14);
    int tw = 8 * (int)strlen(label);
    gfx_text(x + (w - tw) / 2, y + (h - 16) / 2, label, text, 1);
    return 0;
}

static void calc_draw(int x, int y, int w, int h)
{
    gfx_rrect(x, y, w, h, 12, RGB(28, 29, 33));
    int dw = w - 24;
    gfx_rrect(x + 12, y + 10, dw, 74, 10, RGB(14, 15, 18));
    int tw = 8 * (int)strlen(calc_disp) * 2;
    if (tw > dw - 20) tw = dw - 20;
    gfx_text(x + 24 + (dw - 16 - tw), y + 40, calc_disp, RGB(245, 247, 250), 2);

    int pad = 10;
    int bw = (w - 2 * pad - 3 * 8) / 4;
    int bh = 52;
    int by = y + 96;
    uint32_t num = RGB(58, 60, 66), fn = RGB(78, 80, 88), orange = RGB(255, 159, 10);
    static const char *labels[20] = {
        "C", "+/-", "%", "/",
        "7", "8", "9", "*",
        "4", "5", "6", "-",
        "1", "2", "3", "+",
        "0", ".", "=", ""
    };
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 4; c++) {
            int i = r * 4 + c;
            if (i == 19) continue;
            int bx = x + pad + c * (bw + 8);
            int byy = by + r * (bh + 8);
            int is_op = (c == 3) || (r == 0 && c < 3);
            if (i == 16) { bx = x + pad; }
            if (i == 16) { calc_btn(bx, byy, bw * 2 + 8, bh, labels[i], num, C_WHITE); c++; continue; }
            calc_btn(bx, byy, bw, bh, labels[i],
                     c == 3 ? orange : (is_op ? fn : num),
                     c == 3 ? C_WHITE : C_WHITE);
        }
    }
}

static void calc_key(char c)
{
    if (calc_err && c != 'c' && c != 'C') calc_reset();
    if (c >= '0' && c <= '9') {
        if (!calc_typing) { calc_val = 0; calc_typing = 1; }
        if (calc_val < 100000000) calc_val = calc_val * 10 + (c - '0');
        calc_show(calc_val);
        return;
    }
    if (c == '+') { calc_op = 1; calc_acc = calc_val; calc_typing = 0; return; }
    if (c == '-') { calc_op = 2; calc_acc = calc_val; calc_typing = 0; return; }
    if (c == '*') { calc_op = 3; calc_acc = calc_val; calc_typing = 0; return; }
    if (c == '/') { calc_op = 4; calc_acc = calc_val; calc_typing = 0; return; }
    if (c == '\n' || c == '=') {
        int r = calc_val;
        if (calc_op == 1) r = calc_acc + calc_val;
        else if (calc_op == 2) r = calc_acc - calc_val;
        else if (calc_op == 3) r = calc_acc * calc_val;
        else if (calc_op == 4) {
            if (!calc_val) { strcpy(calc_disp, "error"); calc_err = 1; return; }
            r = calc_acc / calc_val;
        }
        calc_show(r);
        calc_val = r;
        calc_acc = r;
        calc_op = 0;
        calc_typing = 0;
        return;
    }
    if (c == 'c' || c == 'C' || c == 27) { calc_reset(); return; }
    if (c == 8) {
        calc_val /= 10;
        calc_show(calc_val);
        calc_typing = 1;
    }
}

static void calc_click(int x, int y)
{
    int w = 300, pad = 10;
    int bw = (w - 2 * pad - 3 * 8) / 4;
    int bh = 52;
    int by = 96;
    if (y < by) return;
    int r = (y - by) / (bh + 8);
    int c = (x - pad) / (bw + 8);
    if (r < 0 || r > 4) return;
    static const char *keys[20] = {
        "C", "+/-", "%", "/",
        "7", "8", "9", "*",
        "4", "5", "6", "-",
        "1", "2", "3", "+",
        "0", ".", "=", ""
    };
    if (r == 4 && c == 0) { calc_press('0'); return; }
    int i = r * 4 + c;
    if (i > 18) return;
    const char *k = keys[i];
    if (k[0] >= '0' && k[0] <= '9' && !k[1]) { calc_press(k[0]); return; }
    if (!strcmp(k, "C")) { calc_reset(); return; }
    if (!strcmp(k, "+/-")) { calc_val = -calc_val; calc_show(calc_val); return; }
    if (!strcmp(k, "%")) { calc_val /= 100; calc_show(calc_val); return; }
    if (!strcmp(k, "=")) { calc_press('\n'); return; }
    if (!strcmp(k, ".")) { return; }         /* integer maths in this build */
    calc_press(k[0]);
}

const app_t app_calc = {
    "calc", "计算器", "C", ICON_CALC, "计算器", 300, 420, 690, 210,
    calc_init, calc_draw, calc_key, calc_click, 0, 0, 0
};

/* ------------------------------------------------------------------- notes */
#define NOTE_MAX 2600
static char note_list[12][40];
static int note_n, note_sel = -1;
static char note_text[NOTE_MAX];
static int note_len, note_cur, note_dirty;
static char note_msg[32];
static int note_load_flag = 1;

static void note_path(char *out, int i)
{
    strcpy(out, "/home/user/Notes/");
    strcat(out, note_list[i]);
}

static void notes_scan(void)
{
    fs_dirent_t ents[32];
    int n = 0;
    note_n = 0;
    if (!fs_listdir("/home/user/Notes", ents, 32, &n)) {
        for (int i = 0; i < n && note_n < 12; i++) {
            if (ents[i].type != FS_TYPE_FILE) continue;
            if (ents[i].name[0] == '.') continue;
            strcpy(note_list[note_n++], ents[i].name);
        }
    }
    note_load_flag = 0;
}

static void notes_open(int i)
{
    char p[80];
    uint32_t sz = 0;
    if (i < 0 || i >= note_n) return;
    note_path(p, i);
    note_sel = i;
    note_len = 0;
    note_cur = 0;
    note_dirty = 0;
    if (fs_readfile(p, note_text, NOTE_MAX - 1, &sz) == 0) note_len = (int)sz;
    note_text[note_len] = 0;
    strcpy(note_msg, "opened");
}

static void notes_new(void)
{
    char p[80], name[24];
    for (int i = 1; i < 99; i++) {
        strcpy(name, "note");
        char b[4];
        b[0] = (char)('0' + i / 10 % 10);
        b[1] = (char)('0' + i % 10);
        b[2] = 0;
        if (i < 10) { name[4] = (char)('0' + i); name[5] = 0; }
        else { name[4] = b[0]; name[5] = b[1]; name[6] = 0; }
        strcat(name, ".txt");
        strcpy(p, "/home/user/Notes/");
        strcat(p, name);
        fs_node_t nd;
        if (fs_stat(p, &nd)) {
            fs_writefile(p, "", 0);
            notes_scan();
            for (int k = 0; k < note_n; k++)
                if (!strcmp(note_list[k], name)) notes_open(k);
            return;
        }
    }
}

static void notes_save(void)
{
    char p[80];
    if (note_sel < 0) return;
    note_path(p, note_sel);
    if (fs_writefile(p, note_text, (uint32_t)note_len) == 0) {
        note_dirty = 0;
        strcpy(note_msg, "saved to ext4");
    } else {
        strcpy(note_msg, "save failed");
    }
}

static void notes_init(void)
{
    notes_scan();
    if (note_n && note_sel < 0) notes_open(0);
}

static void notes_draw(int x, int y, int w, int h)
{
    if (note_load_flag) notes_scan();

    /* list */
    int lw = 168;
    gfx_rrect(x, y, lw, h, 10, RGB(244, 246, 250));
    gfx_text(x + 12, y + 8, "备忘录", C_ACCENT, 1);
    for (int i = 0; i < note_n && i < 10; i++) {
        int ry = y + 30 + i * 26;
        if (i == note_sel) gfx_rrect_aa(x + 6, ry - 3, lw - 12, 24, 6, C_ACCENT, 255);
        gfx_text(x + 14, ry + 3, note_list[i], i == note_sel ? C_WHITE : C_TEXT, 1);
    }
    if (!note_n) gfx_text(x + 12, y + 36, "还没有备忘录", C_TEXT_FAINT, 1);

    int cw = w - lw - 16;
    int cx = x + lw + 12;
    gfx_text(cx, y + 8, note_sel >= 0 ? note_list[note_sel] : "未命名",
             C_TEXT, 1);
    if (note_dirty) gfx_text(cx + cw - 52, y + 8, "已修改", RGB(255, 149, 0), 1);
    else gfx_text(cx + cw - 44, y + 8, "已保存", RGB(47, 179, 68), 1);
    gfx_hline(cx, y + 26, cw, RGB(232, 235, 242));

    int tx = cx, ty = y + 34, tw2 = cw, th = h - 70;
    int cols = (tw2 - 6) / 8;
    int rows = th / 18;
    if (cols < 4) cols = 4;
    if (rows < 1) rows = 1;
    gfx_set_clip(tx, ty, tw2, th);
    int row = 0, col = 0, caret_x = tx, caret_y = ty;
    for (int i = 0; i <= note_len; i++) {
        if (i == note_cur) { caret_x = tx + col * 8; caret_y = ty + row * 18; }
        if (i == note_len) break;
        char ch = note_text[i];
        if (ch == '\n' || col >= cols) { row++; col = 0; if (ch == '\n') continue; }
        if (row >= rows) break;
        if (ch >= 32) gfx_char(tx + col * 8, ty + row * 18, ch, C_TEXT);
        col++;
    }
    if (row < rows) gfx_fill(caret_x, caret_y, 2, 16, C_ACCENT);
    gfx_reset_clip();

    int by = y + h - 26;
    gfx_text(tx, by, "N 新建   Ctrl+S 保存   Enter 换行", C_TEXT_FAINT, 1);
    if (note_msg[0]) gfx_text(cx + cw - 8 * (int)strlen(note_msg), by, note_msg, C_TEXT_FAINT, 1);
}

static void notes_key(char c)
{
    if (c == 0x13) { notes_save(); return; }
    if (c == 'N' || c == 'n') { notes_new(); return; }
    if (c == '\b') {
        if (note_cur > 0) {
            for (int i = note_cur; i < note_len; i++) note_text[i - 1] = note_text[i];
            note_len--; note_cur--; note_dirty = 1;
        }
        return;
    }
    if (c == '\n') {
        if (note_len < NOTE_MAX - 1) {
            for (int i = note_len; i > note_cur; i--) note_text[i] = note_text[i - 1];
            note_text[note_cur] = '\n';
            note_len++; note_cur++; note_dirty = 1;
        }
        return;
    }
    if (c == 0x83) { if (note_cur > 0) note_cur--; return; }
    if (c == 0x84) { if (note_cur < note_len) note_cur++; return; }
    if (c >= 32 && c <= 126) {
        if (note_len >= NOTE_MAX - 1) return;
        for (int i = note_len; i > note_cur; i--) note_text[i] = note_text[i - 1];
        note_text[note_cur] = c;
        note_len++; note_cur++; note_dirty = 1;
    }
}

static void notes_click(int x, int y)
{
    if (x < 168) {
        int idx = (y - 30 + 3) / 26;
        if (idx >= 0 && idx < note_n) notes_open(idx);
        return;
    }
    int tx = 180, tw2 = 420;
    int cols = (tw2 - 6) / 8;
    int row = (y - 34) / 18;
    int col = (x - tx) / 8;
    if (row < 0) row = 0;
    if (col < 0) col = 0;
    if (col > cols) col = cols;
    int pos = 0, r = 0, cc = 0;
    for (pos = 0; pos < note_len; pos++) {
        if (r >= row && cc >= col) break;
        if (note_text[pos] == '\n') { r++; cc = 0; if (r > row) break; }
        else { cc++; if (cc > cols) { r++; cc = 0; } }
    }
    note_cur = pos;
}

const app_t app_notes = {
    "notes", "备忘录", "N", ICON_NOTES, "备忘录", 620, 460, 96, 140,
    notes_init, notes_draw, notes_key, notes_click, 0, 0, 0
};
