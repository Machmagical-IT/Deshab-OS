#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "app.h"
#include "icons.h"
#include "timer.h"
#include "smp.h"
#include "sched.h"
#include "settings.h"
#include "notify.h"
#include "gui.h"

static void fmt2c(char *o, int v)
{
    o[0] = (char)('0' + (v / 10) % 10);
    o[1] = (char)('0' + v % 10);
}

/* ------------------------------------------------------------------- clock */
static int sw_run, sw_ms;
static uint32_t sw_mark;

static void sw_advance(void)
{
    if (!sw_run) return;
    uint32_t now = timer_uptime_ms();
    sw_ms += (int)(now - sw_mark);
    sw_mark = now;
}

static void clock_init(void) { sw_run = 0; sw_ms = 0; }

static void clock_draw(int x, int y, int w, int h)
{
    (void)h;
    sw_advance();

    int hh, mm, ss;
    time_now(&hh, &mm, &ss);
    char big[12];
    fmt2c(big, hh); big[2] = ':';
    fmt2c(big + 3, mm); big[5] = ':';
    fmt2c(big + 6, ss); big[8] = 0;

    gfx_text(x, y, "时钟", C_ACCENT, 1);
    gfx_text(x + 96, y, sw_run ? "运行中" : "已停止", C_TEXT_FAINT, 1);
    gfx_hline(x, y + 18, w, RGB(232, 235, 242));

    int tw = gfx_text_width(big, 4);
    gfx_text(x + (w - tw) / 2, y + 44, big, RGB(20, 22, 30), 4);

    int d, mo, yr;
    date_now(&d, &mo, &yr);
    char line[32];
    fmt2c(line, d); line[2] = '/';
    fmt2c(line + 3, mo); line[5] = '/';
    line[6] = (char)('0' + (yr / 1000) % 10);
    line[7] = (char)('0' + (yr / 100) % 10);
    line[8] = (char)('0' + (yr / 10) % 10);
    line[9] = (char)('0' + yr % 10);
    line[10] = 0;
    gfx_text(x + (w - gfx_text_width(line, 2)) / 2, y + 108, line, C_TEXT_DIM, 2);

    gfx_hline(x, y + 150, w, RGB(236, 239, 245));
    gfx_text(x, y + 166, "秒表", C_TEXT_DIM, 1);

    char sw[16];
    int cs = (sw_ms / 10) % 100, sec = (sw_ms / 1000) % 60, mn = sw_ms / 60000;
    fmt2c(sw, mn); sw[2] = ':';
    fmt2c(sw + 3, sec); sw[5] = '.';
    fmt2c(sw + 6, cs); sw[8] = 0;
    gfx_text(x + 120, y + 160, sw, C_TEXT, 3);

    app_button(x + 24, y + 212, 120, 32, sw_run ? "停止" : "开始", 1);
    app_button(x + 156, y + 212, 120, 32, "重置", 0);
}

static void clock_click(int x, int y)
{
    (void)x;
    if (y >= 212 && y <= 244) {
        int bx = x;
        if (bx >= 24 && bx <= 144) {
            if (sw_run) { sw_advance(); sw_run = 0; }
            else { sw_mark = timer_uptime_ms(); sw_run = 1; }
        } else if (bx >= 156 && bx <= 276) {
            sw_run = 0; sw_ms = 0;
        }
    }
}

static void clock_key(char c) { (void)c; }

const app_t app_clock = {
    "clock", "时钟", "C", ICON_CLOCK, "时钟", 420, 300, 300, 150,
    clock_init, clock_draw, clock_key, clock_click, 0, 0, 0
};

/* ---------------------------------------------------------- activity view */
static uint32_t act_last_sw, act_last_ms, act_rate;

static void act_init(void) { act_last_sw = sched_total_switches(); act_last_ms = timer_uptime_ms(); }

