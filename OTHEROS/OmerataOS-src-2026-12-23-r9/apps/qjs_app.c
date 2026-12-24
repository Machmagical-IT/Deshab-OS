/* QuickJS (quickjs 2026-06-04) ported to OmerataOS as a ring-3 app.
   The engine (quickjs.c, libregexp, libunicode, dtoa) runs freestanding on
   top of apps/qjs_port: a private 6 MiB heap inside the 12 MiB app window,
   x87 math, and a small libc shim.  The UI is a REPL console window with
   print(), console.log(), JSON pretty results and an interrupt watchdog. */
#include "appapi.h"
#include "quickjs.h"

#define QJS_VERSION_STR "2026-06-04"

/* ---- freestanding libc hooks (implemented in apps/qjs_port) ---- */
extern void *malloc(size_t);
extern void *realloc(void *, size_t);
extern void free(void *);
extern size_t malloc_usable_size(const void *);
extern unsigned qjs_heap_used_bytes;
extern unsigned qjs_heap_total_bytes;
extern void qjs_port_set_time(long epoch_sec, int tz_min, int uptime_ms);

static appapi_t *A;
#define gfx_fill   A->gfx_fill
#define gfx_text   A->gfx_text
#define gfx_rrect  A->gfx_rrect
#define gfx_hline  A->gfx_hline
#define invalidate A->gui_invalidate_after
#define text_width A->text_width

/* ------------------------------------------------------------ console */
#define OUT_CAP 16384
static char obuf[OUT_CAP];
static int olen;

static void out_flush_line(void)
{
    int k = 0;
    while (k < olen && obuf[k] != '\n') k++;
    if (k < olen) k++;                 /* keep the newline */
    if (k <= 0) k = 1;
    for (int i = k; i < olen; i++) obuf[i - k] = obuf[i];
    olen -= k;
    obuf[olen] = 0;
}

static void out_ch(char c)
{
    if (olen >= OUT_CAP - 2) out_flush_line();
    obuf[olen++] = c;
    obuf[olen] = 0;
}

static void out_str(const char *s)
{
    if (!s) return;
    while (*s) out_ch(*s++);
}

static unsigned c_len(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }

#define INPUT_CAP 256
static char input[INPUT_CAP];
static int in_len;

#define HIST_N 8
static char hist[HIST_N][INPUT_CAP];
static int hist_n, hist_pos;

static void hist_add(const char *s)
{
    if (!s[0]) return;
    if (hist_n && !strcmp(hist[hist_n - 1], s)) { hist_pos = hist_n; return; }
    if (hist_n < HIST_N) {
        strcpy(hist[hist_n], s);
        hist_n++;
    } else {
        for (int i = 1; i < HIST_N; i++) strcpy(hist[i - 1], hist[i]);
        strcpy(hist[HIST_N - 1], s);
    }
    hist_pos = hist_n;
}

/* ---------------------------------------------------------- QuickJS glue */
static JSRuntime *qrt;
static JSContext *qctx;
static int eval_t0;
static int eval_busy;

static void *js_malloc_fn(JSMallocState *s, size_t size)
{
    if (size == 0) size = 1;
    if (s->malloc_size + size > s->malloc_limit) return 0;
    void *p = malloc(size);
    if (!p) return 0;
    s->malloc_count++;
    s->malloc_size += malloc_usable_size(p) + 8;
    return p;
}

static void js_free_fn(JSMallocState *s, void *p)
{
    if (!p) return;
    s->malloc_count--;
    s->malloc_size -= malloc_usable_size(p) + 8;
    free(p);
}

static void *js_realloc_fn(JSMallocState *s, void *p, size_t size)
{
    if (!p) return size ? js_malloc_fn(s, size) : 0;
    size_t old = malloc_usable_size(p);
    if (size == 0) {
        s->malloc_count--;
        s->malloc_size -= old + 8;
        free(p);
        return 0;
    }
    if (s->malloc_size + size - old > s->malloc_limit) return 0;
    void *np = realloc(p, size);
    if (!np) return 0;
    s->malloc_size += malloc_usable_size(np) - old;
    return np;
}

static const JSMallocFunctions js_mf = {
    js_malloc_fn, js_free_fn, js_realloc_fn, malloc_usable_size
};

static int js_interrupt_cb(JSRuntime *rt, void *opaque)
{
    (void)rt; (void)opaque;
    if (eval_busy && (int)A->uptime_ms() - eval_t0 > 4000) return 1;
    return 0;
}

static JSValue qjs_print_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)this_val;
    for (int i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (i) out_ch(' ');
        if (s) { out_str(s); JS_FreeCString(ctx, s); }
    }
    out_ch('\n');
    if (A && A->gui_invalidate_after) invalidate();
    return JS_UNDEFINED;
}

