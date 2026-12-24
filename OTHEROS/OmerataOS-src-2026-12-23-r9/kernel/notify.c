#include "kstd.h"
#include "gfx.h"
#include "theme.h"
#include "icons.h"
#include "timer.h"
#include "gui.h"
#include "settings.h"
#include "notify.h"

#define NOTE_MAX  14
#define TOAST_MAX 4
#define TOAST_W   372
#define TOAST_H   86
#define IN_MS     280
#define LIVE_MS   5200
#define OUT_MS    240

typedef struct {
    char title[44];
    char body[92];
    int icon;
    uint32_t seq;
    uint32_t stamp;
} note_t;

typedef struct {
    char title[44];
    char body[92];
    int icon;
    uint32_t t0;
    int used;
} toast_t;

static note_t *notes;
static toast_t *toasts;
static int note_head, note_count;
static uint32_t note_seq;

void notify_init(void)
{
    if (!notes) notes = (note_t *)kmalloc(sizeof(note_t) * NOTE_MAX);
    if (!toasts) toasts = (toast_t *)kmalloc(sizeof(toast_t) * TOAST_MAX);
    if (notes) memset(notes, 0, sizeof(note_t) * NOTE_MAX);
    if (toasts) memset(toasts, 0, sizeof(toast_t) * TOAST_MAX);
    note_head = note_count = 0;
    note_seq = 1;
}

static uint32_t nowms(void) { return timer_uptime_ms(); }

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

int notify_post(const char *title, const char *body, int icon)
{
    if (!notes || !toasts) notify_init();
    if (!notes || !toasts) return 0;

    note_t *n = &notes[note_head];
    copy_text(n->title, sizeof(n->title), title);
    copy_text(n->body, sizeof(n->body), body);
    n->icon = icon;
    n->seq = note_seq++;
    n->stamp = nowms();
    note_head = (note_head + 1) % NOTE_MAX;
    if (note_count < NOTE_MAX) note_count++;

    /* muted notifications still land in the history / Notification Center */
    if (!gset.notif_on) return 0;

    /* pick a free toast, otherwise recycle the oldest one */
    int slot = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    int old_i = 0;
    for (int i = 0; i < TOAST_MAX; i++) {
        if (!toasts[i].used) { slot = i; break; }
        if (toasts[i].t0 < oldest) { oldest = toasts[i].t0; old_i = i; }
    }
    if (slot < 0) slot = old_i;
    toast_t *t = &toasts[slot];
    copy_text(t->title, sizeof(t->title), title);
    copy_text(t->body, sizeof(t->body), body);
    t->icon = icon;
    t->t0 = nowms();
    if (!t->t0) t->t0 = 1;
    t->used = 1;
    gui_invalidate();
    return 1;
}

int notify_count(void) { return note_count; }

int notify_get(int index, const char **title, const char **body,
               int *icon, uint32_t *age_ms)
{
    if (!notes || index < 0 || index >= note_count) return 0;
    int i = (note_head - 1 - index + NOTE_MAX * 2) % NOTE_MAX;
    if (title) *title = notes[i].title;
    if (body) *body = notes[i].body;
    if (icon) *icon = notes[i].icon;
    if (age_ms) *age_ms = nowms() - notes[i].stamp;
    return 1;
}

void notify_tick(void)
{
    if (!toasts) return;
    static int dbg;
    uint32_t now = nowms();
    int changed = 0;
    for (int i = 0; i < TOAST_MAX; i++) {
        if (!toasts[i].used) continue;
        if (now - toasts[i].t0 >= IN_MS + LIVE_MS + OUT_MS) {
            toasts[i].used = 0;
            changed = 1;
        }
    }
    if (changed) gui_invalidate();
}

static float ease_out_back(float t)
{
    if (t <= 0) return 0.0f;
    if (t >= 1) return 1.0f;
    const float c = 1.70158f;
    float u = t - 1.0f;
    return 1.0f + (c + 1.0f) * u * u * u + c * u * u;
}

static float ease_in_cubic(float t)
{
    if (t <= 0) return 0.0f;
    if (t >= 1) return 1.0f;
    return t * t * t;
}

static int put_word_line(int x, int y, const char *s, int max_chars, uint32_t color)
{
    char line[40];
    int n = 0;
    while (s[n] && n < max_chars && n < 39) { line[n] = s[n]; n++; }
    line[n] = 0;
    gfx_text(x, y, line, color, 1);
    return n;
}

void notify_draw(int sw, int sh)
{
    (void)sh;
    if (!toasts) return;
    static int dbg;
    uint32_t now = nowms();
    int shown = 0;
    for (int i = 0; i < TOAST_MAX; i++) {
        toast_t *t = &toasts[i];
        if (!t->used) continue;
        uint32_t age = now - t->t0;
        if (age >= IN_MS + LIVE_MS + OUT_MS) continue;

        int in = age < IN_MS;
        int out = age >= IN_MS + LIVE_MS;
        float p = in ? ease_out_back((float)age / IN_MS)
                     : out ? ease_in_cubic((float)(age - IN_MS - LIVE_MS) / OUT_MS)
                           : 1.0f;
        int x = sw - 16 - TOAST_W + (in ? (int)((1.0f - p) * 26.0f) : 0)
                + (out ? (int)(p * 44.0f) : 0);
        int y = 44 + shown * (TOAST_H + 8) + (in ? (int)((1.0f - p) * 36.0f) : 0)
                - (out ? (int)(p * 12.0f) : 0);
        int alpha = in ? (int)(180 + 75 * p) : out ? (int)(235 * (1.0f - p)) : 235;
        if (alpha < 0) alpha = 0;
        if (alpha > 235) alpha = 235;
        if (alpha < 24) { shown++; continue; }

        /* soft floating shadow */
        /* real live gaussian blur of every window underneath the toast */
        gfx_frost_live(x, y, TOAST_W, TOAST_H, 17, 18, RGB(244, 247, 252), (uint8_t)(alpha < 172 ? alpha : 172));
        gfx_border_aa(x, y, TOAST_W, TOAST_H, 17, RGB(255, 255, 255), (uint8_t)(alpha / 3));
        gfx_hline(x + 18, y + 1, TOAST_W - 36, RGB(255, 255, 255));

        icon_draw(t->icon, x + 14, y + 19, 40);
        gfx_text_aa(x + 64, y + 15, t->title, C_TEXT);
        gfx_text_clipped(x + 64, y + 52, TOAST_W - 82, t->body, C_TEXT_DIM, 1);
        shown++;
    }
}

int notify_animating(void)
{
    if (!toasts) return 0;
    uint32_t now = nowms();
    for (int i = 0; i < TOAST_MAX; i++) {
        if (!toasts[i].used) continue;
        uint32_t age = now - toasts[i].t0;
        if (age < IN_MS || (age >= IN_MS + LIVE_MS && age < IN_MS + LIVE_MS + OUT_MS))
            return 1;
    }
    return 0;
}
