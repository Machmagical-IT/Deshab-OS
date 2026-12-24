#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "app.h"
#include "icons.h"
#include "gui.h"
#include "ext4.h"
#include "settings.h"
#include "cas.h"
#include "pkgsec.h"

#define DEV_MAX 2600
static char dev_text[DEV_MAX];
static int dev_len, dev_cur, dev_msg_t;
static char dev_msg[56];
static const char *dev_path = "/home/user/Apps/hello.copk";

static const char *tpl =
"OMERATAPKG1\n"
"id=hello\n"
"name=Hello World\n"
"icon=3\n"
"width=460\n"
"height=320\n"
"button=Say hello\n"
"body=This app was written in Omerata Dev and installed by AppInstaller.\n";

static void dev_note(const char *m, int ok) { int i=0; while (m[i] && i<55) { dev_msg[i]=m[i]; i++; } dev_msg[i]=0; dev_msg_t = ok?60:-60; }

static void dev_reset(void)
{
    int i = 0; while (tpl[i] && i < DEV_MAX - 1) { dev_text[i] = tpl[i]; i++; }
    dev_text[i] = 0; dev_len = i; dev_cur = i; dev_note("template loaded", 1);
}

static void dev_init(void)
{
    fs_mkdir("/home/user/Apps");
    uint32_t sz = 0;
    if (fs_readfile(dev_path, dev_text, DEV_MAX - 1, &sz) == 0 && sz > 11) {
        dev_len = (int)sz; dev_cur = dev_len; dev_note("editing hello.copk", 1);
    } else dev_reset();
}

static void dev_save(void)
{
    static char out[DEV_MAX + 240];
    char msg[48];
    int o = pkg_build_signed(dev_text, (uint32_t)dev_len, out, sizeof(out), msg, sizeof(msg));
    if (o < 0) { dev_note(msg, 0); return; }
    if (fs_writefile(dev_path, out, (uint32_t)o) == 0) {
        for (int i = 0; i < o && i < DEV_MAX - 1; i++) dev_text[i] = out[i];
        dev_text[o] = 0; dev_len = o; dev_cur = o;
        dev_note("saved + sha256 + signature", 1);
    } else dev_note("save failed", 0);
}

static void dev_draw(int x, int y, int w, int h)
{
    gfx_text(x + 14, y + 8, "OMERATA DEV", C_ACCENT, 1);
    gfx_text(x + 116, y + 8, dev_path, C_TEXT_FAINT, 1);
    gfx_hline(x + 14, y + 28, w - 28, RGB(226, 232, 242));
    int bx = x + 14, by = y + 36;
    app_button(bx, by, 92, 28, "Save", 0);
    app_button(bx + 100, by, 150, 28, "Install via AppInstaller", 1);
    app_button(bx + 258, by, 92, 28, "Template", 0);
    gfx_text(x + w - 190, y + 8, "Ctrl+S save  /  arrows move", C_TEXT_FAINT, 1);

    int tx = x + 14, ty = y + 78, tw = w - 28, th = h - 112;
    gfx_rrect_aa(tx - 2, ty - 2, tw + 4, th + 4, 10, RGB(210, 218, 230), 255);
    gfx_fill(tx, ty, tw, th, RGB(252, 253, 255));
    gfx_set_clip(tx, ty, tw, th);
    int row = 0, col = 0, caret_x = tx, caret_y = ty;
    int cols = (tw - 16) / 8;
    for (int i = 0; i <= dev_len; i++) {
        if (i == dev_cur) { caret_x = tx + 8 + col * 8; caret_y = ty + 6 + row * 18; }
        if (i == dev_len) break;
        char ch = dev_text[i];
        if (ch == '\n' || col >= cols) { row++; col = 0; if (ch == '\n') continue; }
        if (ch >= 32 && ch <= 126) gfx_char(tx + 8 + col * 8, ty + 6 + row * 18, ch, C_TEXT);
        col++;
    }
    gfx_fill(caret_x, caret_y, 2, 16, C_ACCENT);
    gfx_reset_clip();
    if (dev_msg_t) gfx_text(x + 14, y + h - 24, dev_msg, dev_msg_t > 0 ? RGB(40, 140, 80) : RGB(190, 60, 60), 1);
}

static void dev_insert(char c)
{
    if (dev_len >= DEV_MAX - 1) return;
    for (int i = dev_len; i > dev_cur; i--) dev_text[i] = dev_text[i - 1];
    dev_text[dev_cur++] = c; dev_len++; dev_text[dev_len] = 0;
}

static void dev_key(char c)
{
    if (c == 0x13) { dev_save(); return; }
    if (c == '\b') { if (dev_cur) { for (int i=dev_cur;i<dev_len;i++) dev_text[i-1]=dev_text[i]; dev_len--; dev_cur--; dev_text[dev_len]=0; } return; }
    if (c == '\n') { dev_insert('\n'); return; }
    if (c == 0x83) { if (dev_cur > 0) dev_cur--; return; }
    if (c == 0x84) { if (dev_cur < dev_len) dev_cur++; return; }
    if (c == 0x81 || c == 0x82) {
        int line = 0, col = 0;
        for (int i = 0; i < dev_cur; i++) if (dev_text[i] == '\n') { line++; col = 0; } else col++;
        int target = line + (c == 0x81 ? -1 : 1); if (target < 0) return;
        int pos = 0, seen = 0;
        while (pos < dev_len && seen < target) { if (dev_text[pos] == '\n') seen++; pos++; }
        int end = pos; while (end < dev_len && dev_text[end] != '\n') end++;
        dev_cur = pos + (col < end - pos ? col : end - pos);
        return;
    }
    if (c >= 32 && c <= 126) dev_insert(c);
}

static void dev_click(int x, int y)
{
    if (y >= 36 && y < 64) {
        if (x >= 14 && x < 106) dev_save();
        else if (x >= 114 && x < 264) { dev_save(); installer_request(dev_path); }
        else if (x >= 272 && x < 364) dev_reset();
    }
}

const app_t app_dev = {
    "dev", "Omerata 开发者", "D", ICON_EDITOR, "开发", 700, 480, 140, 96,
    dev_init, dev_draw, dev_key, dev_click, 0, 0, 0
};
