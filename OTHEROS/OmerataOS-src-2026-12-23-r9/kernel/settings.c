#include "kstd.h"
#include "settings.h"
#include "theme.h"
#include "ext4.h"
#include "gfx.h"
#include "gui.h"
#include "timer.h"

settings_t gset = { 0, 0, 1, 100, 100, 1, 1, 0, 1, 1, 15, 480, "omerata", "omerata" };

uint32_t ui_accent      = 0x0A84FF;
uint32_t ui_accent_dark = 0x0060DF;
uint32_t ui_accent_pale = 0xBFD9FF;

static const uint32_t accents[6][3] = {
    { 0x0A84FF, 0x0060DF, 0xBFD9FF },   /* blue     */
    { 0xBF5AF2, 0x8E36C4, 0xE6CCFA },   /* purple   */
    { 0xFF375F, 0xC11F45, 0xFFC9D4 },   /* pink     */
    { 0xFF9F0A, 0xC77400, 0xFFE0B0 },   /* orange   */
    { 0x30D158, 0x1E9E3E, 0xC2F3CE },   /* green    */
    { 0x8E8E93, 0x5C5C61, 0xD9D9DE },   /* graphite */
};

const char *accent_name(int i)
{
    static const char *n[6] = { "蓝色", "紫色", "粉色", "橙色", "绿色", "石墨" };
    return (i >= 0 && i < 6) ? n[i] : n[0];
}

const char *wallpaper_name(int i)
{
    static const char *n[4] = { "冰川", "日落", "石墨", "薄荷" };
    return (i >= 0 && i < 4) ? n[i] : n[0];
}

void settings_apply(void)
{
    if (gset.accent < 0 || gset.accent > 5) gset.accent = 0;
    if (gset.wallpaper < 0 || gset.wallpaper > 3) gset.wallpaper = 0;
    if (gset.dock_size < 0 || gset.dock_size > 2) gset.dock_size = 1;
    if (gset.brightness < 30) gset.brightness = 30;
    if (gset.brightness > 100) gset.brightness = 100;
    if (gset.transparency < 0) gset.transparency = 0;
    if (gset.transparency > 100) gset.transparency = 100;
    if (gset.notif_on < 0) gset.notif_on = 0;
    if (gset.notif_on > 1) gset.notif_on = 1;
    if (gset.install_on < 0) gset.install_on = 0;
    if (gset.install_on > 1) gset.install_on = 1;
    if (gset.lock_on < 0) gset.lock_on = 0;
    if (gset.lock_on > 1) gset.lock_on = 1;
    if (gset.autolock_min < 0) gset.autolock_min = 0;
    if (gset.autolock_min > 30) gset.autolock_min = 30;
    if (gset.tz_min < -720) gset.tz_min = -720;
    if (gset.tz_min > 840) gset.tz_min = 840;
    if (!gset.acct_user[0]) strcpy(gset.acct_user, "omerata");
    if (!gset.acct_pass[0]) strcpy(gset.acct_pass, "omerata");
    ui_accent      = accents[gset.accent][0];
    ui_accent_dark = accents[gset.accent][1];
    ui_accent_pale = accents[gset.accent][2];
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void settings_init(void)
{
    char buf[384];
    uint32_t sz = 0;
    int i = 0;
    settings_apply();
    if (fs_readfile("/home/user/.omerata", buf, sizeof(buf) - 1, &sz) != 0 || !sz) return;
    buf[sz] = 0;

    while (i < (int)sz) {
        int k0 = i;
        while (i < (int)sz && buf[i] != '=') i++;
        int k1 = i;
        if (i < (int)sz) i++;
        int v0 = i;
        while (i < (int)sz && buf[i] != ' ' && buf[i] != '\n') i++;
        int v1 = i;
        int kn = k1 - k0, vn = v1 - v0;
        if (kn == 6 && !strncmp(buf + k0, "accent", 6)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.accent = v;
        } else if (kn == 9 && !strncmp(buf + k0, "wallpaper", 9)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.wallpaper = v;
        } else if (kn == 4 && !strncmp(buf + k0, "dock", 4)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.dock_size = v;
        } else if (kn == 6 && !strncmp(buf + k0, "bright", 6)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.brightness = v;
        } else if (kn == 5 && !strncmp(buf + k0, "glass", 5)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.transparency = v;
        } else if (kn == 5 && !strncmp(buf + k0, "clock", 5)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.clock24 = v;
        } else if (kn == 5 && !strncmp(buf + k0, "notif", 5)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.notif_on = v;
        } else if (kn == 7 && !strncmp(buf + k0, "dockhid", 7)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.dock_hide = (uint32_t)v;
        } else if (kn == 7 && !strncmp(buf + k0, "install", 7)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.install_on = v;
        } else if (kn == 4 && !strncmp(buf + k0, "lock", 4)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.lock_on = v;
        } else if (kn == 8 && !strncmp(buf + k0, "autolock", 8)) {
            int v = 0; for (int j = v0; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.autolock_min = v;
        } else if (kn == 2 && !strncmp(buf + k0, "tz", 2)) {
            int v = 0, sg = 1, j = v0;
            if (j < v1 && buf[j] == '-') { sg = -1; j++; }
            for (; j < v1; j++) if (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + buf[j] - '0';
            gset.tz_min = sg * v;
        } else if (kn == 4 && !strncmp(buf + k0, "user", 4)) {
            int n = vn < 23 ? vn : 23; for (int j = 0; j < n; j++) gset.acct_user[j] = buf[v0 + j]; gset.acct_user[n] = 0;
        } else if (kn == 4 && !strncmp(buf + k0, "pass", 4)) {
            int n = vn < 23 ? vn : 23; for (int j = 0; j < n; j++) gset.acct_pass[j] = buf[v0 + j]; gset.acct_pass[n] = 0;
        }
        while (i < (int)sz && (buf[i] == ' ' || buf[i] == '\n')) i++;
    }
    settings_apply();
    timer_set_timezone(gset.tz_min);
}

void settings_save(void)
{
    char out[384];
    ksnprintf(out, sizeof(out),
              "accent=%d wallpaper=%d dock=%d bright=%d glass=%d clock=%d notif=%d\n"
              "dockhid=%u install=%d lock=%d autolock=%d tz=%d user=%s pass=%s\n",
              gset.accent, gset.wallpaper, gset.dock_size, gset.brightness,
              gset.transparency, gset.clock24, gset.notif_on,
              (unsigned)gset.dock_hide, gset.install_on, gset.lock_on,
              gset.autolock_min, gset.tz_min, gset.acct_user, gset.acct_pass);
    fs_writefile("/home/user/.omerata", out, (uint32_t)strlen(out));
}