static JSValue qjs_gc_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    if (qrt) JS_RunGC(qrt);
    return JS_UNDEFINED;
}

static JSValue qjs_version_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewString(ctx, QJS_VERSION_STR);
}

static void js_boot(void)
{
    if (qctx) return;
    qrt = JS_NewRuntime2(&js_mf, 0);
    if (!qrt) {
        out_str("!! QuickJS runtime allocation failed\n");
        return;
    }
    JS_SetMemoryLimit(qrt, 5u * 1024u * 1024u);
    JS_SetMaxStackSize(qrt, 300u * 1024u);
    JS_SetGCThreshold(qrt, 1024u * 1024u);
    JS_SetInterruptHandler(qrt, js_interrupt_cb, 0);
    qctx = JS_NewContext(qrt);
    if (!qctx) {
        out_str("!! QuickJS context allocation failed\n");
        return;
    }
    JSValue g = JS_GetGlobalObject(qctx);
    JSValue pfn = JS_NewCFunction(qctx, qjs_print_fn, "print", 1);
    JS_SetPropertyStr(qctx, g, "print", JS_DupValue(qctx, pfn));
    JSValue cons = JS_NewObject(qctx);
    JS_SetPropertyStr(qctx, cons, "log", JS_DupValue(qctx, pfn));
    JS_SetPropertyStr(qctx, cons, "info", JS_DupValue(qctx, pfn));
    JS_SetPropertyStr(qctx, cons, "warn", JS_DupValue(qctx, pfn));
    JS_SetPropertyStr(qctx, cons, "error", JS_DupValue(qctx, pfn));
    JS_SetPropertyStr(qctx, g, "console", cons);
    JS_SetPropertyStr(qctx, g, "gc", JS_NewCFunction(qctx, qjs_gc_fn, "gc", 0));
    JS_SetPropertyStr(qctx, g, "qjsVersion", JS_NewCFunction(qctx, qjs_version_fn, "qjsVersion", 0));
    JS_FreeValue(qctx, pfn);
    JS_FreeValue(qctx, g);
}

static void eval_line(const char *code)
{
    if (!code[0]) return;
    if (!qctx) js_boot();
    if (!qctx) return;

    eval_t0 = (int)A->uptime_ms();
    eval_busy = 1;
    JSValue r = JS_Eval(qctx, code, c_len(code), "<repl>", JS_EVAL_TYPE_GLOBAL);
    eval_busy = 0;

    if (JS_IsException(r)) {
        JSValue exc = JS_GetException(qctx);
        const char *s = JS_ToCString(qctx, exc);
        out_str("!! Uncaught ");
        out_str(s ? s : "exception");
        out_ch('\n');
        if (s) JS_FreeCString(qctx, s);
        JS_FreeValue(qctx, exc);
    } else if (!JS_IsUndefined(r)) {
        int printed = 0;
        if (JS_IsObject(r)) {
            JSValue js = JS_JSONStringify(qctx, r, JS_UNDEFINED, JS_UNDEFINED);
            if (!JS_IsException(js) && !JS_IsUndefined(js)) {
                const char *s = JS_ToCString(qctx, js);
                if (s) {
                    out_str("<= ");
                    out_str(s);
                    out_ch('\n');
                    printed = 1;
                    JS_FreeCString(qctx, s);
                }
            } else if (JS_IsException(js)) {
                JSValue e2 = JS_GetException(qctx);
                JS_FreeValue(qctx, e2);
            }
            JS_FreeValue(qctx, js);
        }
        if (!printed) {
            const char *s = JS_ToCString(qctx, r);
            if (s) {
                out_str("<= ");
                out_str(s);
                out_ch('\n');
                JS_FreeCString(qctx, s);
            }
        }
    }
    JS_FreeValue(qctx, r);
    /* run Promise / async continuations queued by this line */
    eval_t0 = (int)A->uptime_ms();
    eval_busy = 1;
    for (int guard = 0; guard < 256; guard++) {
        JSContext *pc = 0;
        int jr = JS_ExecutePendingJob(qrt, &pc);
        if (jr == 0) break;
        if (jr < 0) {
            if (pc) {
                JSValue e = JS_GetException(pc);
                const char *es = JS_ToCString(pc, e);
                out_str("!! Unhandled rejection: ");
                out_str(es ? es : "error");
                out_ch('\n');
                if (es) JS_FreeCString(pc, es);
                JS_FreeValue(pc, e);
            }
            break;
        }
        eval_t0 = (int)A->uptime_ms();
    }
    eval_busy = 0;
    invalidate();
}

