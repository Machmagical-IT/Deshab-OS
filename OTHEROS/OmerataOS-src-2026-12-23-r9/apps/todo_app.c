#include "appapi.h"

/* To-Do: a common utility the built-in set does not cover (files/editor/notes/
   calc/clock/calendar all exist already). Items persist to a plain text file
   through the ring3 fs API, so the list survives reboot. */

static appapi_t *A;
#define gfx_fill  A->gfx_fill
#define gfx_text  A->gfx_text
#define gfx_rrect A->gfx_rrect
#define gfx_hline A->gfx_hline
#define invalidate A->gui_invalidate_after
#define readfile  A->fs_readfile
#define writefile A->writefile

#define MAXITEMS 10
#define ITEMLEN  56
#define PATH     "/home/user/todos.txt"

static char items[MAXITEMS][ITEMLEN];
static int  done[MAXITEMS];
static int  count, sel;
static char draft[ITEMLEN];
static int  dlen, err;

static void save(void)
{
    char buf[MAXITEMS * (ITEMLEN + 2) + 8];
    int n = 0;
    for (int i = 0; i < count; i++) {
        buf[n++] = done[i] ? 'x' : 'o';
        buf[n++] = ' ';
        for (int j = 0; items[i][j] && n < (int)sizeof(buf) - 2; j++) buf[n++] = items[i][j];
        buf[n++] = '\n';
    }
    buf[n] = 0;
    if (n) writefile(PATH, buf, (uint32_t)n);
    else   writefile(PATH, "", 0);
}

static void load(void)
{
    char buf[MAXITEMS * (ITEMLEN + 2) + 8];
    uint32_t sz = 0;
    if (readfile(PATH, buf, sizeof(buf) - 1, &sz) != 0 || !sz) return;
    buf[sz] = 0;
    int line = 0, col = 0;
    for (uint32_t i = 0; i <= sz; i++) {
        char c = buf[i];
        if (c == '\n' || c == 0 || i == sz) {
            if (col > 2 && count < MAXITEMS) {
                done[count] = (buf[line] == 'x');
                int k = 0;
                for (int j = line + 2; j < line + col && k < ITEMLEN - 1; j++) items[count][k++] = buf[j];
                items[count][k] = 0;
                count++;
            }
            line = (int)i + 1; col = 0;
            if (c == 0 || i == sz) break;
            continue;
        }
        col++;
    }
}

static void add(void)
{
    if (!dlen || count >= MAXITEMS) return;
    int k = 0;
    for (int i = 0; i < dlen && k < ITEMLEN - 1; i++) items[count][k++] = draft[i];
    items[count][k] = 0;
    done[count] = 0;
    count++; dlen = 0; draft[0] = 0;
    sel = count - 1;
    save();
}

static void todo_init(void)
{
    count = 0; sel = 0; dlen = 0; draft[0] = 0; err = 0;
    load();
}

static void todo_draw(int x, int y, int w, int h)
{
    gfx_fill(x, y, w, h, 0x00FFFFFF);
    gfx_hline(x, y + 34, w, 0x00E4E9F2);
    gfx_text(x + 16, y + 11, "To-Do", 0x00202633, 1);
    gfx_text(x + w - 118, y + 11, "persisted to disk", 0x009299A6, 1);

    for (int i = 0; i < MAXITEMS; i++) {
        int ry = y + 48 + i * 30;
        if (i == sel) gfx_rrect(x + 8, ry - 4, w - 16, 26, 6, 0x00EAF1FF);
        if (i < count) {
            gfx_rrect(x + 18, ry, 14, 14, 4, done[i] ? 0x002F6BFF : 0x00FFFFFF);
            if (done[i]) gfx_text(x + 21, ry + 1, "+", 0x00FFFFFF, 1);
            gfx_text(x + 42, ry, items[i], done[i] ? 0x00A0A6B2 : 0x00283242, 1);
        }
    }
    if (!count) gfx_text(x + 18, y + 52, "no items yet - type below and press Enter", 0x0080828C, 1);

    gfx_hline(x, y + h - 46, w, 0x00E4E9F2);
    gfx_text(x + 16, y + h - 36, ">", 0x002F6BFF, 1);
    gfx_text(x + 30, y + h - 36, dlen ? draft : "new task...", dlen ? 0x00283242 : 0x00A8AEB8, 1);
    if (err) gfx_text(x + 30, y + h - 18, "write failed", 0x00FF3B30, 1);
}

static void todo_key(char c)
{
    if (c == 13 || c == 10) { add(); err = 0; }
    else if (c == 8) { if (dlen) draft[--dlen] = 0; }
    else if (c == ' ' && !dlen && count) { done[sel] = !done[sel]; save(); }
    else if (c >= 32 && dlen < ITEMLEN - 1) { draft[dlen++] = c; draft[dlen] = 0; }
    invalidate();
}

static const app_t todo_app_def = {
    "todos", "To-Do", "T", 12, "To-Do", 520, 420, 180, 100,
    todo_init, todo_draw, todo_key, 0, 0, 0, 0
};

__attribute__((section(".text.entry")))
app_t *app_entry(appapi_t *api)
{
    A = api;
    return (app_t *)&todo_app_def;
}