static void act_draw(int x, int y, int w, int h)
{
    (void)h;
    uint32_t now = timer_uptime_ms();
    uint32_t sw = (uint32_t)sched_total_switches();
    if (now - act_last_ms >= 900) {
        act_rate = (sw - act_last_sw) * 1000 / (now - act_last_ms);
        act_last_sw = sw;
        act_last_ms = now;
    }

    gfx_text(x, y, "活动监视器", C_ACCENT, 1);
    gfx_hline(x, y + 18, w, RGB(232, 235, 242));

    int yy = y + 30;
    gfx_text(x, yy, "上下文切换 / 秒", C_TEXT_DIM, 1);
    gfx_text(x + 190, yy, "", C_TEXT, 1);
    char b[24];
    {
        int v = (int)act_rate, n = 0; char t[16];
        if (!v) t[n++] = '0';
        while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
        int i2 = 0; while (n) b[i2++] = t[--n];
        b[i2] = 0;
    }
    gfx_text(x + 210, yy, b, C_TEXT, 1);

    /* load bar: 0..4000 switches/s fills the track */
    int load = (int)(act_rate * 100 / 4000);
    if (load > 100) load = 100;
    gfx_rrect(x, yy + 20, w - 8, 12, 6, RGB(232, 236, 243));
    gfx_rrect(x, yy + 20, (w - 8) * load / 100, 12, 6, ui_accent);

    yy += 48;
    gfx_text(x, yy, "处理器", C_TEXT_DIM, 1);
    char cpu[24];
    int n = smp_cpu_count();
    int d = 0, t2 = n;
    if (!t2) cpu[d++] = '0';
    while (t2) { cpu[d++] = (char)('0' + t2 % 10); t2 /= 10; }
    cpu[d] = 0;
    gfx_text(x + 60, yy, cpu, C_TEXT, 1);
    gfx_text(x + 84, yy, "核心", C_TEXT_FAINT, 1);
    gfx_text(x + 150, yy, "应用处理器", C_TEXT_DIM, 1);
    gfx_text(x + 180, yy, "", C_TEXT, 1);
    {
        char ap[8]; int v = (int)smp_ap_online(), i2 = 0, nn = 0; char t3[8];
        if (!v) t3[nn++] = '0';
        while (v) { t3[nn++] = (char)('0' + v % 10); v /= 10; }
        while (nn) ap[i2++] = t3[--nn];
        ap[i2] = 0;
        gfx_text(x + 184, yy, ap, C_TEXT, 1);
    }
    yy += 20;
    gfx_text(x, yy, "核间中断应答", C_TEXT_DIM, 1);
    {
        char ip[12]; int v = (int)smp_ipi_count(), i2 = 0, nn = 0; char t4[12];
        if (!v) t4[nn++] = '0';
        while (v) { t4[nn++] = (char)('0' + v % 10); v /= 10; }
        while (nn) ip[i2++] = t4[--nn];
        ip[i2] = 0;
        gfx_text(x + 80, yy, ip, C_TEXT, 1);
    }

    yy += 26;
    gfx_hline(x, yy, w, RGB(232, 235, 242));
    yy += 8;
    gfx_text(x, yy, "任务", C_TEXT_DIM, 1);
    gfx_text(x + 300, yy, "状态", C_TEXT_FAINT, 1);
    gfx_text(x + 370, yy, "时钟节拍", C_TEXT_FAINT, 1);
    yy += 18;
    for (int i = 0; i < 10; i++) {
        const char *nm; int st; uint32_t tk, sl;
        if (!sched_task_snapshot(i, &nm, &st, &tk, &sl)) break;
        gfx_text(x + 6, yy, nm, st == 2 ? C_TEXT : C_TEXT_DIM, 1);
        const char *ss = st == 2 ? "运行中" : (st == 3 ? "zombie" : "ready");
        gfx_text(x + 300, yy, ss, st == 2 ? C_ACCENT : C_TEXT_FAINT, 1);
        char v[12]; int n2 = 0, t5 = (int)tk, k = 0;
        if (!t5) v[k++] = '0';
        while (t5) { v[k++] = (char)('0' + t5 % 10); t5 /= 10; }
        char vv[12]; while (k) vv[n2++] = v[--k]; vv[n2] = 0;
        gfx_text(x + 370, yy, vv, C_TEXT_DIM, 1);
        yy += 18;
    }
}

static void act_click(int x, int y) { (void)x; (void)y; }
static void act_key(char c) { (void)c; }

const app_t app_activity = {
    "activity", "活动监视器", "A", ICON_ACTIVITY, "监视器", 560, 430, 236, 118,
    act_init, act_draw, act_key, act_click, 0, 0, 0
};