/* ------------------------------------------------------------ clock sync */
static long long days_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long long)era * 146097 + (long long)doe - 719468;
}

static void sync_rtc(void)
{
    os_rtc_t r;
    if (!A || !A->rtc_info) return;
    if (A->rtc_info(&r) != 0) return;
    long long days = days_civil(r.year, r.month, r.day);
    long long sec = days * 86400LL + (long long)r.hour * 3600LL +
                    (long long)r.minute * 60LL + r.second;
    int tz = r.tz_min;
    if (tz > 840 || tz < -720) tz = 0;
    qjs_port_set_time((long)(sec - (long long)tz * 60LL), tz, (int)A->uptime_ms());
}

/* -------------------------------------------------------------------- UI */
static void fmt_mb(char *dst, unsigned bytes)
{
    /* "4.82 / 6.00 MB" */
    unsigned whole = bytes / (1024u * 1024u);
    unsigned frac = ((bytes % (1024u * 1024u)) * 100u) / (1024u * 1024u);
    int n = 0;
    char t[12]; int k = 0;
    if (!whole) t[k++] = '0';
    while (whole) { t[k++] = (char)('0' + whole % 10u); whole /= 10u; }
    while (k) dst[n++] = t[--k];
    dst[n++] = '.';
    dst[n++] = (char)('0' + (frac / 10) % 10u);
    dst[n++] = (char)('0' + frac % 10u);
    dst[n++] = ' ';
    dst[n++] = '/';
    dst[n++] = ' ';
    unsigned wh2 = qjs_heap_total_bytes / (1024u * 1024u);
    k = 0;
    if (!wh2) t[k++] = '0';
    while (wh2) { t[k++] = (char)('0' + wh2 % 10u); wh2 /= 10u; }
    while (k) dst[n++] = t[--k];
    dst[n++] = '.';
    dst[n++] = '0'; dst[n++] = '0';
    dst[n++] = ' '; dst[n++] = 'M'; dst[n++] = 'B'; dst[n] = 0;
}

static void qj_init(void)
{
    olen = 0; in_len = 0; input[0] = 0; hist_n = hist_pos = 0; eval_busy = 0;
    sync_rtc();
    out_str("QuickJS " QJS_VERSION_STR "  (OmerataOS ring-3 port)\n");
    out_str("ECMAScript engine ready. Type JavaScript, press Enter.\n");
    out_str("Try: 1+2*3   |   [1,2,3].map(x=>x*x)   |   print(\"hi\")\n");
    out_str("print(), console.log(), gc(), Ctrl+L clear, Ctrl+C cancel\n");
    js_boot();
    sync_rtc();
}

typedef struct { uint16_t off, len; } vline_t;
#define MAX_VLINES 400
static vline_t vlines[MAX_VLINES];
static int vline_n;

