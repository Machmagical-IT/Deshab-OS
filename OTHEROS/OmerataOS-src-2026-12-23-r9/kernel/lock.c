#include "lock.h"
#include "gfx.h"
#include "theme.h"
#include "settings.h"
#include "gui.h"
#include "timer.h"
#include "icons.h"
#include "notify.h"
#include "users.h"

static int locked, focus_pw, pw_len;
static char pw[24], msg[48];

void lock_show(void)
{
    locked = 1; focus_pw = 1; pw_len = 0; pw[0] = 0; msg[0] = 0;
    gui_invalidate();
}

int lock_is_locked(void) { return locked; }

static int same(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static void unlock_ok(void)
{
    locked = 0; pw_len = 0; pw[0] = 0; msg[0] = 0;
    notify_post("欢迎回来", user_cur_name(), ICON_LOGO);
    gui_invalidate();
}

void lock_key(char c)
{
    if (!locked) return;
    if (c == '\n') {
        if (same(pw, user_cur_pass())) unlock_ok();
        else { pw_len = 0; pw[0] = 0; strcpy(msg, "密码不正确"); }
        gui_invalidate();
        return;
    }
    if (c == '\b') {
        if (pw_len > 0) pw[--pw_len] = 0;
        gui_invalidate();
        return;
    }
    if (c >= 32 && c <= 126 && pw_len < 23) {
        pw[pw_len++] = c; pw[pw_len] = 0; msg[0] = 0;
        gui_invalidate();
    }
}

void lock_click(int x, int y)
{
    if (!locked) return;
    int cx = (gfx_width() - 380) / 2, cy = (gfx_height() - 330) / 2;
    focus_pw = (x >= cx + 44 && x < cx + 336 && y >= cy + 214 && y < cy + 254);
    gui_invalidate();
}

void lock_draw(int sw, int sh)
{
    if (!locked) return;
    gfx_reset_clip();
    gfx_blur_rect(0, 0, sw, sh, 34);
    gfx_blend(0, 0, sw, sh, RGB(5, 9, 18), 175);

    int h, m, s; time_now(&h, &m, &s);
    char clk[12];
    clk[0] = (char)('0' + (h / 10) % 10); clk[1] = (char)('0' + h % 10); clk[2] = ':';
    clk[3] = (char)('0' + (m / 10) % 10); clk[4] = (char)('0' + m % 10); clk[5] = 0;
    gfx_text_large((sw - 5 * 16) / 2, sh / 2 - 250, clk, RGB(255, 255, 255));

    int cx = (sw - 380) / 2, cy = (sh - 330) / 2;
    gfx_frost_live(cx, cy, 380, 330, 20, 26, RGB(244, 248, 255), 205);
    gfx_border_aa(cx, cy, 380, 330, 20, RGB(255, 255, 255), 90);
    gfx_circle_aa(cx + 190, cy + 64, 34, C_ACCENT, 255);
    gfx_text_aa(cx + 176, cy + 46, "C", RGB(255, 255, 255));
    char welcome[48] = "欢迎，"; strcat(welcome, user_cur_name());
    gfx_text_aa(cx + (380 - gfx_text_width(welcome, 2)) / 2, cy + 112, welcome, C_TEXT);
    gfx_text(cx + (380 - gfx_text_width("本地账户", 1)) / 2, cy + 166, "本地账户", C_TEXT_FAINT, 1);

    int fx = cx + 44, fy = cy + 214, fw = 292, fh = 40;
    gfx_rrect_aa(fx, fy, fw, fh, 10, focus_pw ? RGB(255,255,255) : RGB(246,248,252), 255);
    gfx_border_aa(fx, fy, fw, fh, 10, focus_pw ? C_ACCENT : RGB(190,198,212), 160);
    int n = pw_len;
    int tw = n * 11;
    for (int i = 0; i < n; i++) gfx_circle_aa(fx + 16 + i * 11, fy + 20, 3, C_TEXT_DIM, 230);
    if (!n) gfx_text(fx + 14, fy + 12, "密码", C_TEXT_FAINT, 1);
    if ((timer_uptime_ms() / 500) % 2 == 0)
        gfx_fill(fx + 14 + tw, fy + 10, 2, 20, C_ACCENT);
    gfx_text(cx + (380 - gfx_text_width("按 Enter 解锁", 1)) / 2, fy + 52, "按 Enter 解锁", C_TEXT_FAINT, 1);
    if (msg[0]) gfx_text(cx + (380 - 8 * (int)strlen(msg)) / 2, cy + 288, msg, RGB(220, 70, 70), 1);
}