/* ----------------------------------------------------------------- calendar */
static int cal_m, cal_y;

static int leap(int y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }

static int days_in(int m, int y)
{
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && leap(y)) return 29;
    return d[(m - 1 + 12) % 12];
}

/* 0 = Sunday, Sakamoto's method */
static int weekday(int y, int m, int d)
{
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

static void cal_init(void)
{
    int d, mo, y;
    date_now(&d, &mo, &y);
    cal_m = mo; cal_y = y;
}

static void cal_draw(int x, int y, int w, int h)
{
    (void)h;
    gfx_text(x, y, "日历", C_ACCENT, 1);
    gfx_hline(x, y + 18, w, RGB(232, 235, 242));

    gfx_text(x + 6, y + 30, "<", C_TEXT_DIM, 2);
    gfx_text(x + w - 24, y + 30, ">", C_TEXT_DIM, 2);

    static const char *mn[12] = { "January", "February", "March", "April", "May", "June",
                                  "July", "August", "September", "October", "November", "December" };
    char head[32];
    strcpy(head, mn[(cal_m - 1 + 12) % 12]);
    strcat(head, " ");
    char y4[8];
    y4[0] = (char)('0' + (cal_y / 1000) % 10);
    y4[1] = (char)('0' + (cal_y / 100) % 10);
    y4[2] = (char)('0' + (cal_y / 10) % 10);
    y4[3] = (char)('0' + cal_y % 10);
    y4[4] = 0;
    strcat(head, y4);
    gfx_text(x + (w - gfx_text_width(head, 2)) / 2, y + 30, head, C_TEXT, 2);

    static const char *wd[7] = { "S", "M", "T", "W", "T", "F", "S" };
    int cw = (w - 16) / 7;
    int gy = y + 74;
    for (int i = 0; i < 7; i++)
        gfx_text(x + 8 + i * cw + (cw - 8) / 2, gy, wd[i], C_TEXT_FAINT, 1);

    int first = weekday(cal_y, cal_m, 1);
    int dim = days_in(cal_m, cal_y);
    int d, mo, yy2;
    date_now(&d, &mo, &yy2);
    int today = (mo == cal_m && yy2 == cal_y) ? d : -1;

    for (int i = 0; i < 42; i++) {
        int day = i - first + 1;
        int cx = x + 8 + (i % 7) * cw;
        int cy = gy + 18 + (i / 7) * ((h - 110) / 6);
        int ch = (h - 110) / 6 - 4;
        if (day < 1 || day > dim) continue;
        if (day == today) {
            gfx_rrect_aa(cx, cy, cw - 4, ch, 8, ui_accent, 255);
            gfx_text(cx + (cw - 4 - 8 * (day > 9 ? 2 : 1)) / 2, cy + ch / 2 - 6,
                     day > 9 ? "" : "", C_WHITE, 1);
        } else {
            gfx_rrect(cx, cy, cw - 4, ch, 8, RGB(246, 248, 251));
        }
        char ds[4];
        if (day > 9) { ds[0] = (char)('0' + day / 10); ds[1] = (char)('0' + day % 10); ds[2] = 0; }
        else { ds[0] = (char)('0' + day); ds[1] = 0; }
        gfx_text(cx + (cw - 4 - 8 * (int)strlen(ds)) / 2, cy + ch / 2 - 6, ds,
                 day == today ? C_WHITE : C_TEXT, 1);
    }
}

static void cal_click(int x, int y)
{
    if (y >= 22 && y <= 52) {
        if (x < 30) { cal_m--; if (cal_m < 1) { cal_m = 12; cal_y--; } }
        else if (x > 400) { cal_m++; if (cal_m > 12) { cal_m = 1; cal_y++; } }
    }
}

static void cal_key(char c) { (void)c; }

const app_t app_calendar = {
    "calendar", "日历", "K", ICON_CALENDAR, "日历", 470, 430, 520, 120,
    cal_init, cal_draw, cal_key, cal_click, 0, 0, 0
};

/* ------------------------------------------------------------- minesweeper */
#define MW 9
#define MH 9
#define MMINE 10

static unsigned char ms_mine[MW * MH], ms_open[MW * MH], ms_flag[MW * MH];
static int ms_dead, ms_win, ms_flag_mode, ms_seed = 12345;

static unsigned ms_rand(void)
{
    ms_seed = ms_seed * 1103515245u + 12345u;
    return ms_seed >> 16;
}

static void ms_reset(void)
{
    for (int i = 0; i < MW * MH; i++) { ms_mine[i] = ms_open[i] = ms_flag[i] = 0; }
    ms_dead = ms_win = ms_flag_mode = 0;
    int placed = 0;
    while (placed < MMINE) {
        int p = (int)(ms_rand() % (MW * MH));
        if (ms_mine[p]) continue;
        ms_mine[p] = 1; placed++;
    }
}

static int ms_near(int i)
{
    int r = i / MW, c = i % MW, n = 0;
    for (int dr = -1; dr <= 1; dr++)
        for (int dc = -1; dc <= 1; dc++) {
            int rr = r + dr, cc = c + dc;
            if (!dr && !dc) continue;
            if (rr < 0 || rr >= MH || cc < 0 || cc >= MW) continue;
            if (ms_mine[rr * MW + cc]) n++;
        }
    return n;
}

static void ms_flood(int i)
{
    if (i < 0 || i >= MW * MH || ms_open[i] || ms_flag[i]) return;
    ms_open[i] = 1;
    if (ms_mine[i] || ms_near(i)) return;
    int r = i / MW, c = i % MW;
    for (int dr = -1; dr <= 1; dr++)
        for (int dc = -1; dc <= 1; dc++) {
            int rr = r + dr, cc = c + dc;
            if (rr < 0 || rr >= MH || cc < 0 || cc >= MW) continue;
            ms_flood(rr * MW + cc);
        }
}

static void ms_check(void)
{
    int open = 0;
    for (int i = 0; i < MW * MH; i++) if (ms_open[i]) open++;
    if (open == MW * MH - MMINE) ms_win = 1;
}

static void ms_init(void) { ms_reset(); }

static void ms_draw(int x, int y, int w, int h)
{
    (void)h;
    gfx_text(x, y, "扫雷", C_ACCENT, 1);
    gfx_text(x + 140, y, ms_flag_mode ? "标记模式 (F)" : "翻开模式 (F)", C_TEXT_FAINT, 1);
    gfx_hline(x, y + 18, w, RGB(232, 235, 242));

    int cell = 30, gx = x + 10, gy = y + 42;
    for (int i = 0; i < MW * MH; i++) {
        int r = i / MW, c = i % MW;
        int cx = gx + c * cell, cy = gy + r * cell;
        uint32_t bg = RGB(238, 241, 246);
        if (ms_open[i]) bg = ms_mine[i] ? RGB(255, 120, 110) : RGB(252, 253, 255);
        gfx_rrect(cx, cy, cell - 3, cell - 3, 6, bg);
        if (ms_open[i] && !ms_mine[i]) {
            int n = ms_near(i);
            if (n) {
                char s[2] = { (char)('0' + n), 0 };
                gfx_text(cx + 10, cy + 6, s, C_ACCENT, 1);
            }
        } else if (ms_open[i] && ms_mine[i]) {
            gfx_circle_aa(cx + 13, cy + 13, 5, RGB(40, 30, 20), 255);
        }
        if (ms_flag[i] && !ms_open[i])
            gfx_rrect(cx + 11, cy + 8, 6, 12, 2, RGB(255, 95, 87));
    }

    int by = gy + MH * cell + 10;
    app_button(x + 10, by, 120, 30, "新游戏", 1);
    if (ms_dead) gfx_text(x + 150, by + 8, "踩雷了 — 按新游戏", RGB(220, 60, 50), 1);
    else if (ms_win) gfx_text(x + 150, by + 8, "通关！", RGB(30, 170, 80), 1);
    else gfx_text(x + 150, by + 8, "点击格子翻开", C_TEXT_FAINT, 1);
}

static void ms_click(int x, int y)
{
    int by = 42 + MH * 30 + 10;
    if (y >= by && y <= by + 30 && x >= 10 && x <= 130) { ms_reset(); return; }
    if (ms_dead || ms_win) return;
    int c = (x - 10) / 30, r = (y - 42) / 30;
    if (c < 0 || c >= MW || r < 0 || r >= MH) return;
    int i = r * MW + c;
    if (ms_flag_mode) {
        if (!ms_open[i]) ms_flag[i] = !ms_flag[i];
        return;
    }
    if (ms_flag[i] || ms_open[i]) return;
    if (ms_mine[i]) { ms_open[i] = 1; ms_dead = 1; return; }
    ms_flood(i);
    ms_check();
}

static void ms_key(char c)
{
    if (c == 'f' || c == 'F') ms_flag_mode = !ms_flag_mode;
    if (c == 'n' || c == 'N') ms_reset();
}

const app_t app_mines = {
    "mines", "扫雷", "M", ICON_MINES, "扫雷", 320, 420, 700, 128,
    ms_init, ms_draw, ms_key, ms_click, 0, 0, 0
};

/* ------------------------------------------------------- notification centre */
static int nc_h;

static void nc_num(uint32_t v, char *out)
{
    char tmp[12]; int n = 0, i = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) out[i++] = tmp[--n];
    out[i] = 0;
}

