#include "kstd.h"
#include "clipboard.h"
#include "timer.h"

#define CLIP_HIST 16
#define CLIP_MAX  240

static char     hist[CLIP_HIST][CLIP_MAX];
static uint32_t hist_len[CLIP_HIST];
static int      hist_head;     /* slot the next set() writes */
static int      hist_n;        /* how many slots are valid   */
static uint32_t clip_serial;   /* monotonic set counter      */

static int copy_text(char *dst, int cap, const char *src)
{
    if (!src) return 0;
    int n = 0;
    while (src[n] && n < cap - 1) { dst[n] = src[n]; n++; }
    dst[n] = 0;
    return n;
}

void clip_set(const char *text)
{
    if (!text) return;
    int n = copy_text(hist[hist_head], CLIP_MAX, text);
    hist_len[hist_head] = (uint32_t)n;
    hist_head = (hist_head + 1) % CLIP_HIST;
    if (hist_n < CLIP_HIST) hist_n++;
    clip_serial++;
}

int clip_get(char *out, int max)
{
    if (!out || max <= 0) return 0;
    out[0] = 0;
    if (!hist_n) return 0;
    int i = (hist_head + CLIP_HIST - 1) % CLIP_HIST;
    int n = (int)hist_len[i];
    if (n > max - 1) n = max - 1;
    for (int k = 0; k < n; k++) out[k] = hist[i][k];
    out[n] = 0;
    return n;
}

int clip_count(void) { return hist_n; }

int clip_history(int i, char *out, int max)
{
    if (!out || max <= 0) return 0;
    out[0] = 0;
    if (i < 0 || i >= hist_n) return 0;
    int idx = (hist_head + CLIP_HIST * 2 - 1 - i) % CLIP_HIST;
    int n = (int)hist_len[idx];
    if (n > max - 1) n = max - 1;
    for (int k = 0; k < n; k++) out[k] = hist[idx][k];
    out[n] = 0;
    return n;
}

/* make history entry i the newest one (Pasteboard picker) */
int clip_copy(int i)
{
    if (i < 0 || i >= hist_n) return 0;
    if (i == 0) { char t[CLIP_MAX]; return clip_get(t, CLIP_MAX); }
    char t[CLIP_MAX];
    int n = clip_history(i, t, CLIP_MAX);
    if (!n) return 0;
    clip_set(t);
    return n;
}

void clip_clear(void)
{
    hist_n = 0;
    hist_head = 0;
    for (int i = 0; i < CLIP_HIST; i++) hist_len[i] = 0;
}