static int utf8_len(unsigned char c)
{
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static void wrap_output(int max_chars)
{
    vline_n = 0;
    int i = 0;
    if (max_chars < 8) max_chars = 8;
    while (i < olen && vline_n < MAX_VLINES) {
        int start = i, cols = 0;
        while (i < olen && obuf[i] != '\n') {
            int gl = utf8_len((unsigned char)obuf[i]);
            if (cols + 1 > max_chars && i > start) break;
            i += gl; cols++;
            if (i > olen) i = olen;
        }
        vlines[vline_n].off = (uint16_t)start;
        vlines[vline_n].len = (uint16_t)(i - start);
        vline_n++;
        if (i < olen && obuf[i] == '\n') i++;
        else if (i == start) i++;
    }
}

static uint32_t line_color(const char *s, int len)
{
    (void)len;
    if (s[0] == '>' && s[1] == ' ') return 0x0079C0FF;
    if (s[0] == '<' && s[1] == '=') return 0x007EE787;
    if (s[0] == '!' && s[1] == '!') return 0x00FF7B72;
    if (s[0] == 'Q' && s[1] == 'u' && s[2] == 'i') return 0x00FFD866;
    return 0x00E6EDF3;
}

static void qj_draw(int x, int y, int w, int h)
{
    sync_rtc();
    gfx_fill(x, y, w, h, 0x00FFFFFF);
    /* header */
    gfx_text(x + 16, y + 12, "QuickJS", 0x00283242, 1);
    gfx_text(x + 80, y + 14, "v" QJS_VERSION_STR " JS engine", 0x0080828C, 1);
    char mb[40];
    fmt_mb(mb, qjs_heap_used_bytes);
    int mw = text_width(mb, 1);
    gfx_text(x + w - 16 - mw, y + 14, mb, 0x002F6BFF, 1);
    gfx_hline(x, y + 38, w, 0x00E4E9F2);

    /* dark console panel */
    int cx = x + 12, cy = y + 46, cw = w - 24, ch = h - 58;
    gfx_rrect(cx, cy, cw, ch, 10, 0x00121A24);
    A->gfx_set_clip(cx + 4, cy + 4, cw - 8, ch - 8);

    int chin = 9;
    if (chin < 2) chin = 2;
    int line_h = 17;
    int max_lines = (ch - 34) / line_h;
    if (max_lines < 1) max_lines = 1;

    int cw_char = text_width("MMMMMMMMMM", 1) / 10;
    if (cw_char < 5) cw_char = 8;
    int max_chars = (cw - 24) / cw_char;
    wrap_output(max_chars);

    int first = vline_n > max_lines ? vline_n - max_lines : 0;
    static char lbuf[256];
    int ty = cy + 10;
    for (int k = first; k < vline_n; k++) {
        int len = vlines[k].len;
        if (len > (int)sizeof(lbuf) - 1) len = (int)sizeof(lbuf) - 1;
        const char *src = obuf + vlines[k].off;
        for (int j = 0; j < len; j++) lbuf[j] = src[j];
        lbuf[len] = 0;
        gfx_text(cx + 12, ty, lbuf, line_color(src, len), 1);
        ty += line_h;
    }

    /* prompt + input + caret */
    int py = cy + ch - 26;
    gfx_hline(cx + 10, py - 5, cw - 20, 0x002A3648);
    gfx_text(cx + 12, py, ">", 0x0079C0FF, 1);
    const char *shown = input;
    int slen = in_len;
    if (slen > 56) { shown = input + slen - 56; slen = 56; }
    gfx_text(cx + 12 + cw_char * 2, py, shown, 0x00FFFFFF, 1);
    int iw = text_width(shown, 1);
    int caret_x = cx + 12 + cw_char * 2 + iw + 2;
    gfx_fill(caret_x, py + 1, 2, 14, 0x0079C0FF);

    A->gfx_reset_clip();
}

static void qj_key(char c)
{
    if (c == 13 || c == 10) {
        out_str("> ");
        out_str(input);
        out_ch('\n');
        if (input[0]) {
            hist_add(input);
            eval_line(input);
        }
        input[0] = 0;
        in_len = 0;
        invalidate();
        return;
    }
    if (c == 8 || c == 127) {
        if (in_len > 0) { input[--in_len] = 0; invalidate(); }
        return;
    }
    if (c == 12) {                     /* Ctrl+L: clear scrollback */
        olen = 0; obuf[0] = 0;
        invalidate();
        return;
    }
    if (c == 3) {                      /* Ctrl+C: drop current line */
        in_len = 0; input[0] = 0;
        out_str("> ^C\n");
        invalidate();
        return;
    }
    if (c == 16) {                     /* Ctrl+P: previous history entry */
        if (hist_n && hist_pos > 0) {
            hist_pos--;
            strcpy(input, hist[hist_pos]);
            in_len = (int)strlen(input);
            invalidate();
        }
        return;
    }
    if (c == 14) {                     /* Ctrl+N: next history entry */
        if (hist_n && hist_pos < hist_n - 1) {
            hist_pos++;
            strcpy(input, hist[hist_pos]);
            in_len = (int)strlen(input);
            invalidate();
        } else if (hist_pos >= hist_n - 1) {
            hist_pos = hist_n;
            in_len = 0; input[0] = 0;
            invalidate();
        }
        return;
    }
    if (c == 22) {                     /* Ctrl+V: paste from clipboard */
        char clip[INPUT_CAP];
        clip[0] = 0;
        if (A->clip_get && A->clip_get(clip, sizeof(clip)) == 0) {
            for (int i = 0; clip[i] && in_len < INPUT_CAP - 1; i++) {
                char ch = clip[i];
                if (ch == '\n' || ch == '\r') break;
                if ((unsigned char)ch >= 32) input[in_len++] = ch;
            }
            input[in_len] = 0;
            invalidate();
        }
        return;
    }
    if ((unsigned char)c >= 32 && (unsigned char)c < 127) {
        if (in_len < INPUT_CAP - 1) {
            input[in_len++] = c;
            input[in_len] = 0;
            invalidate();
        }
    }
}

static const app_t qjs_app_def = {
    "qjs", "QuickJS", "J", 1, "QuickJS",
    640, 440, 192, 110,
    qj_init, qj_draw, qj_key, 0, 0, 0, 0, 0, 0
};

__attribute__((section(".text.entry")))
app_t *app_entry(appapi_t *api)
{
    A = api;
    return (app_t *)&qjs_app_def;
}