static void nc_age(uint32_t ms, char *out)
{
    char n[12];
    if (ms < 60000) { strcpy(out, "now"); return; }
    if (ms < 3600000) {
        nc_num(ms / 60000, n);
        strcpy(out, n); strcat(out, "m ago");
    } else {
        nc_num(ms / 3600000, n);
        strcpy(out, n); strcat(out, "h ago");
    }
}

static void nc_init(void) { }

static void nc_draw(int x, int y, int w, int h)
{
    nc_h = h;
    gfx_text(x, y, "通知中心", C_ACCENT, 1);
    gfx_hline(x, y + 18, w, RGB(232, 235, 242));

    char head[64];
    nc_num((uint32_t)notify_count(), head);
    strcat(head, notify_count() == 1 ? " notification" : " notifications");
    gfx_text(x, y + 28, head, C_TEXT_DIM, 1);
    gfx_text(x + w - 150, y + 28, gset.notif_on ? "横幅开启" : "横幅已静音",
             gset.notif_on ? RGB(48, 160, 90) : C_TEXT_FAINT, 1);

    int yy = y + 54;
    if (!notify_count()) {
        icon_draw(ICON_BELL, x + w / 2 - 24, yy + 40, 48);
        gfx_text(x + w / 2 - 76, yy + 104, "暂无通知", C_TEXT_DIM, 1);
        gfx_text(x + w / 2 - 116, yy + 124, "应用可用 appapi.notify_post() 发布通知。", C_TEXT_FAINT, 1);
        yy += 210;
    }
    for (int i = 0; i < 5; i++) {
        const char *title, *body;
        int icon;
        uint32_t age;
        if (!notify_get(i, &title, &body, &icon, &age)) break;
        gfx_rrect(x, yy, w - 8, 60, 12, RGB(246, 248, 252));
        gfx_rrect_aa(x, yy, w - 8, 60, 12, C_WHITE, 46);
        icon_draw(icon, x + 10, yy + 10, 34);
        gfx_text_aa(x + 54, yy + 8, title, C_TEXT);
        char body1[46];
        int n = 0;
        while (body[n] && n < 45) { body1[n] = body[n]; n++; }
        body1[n] = 0;
        gfx_text(x + 54, yy + 40, body1, C_TEXT_DIM, 1);
        char age_s[16];
        nc_age(age, age_s);
        gfx_text(x + w - 76, yy + 9, age_s, C_TEXT_FAINT, 1);
        yy += 66;
    }

    int by = y + h - 48;
    app_button(x, by, 200, 30, "发送测试通知", 1);
    gfx_text(x + 214, by + 7, "可在系统设置 > 通知 中静音", C_TEXT_FAINT, 1);
}

static void nc_click(int x, int y)
{
    if (y >= nc_h - 48 && y < nc_h - 18 && x >= 0 && x < 200) {
        notify_post("Notification Centre", "Posted from a built-in app through the API.",
                    ICON_BELL);
        gui_invalidate();
    }
}

static void nc_key(char c) { (void)c; }

const app_t app_notifications = {
    "notifications", "通知中心", "N", ICON_BELL, "通知", 520, 440, 252, 120,
    nc_init, nc_draw, nc_key, nc_click, 0, 0, 0
};
