#include "appapi.h"

/* Notes: the second external app. It exists to exercise multi-app slots:
   typed text lives in this app's static .bss inside the 12 MiB window, so
   it must survive being swapped out while the Browser runs. */

static appapi_t *A;
#define gfx_fill            A->gfx_fill
#define gfx_text            A->gfx_text
#define gfx_rrect           A->gfx_rrect
#define gfx_hline           A->gfx_hline
#define gfx_set_clip        A->gfx_set_clip
#define gfx_reset_clip      A->gfx_reset_clip
#define gfx_text_aa         A->gfx_text_aa
#define gui_invalidate_after A->gui_invalidate_after

static char text[600];
static int  len;
static int  caret_on = 1;

static void notes_init(void)
{
    if (!len) {
        const char *seed = "Omerata Notes\n\nring3 app #2\n"
                           "type here, switch to Browser,\n"
                           "come back: the text is still here.";
        while (seed[len]) { text[len] = seed[len]; len++; }
        text[len] = 0;
    }
}

static void wrap(int x, int y, int w, const char *s, uint32_t col, int maxlines)
{
    char line[64];
    int n = 0, lines = 0;
    for (int i = 0; s[i] && lines < maxlines; i++) {
        if (s[i] == '\n' || n >= w / 8 || n >= 63) {
            line[n] = 0;
            gfx_text(x, y + lines * 18, line, col, 1);
            lines++; n = 0;
            if (s[i] == '\n') continue;
        }
        line[n++] = s[i];
        if (!s[i + 1] || s[i + 1] == '\n') { line[n] = 0; }
    }
    if (n) { line[n] = 0; gfx_text(x, y + lines * 18, line, col, 1); }
}

static void notes_draw(int x, int y, int w, int h)
{
    gfx_fill(x, y, w, h, 0x00FFFFFF);
    gfx_hline(x, y + 34, w, 0x00E4E9F2);
    gfx_text(x + 16, y + 11, "Omerata Scratchpad", 0x00202633, 1);
    gfx_text(x + w - 96, y + 11, "slot 1  ring3", 0x009299A6, 1);

    gfx_set_clip(x + 1, y + 35, w - 2, h - 36);
    wrap(x + 16, y + 52, w - 32, text, 0x00283242, 30);
    if (caret_on && len < 599)
        gfx_fill(x + 16, y + 52 + 198, 2, 14, 0x002F6BFF);
    gfx_reset_clip();

    gfx_rrect(x + 12, y + h - 34, 92, 22, 8, 0x002F6BFF);
    gfx_text(x + 30, y + h - 29, "Typing...", 0x00FFFFFF, 1);
}

static void notes_key(char c)
{
    if (c == 8) { if (len > 0) text[--len] = 0; }
    else if (c == 13) { if (len < 598) { text[len++] = '\n'; text[len] = 0; } }
    else if (c >= 32 && len < 598) { text[len++] = c; text[len] = 0; }
    gui_invalidate_after();
}

static const app_t notes_app_def = {
    "scratch", "Scratchpad", "S", 10, "Scratch", 520, 380, 150, 120,
    notes_init, notes_draw, notes_key, 0, 0, 0, 0
};

__attribute__((section(".text.entry")))
app_t *app_entry(appapi_t *api)
{
    A = api;
    return (app_t *)&notes_app_def;
}
