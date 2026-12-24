#include "appapi.h"
#include "jsmini.h"

/* A .app runs in ring 3: varargs cannot cross the syscall gate, so the
   formatter lives in user space and only writes into the app's own buffers. */
typedef __builtin_va_list va_list;
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, type)   __builtin_va_arg(ap, type)
#define va_end(ap)         __builtin_va_end(ap)

static void u_ksnprintf(char *out, unsigned cap, const char *fmt, ...)
{
    unsigned n = 0;
    va_list ap;
    va_start(ap, fmt);
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { if (n + 1 < cap) out[n++] = *p; continue; }
        p++;
        int prec = -1;
        if (*p == '.') { p++; prec = 0; while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0'); }
        char buf[16]; int k = 0;
        switch (*p) {
        case 'd': { int v = va_arg(ap, int); if (v < 0) { if (n + 1 < cap) out[n++] = '-'; v = -v; }
                    if (!v) buf[k++] = '0';
                    while (v) { buf[k++] = (char)('0' + v % 10); v /= 10; }
                    while (k) { if (n + 1 < cap) out[n++] = buf[--k]; } break; }
        case 'u': { unsigned v = va_arg(ap, unsigned);
                    if (!v) buf[k++] = '0';
                    while (v) { buf[k++] = (char)('0' + v % 10); v /= 10; }
                    while (k) { if (n + 1 < cap) out[n++] = buf[--k]; } break; }
        case 's': { const char *s = va_arg(ap, const char *); const char *q = s;
                    while (*q && (prec < 0 || (q - s) < prec)) { if (n + 1 < cap) out[n++] = *q; q++; } break; }
        case 'c': { int c = va_arg(ap, int); if (n + 1 < cap) out[n++] = (char)c; break; }
        case '%': { if (n + 1 < cap) out[n++] = '%'; break; }
        default:  { if (n + 1 < cap) out[n++] = *p; break; }
        }
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
}


static appapi_t *A;
#define gfx_fill           A->gfx_fill
#define gfx_text           A->gfx_text
#define gfx_rrect          A->gfx_rrect
#define gfx_border_aa      A->gfx_border_aa
#define gfx_hline          A->gfx_hline
#define gfx_set_clip       A->gfx_set_clip
#define gfx_reset_clip     A->gfx_reset_clip
#define gfx_char           A->gfx_char
#define gfx_mask_blit      A->gfx_mask_blit
#define gui_invalidate_after A->gui_invalidate_after
#define ksnprintf          u_ksnprintf
#define strlen             A->strlen
#define strcpy             A->strcpy
#define strcmp             A->strcmp
#define strncmp            A->strncmp
#define fs_readfile        A->fs_readfile
#define writefile          A->writefile
#define net_http_get       A->net_http_get
#define net_set_cookie     A->net_set_cookie
#define net_last_error     A->net_last_error
#define gfx_blit_rgb565     A->gfx_blit_rgb565
#define clip_set           A->clip_set

#define C_TEXT       0x1C1C1E
#define C_TEXT_DIM   0x5A5A60
#define C_TEXT_FAINT 0x9A9AA2
#define C_ACCENT     0x0A84FF
#define ICON_BROWSER 18

#define PAGE_MAX 98304
#define RAW_MAX 393216
static char page[RAW_MAX];
static char text[PAGE_MAX];
static char jsout[PAGE_MAX];
static char bili[PAGE_MAX];
static char raw[40000];
#define RW 760
#define RH 432
#define FRAME_MAX (RW * RH * 2 + 2048)
static unsigned char cjk[9400000];
static unsigned char frame[FRAME_MAX];
static unsigned char *frame_data;
static int frame_w, frame_h;
static int remote_mode, url_focus = 1;
static char remote_err[80];
static uint32_t cjk_count, cjk_cell;
static int  cjk_ready;
static int  bili_mode;
static int  page_len;
static char url[512] = "https://m.baidu.com/";
static char status[96] = "type a URL, press Enter";
static int  loading, fetch_stage, scroll;
static int  frame_scroll;
static int  panel;                 /* 0 none, 1 history, 2 bookmarks, 3 downloads, 4 tabs */
static int  incognito, nav_suppress;
static int  local_mode;            /* /path or file:// -> read from ext4 */

/* ---- tab strip state: each tab keeps its URL and scroll offset ---- */
#define TAB_MAX 6
static char tab_url[TAB_MAX][512];
static int  tab_scroll[TAB_MAX];
static int  tab_n = 1, tab_cur;

/* ---- in-page find ---- */
#define FIND_MAX 256
static int  find_mode;
static char find_q[64];
static int  find_lines[FIND_MAX], find_hits, find_cur, find_pos = -1;

#define HIST_MAX 30
#define BM_MAX   24
#define DL_MAX   16
static char hist[HIST_MAX][128];
static int  hist_n, hist_pos = -1;
static char bookmarks[BM_MAX][128];
static int  bm_n;
static char downloads[DL_MAX][160];
static int  dl_n;
static uint32_t page_ip;

static int ci_starts(const char *s, const char *w);

/* case-insensitive substring search; returns index or -1 */
static int ci_find(const char *h, const char *n)
{
    if (!n[0]) return -1;
    for (int i = 0; h[i]; i++) {
        int k = 0;
        while (n[k]) {
            char a = h[i + k], b = n[k];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (!a || a != b) break;
            k++;
        }
        if (!n[k]) return i;
    }
    return -1;
}

static void find_build(void)
{
    find_hits = 0; find_cur = 0; find_pos = -1;
    if (!find_q[0]) return;
    int line = 0, i = 0;
    char lbuf[256];
    while (text[i] && find_hits < FIND_MAX) {
        int k = 0;
        while (text[i] && text[i] != '\n' && k < 250) lbuf[k++] = text[i++];
        lbuf[k] = 0;
        if (text[i] == '\n') i++;
        if (k && ci_find(lbuf, find_q) >= 0) find_lines[find_hits++] = line;
        line++;
    }
}

static void find_step(int dir)
{
    if (!find_q[0]) return;
    if (!find_hits) find_build();
    if (!find_hits) { find_cur = 0; return; }
    if (find_pos < 0) find_pos = (dir > 0) ? 0 : find_hits - 1;
    else {
        find_pos += dir;
        if (find_pos >= find_hits) find_pos = 0;
        if (find_pos < 0) find_pos = find_hits - 1;
    }
    find_cur = find_pos + 1;
    scroll = find_lines[find_pos];
}

static int tab_skip_sync;
static void tab_sync(void)
{
    if (tab_skip_sync) return;
    if (tab_cur >= 0 && tab_cur < TAB_MAX) {
        strcpy(tab_url[tab_cur], url);
        tab_scroll[tab_cur] = scroll;
    }
}

static int resp_code(const char *p)
{
    const char *s = strstr(p, "HTTP/");
    if (!s) return 0;
    while (*s && *s != ' ') s++;
    if (*s == ' ') s++;
    int v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static int header_value(const char *resp, const char *name, char *out, int cap)
{
    const char *p = resp;
    int nl = 0;
    while (*p && cap > 1) {
        if (nl && ci_starts(p, name)) {
            p += (int)strlen(name);
            while (*p == ' ' || *p == '\t') p++;
            int n = 0;
            while (*p && *p != '\r' && *p != '\n' && n < cap - 1) out[n++] = *p++;
            out[n] = 0;
            return 1;
        }
        if (*p == '\n') nl = 1; else if (*p != '\r') nl = 0;
        p++;
    }
    return 0;
}

/* " · gzip" style suffix when the kernel network layer decoded the body */
static void dec_badge(const char *resp, char *out, int cap)
{
    char dv[32];
    out[0] = 0;
    if (header_value(resp, "x-omerta-decode:", dv, sizeof(dv)) && dv[0])
        ksnprintf(out, (uint32_t)cap, " · %s", dv);
}

static void urlinit(const char *u, char *out, int cap)
{
    int i = 0;
    while (u[i] && i < cap - 1) { out[i] = u[i]; i++; }
    out[i] = 0;
}

static void urljoin(const char *base, const char *loc, char *out, int cap)
{
    if (!loc[0]) { out[0] = 0; return; }
    if (!strncmp(loc, "http://", 7) || !strncmp(loc, "https://", 8)) { urlinit(loc, out, cap); return; }
    const char *scheme = "https://";
    const char *host = base;
    if (!strncmp(base, "http://", 7)) { scheme = "http://"; host = base + 7; }
    else if (!strncmp(base, "https://", 8)) { scheme = "https://"; host = base + 8; }
    if (loc[0] == '/' && loc[1] == '/') {
        int n = 0;
        while (scheme[n]) { if (n < cap - 1) out[n] = scheme[n]; n++; }
        int j = 0; while (loc[j] && n < cap - 1) out[n++] = loc[j++];
        out[n] = 0;
        return;
    }
    int n = 0, hl = 0;
    while (host[hl] && host[hl] != '/' && host[hl] != '?' && host[hl] != '#') hl++;
    if (loc[0] == '/') {
        while (scheme[n]) { if (n < cap - 1) out[n] = scheme[n]; n++; }
        for (int i = 0; i < hl && n < cap - 1; i++) out[n++] = host[i];
        int j = 0; while (loc[j] && n < cap - 1) out[n++] = loc[j++];
    } else {
        int bl = (int)strlen(base);
        while (bl > 0 && base[bl] != '/') bl--;
        if (bl <= 0) {
            int sl = 0; while (scheme[sl] && n < cap - 1) out[n++] = scheme[sl++];
            for (int i = 0; i < hl && n < cap - 1; i++) out[n++] = host[i];
            if (n < cap - 1) out[n++] = '/';
        } else {
            for (int i = 0; i <= bl && n < cap - 1; i++) out[n++] = base[i];
        }
        int j = 0; while (loc[j] && n < cap - 1) out[n++] = loc[j++];
    }
    out[n] = 0;
}
static void browser_fetch(void);
static void browser_start(void);
static int remote_refresh(const char *path);
static void url_host(const char *u, char *out, int cap);
/* ---------- cookie jar: enough for session sites (httpbin, GitHub) ---- */
#define COOKIE_MAX 24
#define COOKIE_LEN 180
static char cookie_jar[COOKIE_MAX][COOKIE_LEN];
static int  cookie_n;

static void cookie_lower(char *s) { while (*s) { if (*s >= 'A' && *s <= 'Z') *s += 32; s++; } }

static char *cookie_chr(char *s, char c) { while (*s && *s != c) s++; return *s ? s : 0; }

static void cookie_load(void)
{
    static char buf[COOKIE_MAX * (COOKIE_LEN + 1)];
    uint32_t sz = 0;
    cookie_n = 0;
    if (fs_readfile("/home/user/browser-cookies.txt", buf, sizeof(buf) - 1, &sz) != 0) return;
    buf[sz] = 0;
    int start = 0;
    for (int i = 0; i <= (int)sz && cookie_n < COOKIE_MAX; i++) {
        if (i == (int)sz || buf[i] == '\n') {
            int len = i - start;
            if (len > 3 && len < COOKIE_LEN) {
                for (int k = 0; k < len; k++) cookie_jar[cookie_n][k] = buf[start + k];
                cookie_jar[cookie_n][len] = 0;
                cookie_n++;
            }
            start = i + 1;
        }
    }
}

static void cookie_save(void)
{
    static char buf[COOKIE_MAX * (COOKIE_LEN + 2)];
    int n = 0;
    for (int i = 0; i < cookie_n; i++) {
        const char *c = cookie_jar[i];
        while (*c && n < (int)sizeof(buf) - 2) buf[n++] = *c++;
        if (n < (int)sizeof(buf) - 1) buf[n++] = '\n';
    }
    buf[n] = 0;
    writefile("/home/user/browser-cookies.txt", buf, (uint32_t)n);
}

/* "a.example.com" matches cookie host "example.com" and itself. */
static int cookie_host_match(const char *host, const char *chost)
{
    int hl = (int)strlen(host), cl = (int)strlen(chost);
    if (!cl || cl > hl) return 0;
    if (!strcmp(host + (hl - cl), chost)) {
        return hl == cl || host[hl - cl - 1] == '.';
    }
    return 0;
}

static void cookie_header_for(const char *u, char *out, int cap)
{
    char host[80];
    out[0] = 0;
    url_host(u, host, sizeof(host));
    cookie_lower(host);
    int n = 0;
    for (int i = 0; i < cookie_n; i++) {
        char *tab = cookie_chr(cookie_jar[i], '\t');
        if (!tab) continue;
        *tab = 0;
        int match = cookie_host_match(host, cookie_jar[i]);
        *tab = '\t';
        if (!match) continue;
        const char *pair = tab + 1;
        int pl = (int)strlen(pair);
        if (n + pl + 2 >= cap) break;
        for (int k = 0; k < pl; k++) out[n++] = pair[k];
        out[n++] = ';'; out[n++] = ' ';
    }
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == ';')) n--;
    out[n] = 0;
}

static void cookie_store(const char *u, const char *setval)
{
    char pair[128];
    int i = 0;
    while (setval[i] && setval[i] != ';' && setval[i] != '\r' && setval[i] != '\n' && i < 127) {
        pair[i] = setval[i]; i++;
    }
    pair[i] = 0;
    char *eq = cookie_chr(pair, '=');
    if (!eq || eq == pair) return;                    /* need name=value */
    char name[48];
    int nl = (int)(eq - pair);
    if (nl > 47) nl = 47;
    for (int k = 0; k < nl; k++) name[k] = pair[k];
    name[nl] = 0;

    char host[80];
    url_host(u, host, sizeof(host));
    cookie_lower(host);
    if (!host[0]) return;

    char entry[COOKIE_LEN];
    ksnprintf(entry, sizeof(entry), "%s\t%s", host, pair);

    for (int k = 0; k < cookie_n; k++) {
        char *tab = cookie_chr(cookie_jar[k], '\t');
        if (!tab) continue;
        int same_host = !strcmp(cookie_jar[k], host) && tab == cookie_jar[k] + (int)strlen(host);
        const char *pn = tab + 1;
        int same_name = 1;
        for (int m = 0; m < nl; m++) if (pn[m] != name[m]) { same_name = 0; break; }
        if (same_host && same_name) { strcpy(cookie_jar[k], entry); cookie_save(); return; }
    }
    if (cookie_n < COOKIE_MAX) {
        strcpy(cookie_jar[cookie_n++], entry);
    } else {
        for (int k = 1; k < COOKIE_MAX; k++) strcpy(cookie_jar[k - 1], cookie_jar[k]);
        strcpy(cookie_jar[COOKIE_MAX - 1], entry);
    }
    cookie_save();
}

/* Pull every Set-Cookie line out of the response head. */
static void cookie_harvest(const char *u, const char *resp)
{
    const char *hend = strstr(resp, "\r\n\r\n");
    const char *p = resp;
    int guard = 0;
    while (*p && (!hend || p < hend) && guard++ < 4000) {
        if (ci_starts(p, "set-cookie:")) {
            p += 11;
            while (*p == ' ') p++;
            cookie_store(u, p);
        }
        const char *nl = p;
        while (*nl && *nl != '\n') nl++;
        if (!*nl) break;
        p = nl + 1;
    }
}

static int http_get_c(const char *u, char *out, int max, char *err, int elen)
{
    char ck[400];
    cookie_header_for(u, ck, sizeof(ck));
    net_set_cookie(ck);
    int n = net_http_get(u, out, max, err, elen);
    if (n > 0) cookie_harvest(u, out);
    net_set_cookie("");
    return n;
}

static void nav_to(const char *u, int record, int pos);

static void url_encode(const char *s, char *out, int max)
{
    static const char *hex = "0123456789ABCDEF";
    int n = 0;
    while (*s && n < max - 4) {
        unsigned char c = (unsigned char)*s++;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            out[n++] = (char)c;
        } else {
            out[n++] = '%'; out[n++] = hex[c >> 4]; out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
}

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static int ci_starts(const char *s, const char *w)
{
    while (*w) { if (lower(*s) != lower(*w)) return 0; s++; w++; }
    return 1;
}

static void decode_entity(const char **pp, char *out)
{
    const char *p = *pp;
    if (ci_starts(p, "&amp;"))  { out[0] = '&'; *pp = p + 5; return; }
    if (ci_starts(p, "&lt;"))   { out[0] = '<'; *pp = p + 4; return; }
    if (ci_starts(p, "&gt;"))   { out[0] = '>'; *pp = p + 4; return; }
    if (ci_starts(p, "&quot;")) { out[0] = '"'; *pp = p + 6; return; }
    if (ci_starts(p, "&nbsp;")) { out[0] = ' '; *pp = p + 6; return; }
    if (ci_starts(p, "&#39;"))  { out[0] = '\''; *pp = p + 5; return; }
    out[0] = *p; *pp = p + 1;
}



/* ------------------------------------------------------------------ bilibili */
static const char *find_sub(const char *s, const char *needle)
{
    for (; *s; s++) {
        const char *a = s, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return s;
    }
    return 0;
}

static int hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        int c = (unsigned char)p[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else d = 0;
        v = (v << 4) | d;
    }
    return v;
}

static void put_utf8(char *out, int *n, int max, int cp)
{
    if (cp < 0x80) { if (*n < max - 1) out[(*n)++] = (char)cp; }
    else if (cp < 0x800) {
        if (*n < max - 2) {
            out[(*n)++] = (char)(0xC0 | (cp >> 6));
            out[(*n)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else {
        if (*n < max - 3) {
            out[(*n)++] = (char)(0xE0 | (cp >> 12));
            out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*n)++] = (char)(0x80 | (cp & 0x3F));
        }
    }
}

/* decode one JSON string, starting just after its opening quote */
static void json_string(const char **pp, char *out, int max)
{
    const char *p = *pp;
    int n = 0;
    while (*p && *p != '"' && n < max - 1) {
        if (*p == '\\') {
            p++;
            char c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'r') c = ' ';
            else if (c == 'u') {
                int cp = hex4(p);
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    int lo = hex4(p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                put_utf8(out, &n, max, cp);
                continue;
            }
            out[n++] = c;
        } else {
            out[n++] = *p++;
        }
    }
    if (*p == '"') p++;
    out[n] = 0;
    *pp = p;
}

static int cjk_load(void)
{
    uint32_t sz = 0;
    if (cjk_ready) return 1;
    if (fs_readfile("/www/uni18.bin", cjk, sizeof(cjk), &sz) != 0 || sz < 12) return 0;
    if (cjk[0] != 'U' || cjk[1] != 'N' || cjk[2] != '1' || cjk[3] != '8') return 0;
    cjk_count = *(uint32_t *)(cjk + 4);
    cjk_cell  = *(uint32_t *)(cjk + 8);
    if (cjk_cell != 18 || cjk_count < 100 || cjk_count > 30000) return 0;
    cjk_ready = 1;
    return 1;
}

static const unsigned char *cjk_lookup(int cp)
{
    if (!cjk_ready) return 0;
    uint32_t stride = 4 + cjk_cell * cjk_cell;
    uint32_t lo = 0, hi = cjk_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        uint32_t v = *(uint32_t *)(cjk + 12 + mid * stride);
        if ((uint32_t)cp < v) hi = mid;
        else if ((uint32_t)cp > v) lo = mid + 1;
        else return cjk + 12 + mid * stride + 4;
    }
    return 0;
}

static int utf8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    int cp;
    if (*p < 0x80) { cp = *p; *pp += 1; }
    else if ((*p >> 5) == 0x6 && p[1]) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); *pp += 2; }
    else if ((*p >> 4) == 0xE && p[1] && p[2]) {
        cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); *pp += 3;
    } else if ((*p >> 3) == 0x1E && p[1] && p[2] && p[3]) {
        cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); *pp += 4;
    } else { cp = '?'; *pp += 1; }
    return cp;
}

static void bput(char *dst, int *n, int max, const char *s)
{
    while (*s && *n < max - 1) dst[(*n)++] = *s++;
    dst[*n] = 0;
}

static void btime(char *out, int sec)
{
    if (sec < 0) sec = 0;
    if (sec > 359999) sec = 359999;
    int h = sec / 3600, m = (sec / 60) % 60, s = sec % 60;
    if (h) {
        out[0] = (char)('0' + h / 10); out[1] = (char)('0' + h % 10); out[2] = ':';
        out[3] = (char)('0' + m / 10); out[4] = (char)('0' + m % 10); out[5] = ':';
        out[6] = (char)('0' + s / 10); out[7] = (char)('0' + s % 10); out[8] = 0;
    } else {
        out[0] = (char)('0' + m / 10); out[1] = (char)('0' + m % 10); out[2] = ':';
        out[3] = (char)('0' + s / 10); out[4] = (char)('0' + s % 10); out[5] = 0;
    }
}

static void bili_fetch(void)
{
    char err[80] = "";
    cjk_load();
    int n = net_http_get("http://10.0.2.2:8888/bili-text",
                         raw, sizeof(raw) - 1, err, sizeof(err));
    bili_mode = 1;
    text[0] = 0;
    int op = 0;
    if (n < 0) {
        ksnprintf(status, sizeof(status), "bilibili: %s", err[0] ? err : net_last_error());
        bput(text, &op, sizeof(bili), "BILIBILI\n\nCannot reach api.bilibili.com.\n");
        bput(text, &op, sizeof(bili), err[0] ? err : net_last_error());
        loading = 0;
        return;
    }
    raw[n] = 0;
    {
        const char *pb = find_sub(raw, "BILIBILI TEXT");
        if (!pb) pb = find_sub(page, "BILIBILI TEXT");
        if (!pb) pb = find_sub(bili, "BILIBILI TEXT");
        if (!pb) {
            uint32_t fsz = 0;
            if (fs_readfile("/www/bili.txt", text, PAGE_MAX - 1, &fsz) == 0 && fsz > 0) { text[fsz] = 0; ksnprintf(status, sizeof(status), "bilibili: local snapshot"); loading = 0; return; }
            ksnprintf(status, sizeof(status), "bilibili: no text marker (%d B)", n); loading = 0; return;
        }
        int k = 0; while (pb[k] && k < PAGE_MAX - 1) { text[k] = pb[k]; k++; } text[k] = 0;
        ksnprintf(status, sizeof(status), "bilibili popular: %d bytes", n);
        loading = 0; return;
    }
    bput(text, &op, sizeof(bili), "BILIBILI POPULAR\n");
    bput(text, &op, sizeof(bili), "api.bilibili.com /x/web-interface/popular\n\n");

    const char *p = find_sub(raw, "\"list\":");
    int items = 0;
    if (p) {
        for (int i = 0; i < 20; i++) {
            const char *pt = find_sub(p, "\"title\":");
            if (!pt) break;
            p = pt + 8; while (*p == ' ') p++; if (*p == '"') p++;
            char title[180];
            json_string(&p, title, sizeof(title));

            const char *q = find_sub(p, "\"bvid\":");
            char bvid[32] = "-";
            if (q) { q += 7; while (*q == ' ') q++; if (*q == '"') q++; json_string(&q, bvid, sizeof(bvid)); p = q; }

            const char *r = find_sub(p, "\"duration\":");
            int dur = 0;
            if (r) { r += 11; while (*r >= '0' && *r <= '9') { dur = dur * 10 + (*r - '0'); r++; } }

            char tb[16]; btime(tb, dur);
            char line[280];
            ksnprintf(line, sizeof(line), "%d. %s\n   %s  %s\n", i + 1, title, tb, bvid);
            bput(text, &op, sizeof(bili), line);
            items++;
        }
    }
    if (!items) bput(text, &op, sizeof(bili), "No videos parsed. The API reply was empty or blocked.\n");
    ksnprintf(status, sizeof(status), "bilibili popular: %d videos", items);
    loading = 0;
}

static void bili_render(const char *p, int x, int y, int w, int h)
{
    int line = 0, cx = x, cy = y;
    int wrap = w - 8;
    while (*p) {
        int cp = utf8_next(&p);
        if (cp == '\n') {
            line++; cx = x;
            if (line >= scroll) cy = y + 20;
            continue;
        }
        int cw = cp < 128 ? 8 : 18;
        if (cx + cw > x + wrap) { line++; cx = x; }
        cy = y + (line - scroll) * 20;
        if (line >= scroll && cy + 18 <= y + h) {
            if (cp < 128) {
                if (cp >= 32) gfx_char(cx, cy, (char)cp, C_TEXT);
            } else {
                const unsigned char *g = cjk_lookup(cp);
                if (g) gfx_mask_blit(cx, cy, 18, 18, g, C_TEXT);
                else gfx_char(cx, cy, '?', C_TEXT);
            }
        }
        cx += cw;
    }
}

static char *js_sink;
static int js_sink_pos, js_sink_max;
static void js_out_cb(const char *s, int n)
{
    for (int i = 0; i < n && js_sink_pos < js_sink_max - 1; i++)
        js_sink[js_sink_pos++] = s[i];
    js_sink[js_sink_pos] = 0;
}
static void js_alert_cb(const char *s, int n)
{
    int sl = (int)strlen(status);
    for (int i = 0; i < n && sl < (int)sizeof(status) - 1; i++) {
        char c = s[i];
        if (c == '\n') break;
        status[sl++] = c;
    }
    status[sl] = 0;
}

/* Old inline pass kept as a fallback for scripts the interpreter rejects. */
static void js_exec(const char *p, const char *end, char *out, int *op, int max)
{
    while (p < end) {
        if (ci_starts(p, "document.write") || ci_starts(p, "alert")) {
            int is_alert = ci_starts(p, "alert");
            while (p < end && *p != '(') p++;
            if (p < end) p++;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            while (p < end && (*p == '\'' || *p == '"')) {
                char q = *p++;
                while (p < end && *p != q) {
                    char ch = *p++;
                    if (ch == '\\' && p < end) {
                        ch = *p++;
                        if (ch == 'n') ch = '\n';
                        else if (ch == 't') ch = '\t';
                    }
                    if (is_alert) {
                        int sl = (int)strlen(status);
                        if (sl < (int)sizeof(status) - 2 && ch != '\n')
                            { status[sl] = ch; status[sl + 1] = 0; }
                    } else if (*op < max - 1) {
                        out[(*op)++] = ch;
                    }
                }
                if (p < end && *p == q) p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '+')) p++;
                if (p < end && (*p == '\'' || *p == '"')) continue;
                break;
            }
            while (p < end && *p != ')') p++;
            if (p < end) p++;
        } else p++;
    }
}

static void js_render(const char *src, char *out, int max)
{
    js_set_document(src);
    int op = 0;
    const char *p = src;
    while (*p && op < max - 1) {
        if (ci_starts(p, "<script")) {
            while (*p && *p != '>') p++;
            if (*p) p++;
            const char *body = p;
            while (*p && !ci_starts(p, "</script")) p++;
            js_sink = out; js_sink_pos = op; js_sink_max = max;
            js_run(body, (int)(p - body), js_out_cb, js_alert_cb);
            op = js_sink_pos;
            while (*p && *p != '>') p++;
            if (*p) p++;
            continue;
        }
        out[op++] = *p++;
    }
    out[op] = 0;
}

static int dechunk_body(char *buf, int len)
{
    int op = 0;
    int p = 0;
    while (p + 2 < len) {
        int sz = 0;
        while (p < len && buf[p] != '\r' && buf[p] != '\n') {
            int c = buf[p++], d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;
            sz = sz * 16 + d;
        }
        while (p < len && (buf[p] == '\r' || buf[p] == '\n')) p++;
        if (sz <= 0 || p + sz > len) break;
        for (int i = 0; i < sz && op < PAGE_MAX - 2; i++) buf[op++] = buf[p + i];
        p += sz;
        while (p < len && (buf[p] == '\r' || buf[p] == '\n')) p++;
    }
    buf[op] = 0;
    return op;
}

static void compact_text(void)
{
    int op = 0, nl = 0;
    for (int i = 0; text[i]; i++) {
        if (text[i] == '\n') {
            if (op > 0 && nl == 0) { text[op++] = '\n'; nl = 1; }
        } else {
            text[op++] = text[i];
            nl = 0;
        }
    }
    text[op] = 0;
}

static void html_to_text(const char *src, int wrap)
{
    int op = 0, col = 0, last_space = -1;
    const char *p = src;
    while (*p && op < PAGE_MAX - 2) {
        if (ci_starts(p, "<script")) {
            while (*p && !ci_starts(p, "</script")) p++;
            while (*p && *p != '>') p++;
            if (*p) p++;
            continue;
        }
        if (ci_starts(p, "<style")) {
            while (*p && !ci_starts(p, "</style")) p++;
            while (*p && *p != '>') p++;
            if (*p) p++;
            continue;
        }
        if (*p == '<') {
            const char *t = p + 1;
            while (*t == '/') t++;
            int brk = ci_starts(t, "p") || ci_starts(t, "br") || ci_starts(t, "div")
                   || ci_starts(t, "li") || ci_starts(t, "h1") || ci_starts(t, "h2")
                   || ci_starts(t, "tr") || ci_starts(t, "title");
            while (*p && *p != '>') p++;
            if (*p) p++;
            if (brk) {
                if (col) { text[op++] = '\n'; col = 0; last_space = -1; }
                if (op < PAGE_MAX - 3) { text[op++] = '\n'; }
            }
            continue;
        }
        if (*p == '\r' || *p == '\n' || *p == '\t') {
            if (col) { text[op++] = ' '; col++; }
            p++;
            continue;
        }
        if (*p == ' ') {
            if (col && text[op - 1] != ' ') { last_space = op; text[op++] = ' '; col++; }
            p++;
            continue;
        }
        char ch;
        if (*p == '&') { decode_entity(&p, &ch); }
        else { ch = *p; p++; }
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        text[op++] = ch;
        col++;
        if (col >= wrap) {
            if (last_space > 0) { text[last_space] = '\n'; col = op - last_space - 1; }
            else { text[op++] = '\n'; col = 0; }
            last_space = -1;
        }
        if (op > 4 && text[op - 1] == '\n' && text[op - 2] == '\n' && text[op - 3] == '\n') {
            op -= 1;
        }
    }
    text[op] = 0;
}

static int remote_refresh(const char *path)
{
    char full[640], err[80] = "";
    ksnprintf(full, sizeof(full), "http://10.0.2.2:8888/webview%s", path);
    int n = net_http_get(full, (char *)frame, FRAME_MAX - 1, err, sizeof(err));
    frame_data = 0;
    if (n < 0) {
        ksnprintf(remote_err, sizeof(remote_err), "%s", err[0] ? err : net_last_error());
        return 0;
    }
    char *body = (char *)frame;
    for (int i = 0; i + 3 < n; i++)
        if (frame[i] == '\r' && frame[i+1] == '\n' && frame[i+2] == '\r' && frame[i+3] == '\n') {
            body = (char *)frame + i + 4; break;
        }
    int left = n - (int)(body - (char *)frame);
    if (left < RW * RH * 2) {
        ksnprintf(remote_err, sizeof(remote_err), "short frame %d", left);
        return 0;
    }
    frame_data = (unsigned char *)body;
    frame_w = RW; frame_h = RH;
    remote_err[0] = 0;
    ksnprintf(status, sizeof(status), "网页 UI · Chromium %dx%d 实时渲染", RW, RH);
    return 1;
}

static int remote_try_navigate(void)
{
    char enc[512], path[560];
    frame_scroll = 0;
    remote_err[0] = 0;
    url_encode(url, enc, sizeof(enc));
    ksnprintf(path, sizeof(path), "/view?url=%s", enc);
    if (!remote_refresh(path)) return 0;
    remote_mode = 1;
    loading = 0;
    page_len = 0; page[0] = 0; text[0] = 0; bili_mode = 0;
    return 1;
}

static void remote_after(const char *path)
{
    if (!remote_refresh(path))
        ksnprintf(status, sizeof(status), "webview: %s", remote_err);
}

static void remote_click(int x, int y)
{
    char path[96];
    ksnprintf(path, sizeof(path), "/click?x=%d&y=%d", x, y);
    remote_after(path);
}

static void remote_scroll(int dy)
{
    char path[64];
    ksnprintf(path, sizeof(path), "/scroll?dy=%d", dy);
    remote_after(path);
}

static void remote_key(char c, int special)
{
    char path[128];
    if (special) {
        if (c == 8) ksnprintf(path, sizeof(path), "/key?k=%%7BBS%%7D");
        else ksnprintf(path, sizeof(path), "/key?k=%%7BENTER%%7D");
    } else {
        char in[2], enc[16];
        in[0] = c; in[1] = 0;
        url_encode(in, enc, sizeof(enc));
        ksnprintf(path, sizeof(path), "/key?k=%s", enc);
    }
    remote_after(path);
}

static int url_same(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}

static void hist_persist(void)
{
    char buf[HIST_MAX * 132];
    int n = 0;
    for (int i = 0; i < hist_n; i++) {
        int l = (int)strlen(hist[i]);
        for (int k = 0; k < l && n < (int)sizeof(buf) - 2; k++) buf[n++] = hist[i][k];
        if (n < (int)sizeof(buf) - 1) buf[n++] = '\n';
    }
    buf[n] = 0;
    writefile("/home/user/browser-history.txt", buf, (uint32_t)n);
}

static void hist_load(void)
{
    uint32_t sz = 0;
    char buf[HIST_MAX * 132];
    hist_n = 0; hist_pos = -1;
    if (fs_readfile("/home/user/browser-history.txt", buf, sizeof(buf) - 1, &sz) != 0) return;
    buf[sz] = 0;
    int start = 0;
    for (int i = 0; i <= (int)sz && hist_n < HIST_MAX; i++) {
        if (buf[i] == '\n' || buf[i] == 0) {
            int len = i - start;
            if (len > 0 && len < 128) {
                for (int k = 0; k < len; k++) hist[hist_n][k] = buf[start + k];
                hist[hist_n][len] = 0;
                hist_n++;
            }
            start = i + 1;
            if (buf[i] == 0) break;
        }
    }
    hist_pos = hist_n - 1;
}

static void hist_record(const char *u)
{
    if (incognito || !u || !u[0]) return;
    if (hist_n > 0 && hist_pos == hist_n - 1 && url_same(hist[hist_n - 1], u)) return;
    if (hist_pos >= 0 && hist_pos < hist_n - 1) hist_n = hist_pos + 1;
    if (hist_n >= HIST_MAX) {
        for (int i = 1; i < HIST_MAX; i++) strcpy(hist[i - 1], hist[i]);
        hist_n = HIST_MAX - 1;
    }
    strcpy(hist[hist_n], u);
    hist_n++;
    hist_pos = hist_n - 1;
    hist_persist();
}

static void bm_persist(void)
{
    char buf[BM_MAX * 132];
    int n = 0;
    for (int i = 0; i < bm_n; i++) {
        int l = (int)strlen(bookmarks[i]);
        for (int k = 0; k < l && n < (int)sizeof(buf) - 2; k++) buf[n++] = bookmarks[i][k];
        if (n < (int)sizeof(buf) - 1) buf[n++] = '\n';
    }
    buf[n] = 0;
    writefile("/home/user/browser-bookmarks.txt", buf, (uint32_t)n);
}

static void bm_load(void)
{
    uint32_t sz = 0;
    char buf[BM_MAX * 132];
    bm_n = 0;
    if (fs_readfile("/home/user/browser-bookmarks.txt", buf, sizeof(buf) - 1, &sz) != 0) return;
    buf[sz] = 0;
    int start = 0;
    for (int i = 0; i <= (int)sz && bm_n < BM_MAX; i++) {
        if (buf[i] == '\n' || buf[i] == 0) {
            int len = i - start;
            if (len > 0 && len < 128) {
                for (int k = 0; k < len; k++) bookmarks[bm_n][k] = buf[start + k];
                bookmarks[bm_n][len] = 0;
                bm_n++;
            }
            start = i + 1;
            if (buf[i] == 0) break;
        }
    }
}

static void bm_toggle(void)
{
    int found = -1;
    for (int i = 0; i < bm_n; i++) if (url_same(bookmarks[i], url)) { found = i; break; }
    if (found >= 0) {
        for (int i = found; i < bm_n - 1; i++) strcpy(bookmarks[i], bookmarks[i + 1]);
        bm_n--;
        strcpy(status, "已移除书签");
    } else if (bm_n < BM_MAX) {
        strcpy(bookmarks[bm_n], url);
        bm_n++;
        strcpy(status, "已加入书签");
    } else strcpy(status, "书签已满");
    bm_persist();
}

static void dl_persist(void)
{
    char buf[DL_MAX * 164];
    int n = 0;
    for (int i = 0; i < dl_n; i++) {
        int l = (int)strlen(downloads[i]);
        for (int k = 0; k < l && n < (int)sizeof(buf) - 2; k++) buf[n++] = downloads[i][k];
        if (n < (int)sizeof(buf) - 1) buf[n++] = '\n';
    }
    buf[n] = 0;
    writefile("/home/user/browser-downloads.txt", buf, (uint32_t)n);
}

static void dl_load(void)
{
    uint32_t sz = 0;
    char buf[DL_MAX * 164];
    dl_n = 0;
    if (fs_readfile("/home/user/browser-downloads.txt", buf, sizeof(buf) - 1, &sz) != 0) return;
    buf[sz] = 0;
    int start = 0;
    for (int i = 0; i <= (int)sz && dl_n < DL_MAX; i++) {
        if (buf[i] == '\n' || buf[i] == 0) {
            int len = i - start;
            if (len > 0 && len < 160) {
                for (int k = 0; k < len; k++) downloads[dl_n][k] = buf[start + k];
                downloads[dl_n][len] = 0;
                dl_n++;
            }
            start = i + 1;
            if (buf[i] == 0) break;
        }
    }
}

static void download_current(void)
{
    char path[96], body[256];
    const char *data;
    int n;
    if (dl_n >= DL_MAX) { strcpy(status, "下载列表已满"); return; }
    ksnprintf(path, sizeof(path), "/home/user/download-%d.%s", dl_n + 1,
              remote_mode ? "url" : "html");
    if (remote_mode) {
        ksnprintf(body, sizeof(body), "[InternetShortcut]\nURL=%s\n", url);
        n = (int)strlen(body);
        data = body;
    } else {
        char *body = page;
        int blen = page_len > 0 ? page_len : 0;
        char *he = strstr(page, "\r\n\r\n");
        if (page_len > 0 && !strncmp(page, "HTTP/", 5) && he) {
            body = he + 4;
            blen = page_len - (int)(body - page);
        }
        if (blen > 0 && strstr(page, "Transfer-Encoding: chunked"))
            blen = dechunk_body(body, blen);
        n = blen; data = body;
    }
    if (n > 0 && writefile(path, data, (uint32_t)n) == 0) {
        strcpy(downloads[dl_n], path);
        dl_n++;
        dl_persist();
        ksnprintf(status, sizeof(status), "已下载 %s", path);
    } else strcpy(status, "当前页没有可下载内容");
}

/* ---- local Baidu portal (no host Chromium dependency) ---- */
typedef struct {
    const char *title;
    const char *desc;
    const char *tag;
} baidu_doc_t;

static const baidu_doc_t baidu_docs[] = {
    {"OmerataOS", "自研操作系统、内核、桌面与安装器", "系统"},
    {"MuJS 引擎", "浏览器内的 ES5.1 JavaScript 引擎", "浏览器"},
    {"浏览器历史", "历史、书签、下载与无痕模式", "浏览器"},
    {"QEMU 启动", "OmerataOS 的虚拟机测试参数", "虚拟机"},
    {"32px 中文字库", "高字号中文与原生字形渲染", "界面"},
    {"安装器", "写入 ext4、ESP 与启动校验", "系统"},
    {"ext4 读写", "内核 ext4 分区读写与持久化", "文件系统"},
    {"AHCI / NVMe", "存储控制器与多命名空间支持", "驱动"},
    {"Dock 与窗口", "毛玻璃、窗口动画与快捷方式", "界面"},
    {"Bilibili 文本模式", "宿主文本适配与本地快照回退", "应用"},
};

#define BAIDU_DOC_N ((int)(sizeof(baidu_docs) / sizeof(baidu_docs[0])))
static int baidu_mode, baidu_home = 1, baidu_focus;
static char baidu_q[80];
static int baidu_hit[6], baidu_hit_n;

/* Online Baidu result cards.  The HTML is parsed before html_to_text()
   flattens it, so the visible SERP can stay clickable. */
#define RES_MAX 8
static char res_title[RES_MAX][160];
static char res_url[RES_MAX][256];
static char res_host[RES_MAX][64];
static char res_snip[RES_MAX][200];
static int  res_n, res_scroll, res_detail;
static int  res_vis_from, res_vis_to;
static int  search_view, search_pn;
static int  content_h_local, search_footer_y;
static char search_q[96];
static int  content_top_local;
static int  res_hit_y[RES_MAX];
static int  detail_lx, detail_ly, detail_lw, detail_lh;
static int  detail_btn_y;

static int baidu_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int baidu_contains(const char *hay, const char *needle)
{
    if (!needle[0]) return 1;
    int nl = (int)strlen(needle);
    for (const char *p = hay; *p; p++) {
        int ok = 1;
        for (int i = 0; i < nl; i++) {
            if (!p[i] || baidu_lower((unsigned char)p[i]) != baidu_lower((unsigned char)needle[i])) {
                ok = 0; break;
            }
        }
        if (ok) return 1;
    }
    return 0;
}

static void baidu_enter(void)
{
    baidu_mode = 1; baidu_home = 1; baidu_focus = 1;
    baidu_q[0] = 0; baidu_hit_n = 0;
    loading = 0; fetch_stage = 2; remote_mode = 0; frame_data = 0; page_len = 0;
    strcpy(status, "本地百度 · 无宿主机依赖");
}

static void baidu_search(void)
{
    baidu_focus = 1;
    baidu_hit_n = 0;
    for (int i = 0; i < BAIDU_DOC_N && baidu_hit_n < 6; i++) {
        if (baidu_contains(baidu_docs[i].title, baidu_q) ||
            baidu_contains(baidu_docs[i].desc, baidu_q) ||
            baidu_contains(baidu_docs[i].tag, baidu_q))
            baidu_hit[baidu_hit_n++] = i;
    }
    baidu_home = 0;
    if (!baidu_q[0]) {
        baidu_home = 1;
        strcpy(status, "本地百度 · 输入关键词，回车搜索");
    } else if (baidu_hit_n == 0) {
        ksnprintf(status, sizeof(status), "本地索引没有找到“%s”", baidu_q);
    } else {
        ksnprintf(status, sizeof(status), "本地索引：%d 条结果 · %s", baidu_hit_n, baidu_q);
    }
}

static int baidu_is_search_url(const char *u, char *q, int cap)
{
    const char *p = strstr(u, "wd=");
    if (!p) p = strstr(u, "word=");
    if (!p) return 0;
    p += (p[0] == 'w' && p[1] == 'd') ? 3 : 5;
    int n = 0;
    while (*p && *p != '&' && n < cap - 1) {
        if (*p == '+') q[n++] = ' ';
        else q[n++] = *p;
        p++;
    }
    q[n] = 0;
    return 1;
}


/* ---------- online result parsing ---------- */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void pct_decode(const char *in, char *out, int cap)
{
    int n = 0;
    while (*in && n < cap - 1) {
        if (in[0] == '%' && hexval(in[1]) >= 0 && hexval(in[2]) >= 0) {
            out[n++] = (char)(hexval(in[1]) * 16 + hexval(in[2]));
            in += 3;
        } else if (*in == '+') {
            out[n++] = ' '; in++;
        } else {
            out[n++] = *in++; 
        }
    }
    out[n] = 0;
}

static int ent_decode(const char *s, char *out)
{
    if (!strncmp(s, "&amp;", 5))  { *out = '&';  return 5; }
    if (!strncmp(s, "&quot;", 6)) { *out = '"';  return 6; }
    if (!strncmp(s, "&lt;", 4))   { *out = '<';  return 4; }
    if (!strncmp(s, "&gt;", 4))   { *out = '>';  return 4; }
    if (!strncmp(s, "&#39;", 5))  { *out = '\''; return 5; }
    if (!strncmp(s, "&nbsp;", 6)) { *out = ' ';  return 6; }
    if (s[0] == '&' && s[1] == '#') {
        int v = 0, k = 2;
        if (s[k] == 'x' || s[k] == 'X') { k++; while (hexval(s[k]) >= 0) { v = v * 16 + hexval(s[k]); k++; } }
        else { while (s[k] >= '0' && s[k] <= '9') { v = v * 10 + (s[k] - '0'); k++; } }
        if (s[k] == ';') { *out = (char)(v > 255 ? '?' : v); return k + 1; }
    }
    *out = *s;
    return 1;
}

static void utf8_fix(char *s, int *lenp)
{
    int n = *lenp;
    if (n <= 0) { s[0] = 0; *lenp = 0; return; }
    int k = n - 1, cont = 0;
    while (k >= 0 && ((unsigned char)s[k] & 0xC0) == 0x80) { k--; cont++; }
    if (k >= 0 && ((unsigned char)s[k] & 0xC0) == 0xC0) {
        int need = ((unsigned char)s[k] & 0xF0) == 0xE0 ? 2 :
                   (((unsigned char)s[k] & 0xF8) == 0xF0 ? 3 : 1);
        if (cont < need) n = k;   /* only drop a character cut off at cap */
    }
    s[n] = 0;
    *lenp = n;
}

static void strip_tags(const char *s, const char *end, char *out, int cap);

/* Baidu wraps the visible result title in <!--s-text-->...<!--/s-text-->.
   Copying that segment directly avoids depending on the surrounding
   span nesting, which differs between the WAP and edge templates. */
static void take_title(const char *s, const char *end, char *out, int cap)
{
    const char *st = strstr(s, "<!--s-text-->");
    if (st && st < end) {
        st += 13;
        const char *en = strstr(st, "<!--/s-text-->");
        if (!en || en > end) en = end;
        int n = 0;
        while (st < en && *st && n < cap - 1) {
            char ch; int used = 1;
            if (*st == '&') { used = ent_decode(st, &ch); st += used; }
            else { ch = *st++; }
            out[n++] = ch;
        }
        out[n] = 0;
        utf8_fix(out, &n);
        return;
    }
    strip_tags(s, end, out, cap);
}

/* Remove tags, comments and entities; collapse runs of whitespace. */
static void strip_tags(const char *s, const char *end, char *out, int cap)
{
    int n = 0;
    while (s < end && *s && n < cap - 2) {
        if (!strncmp(s, "<!--", 4)) {
            const char *e = strstr(s, "-->");
            if (!e || e > end) break;
            s = e + 3;
            continue;
        }
        if (!strncmp(s, "<script", 7) || !strncmp(s, "<style", 6)) {
            const char *e = strstr(s, !strncmp(s, "<script", 7) ? "</script>" : "</style>");
            if (!e || e > end) break;
            s = e + (!strncmp(s, "<script", 7) ? 9 : 8);
            continue;
        }
        if (*s == '<') {
            char quote = 0;
            while (s < end && *s) {
                if (*s == '"' || *s == '\'') {
                    if (!quote) quote = *s;
                    else if (quote == *s) quote = 0;
                }
                if (*s == '>' && !quote) { s++; break; }
                s++;
            }
            continue;
        }
        char ch;
        int used = 1;
        if (*s == '&') { used = ent_decode(s, &ch); s += used; }
        else { ch = *s++; }
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        if (ch == ' ') {
            if (n > 0 && out[n-1] != ' ') out[n++] = ' ';
        } else {
            out[n++] = ch;
        }
    }
    while (n > 0 && out[n-1] == ' ') n--;
    utf8_fix(out, &n);
}


/* The edge/WAP template puts the visible abstract inside an
   <!--s-data:{...}--> JSON comment.  Pull the first "text" value out;
   the plain HTML text nodes are often just layout placeholders. */
static void take_snippet(const char *from, const char *end, char *out, int cap)
{
    const char *t = strstr(from, "\"text\":\"");
    if (t && t < end) {
        t += 8;   /* "text":" */
        int n = 0;
        while (t < end && *t && *t != '"' && n < cap - 1) {
            if (*t == '\\') {
                t++;
                char c = *t ? *t++ : 0;
                if (c == 'n' || c == 'r' || c == 't') c = ' ';
                else if (c == 'u') { /* skip \uXXXX */
                    for (int k = 0; k < 4 && t < end && *t; k++) t++;
                    continue;
                }
                out[n++] = c;
            } else {
                out[n++] = *t++;
            }
        }
        out[n] = 0;
        utf8_fix(out, &n);
        return;
    }
    strip_tags(from, end, out, cap);
}

static void url_host(const char *u, char *out, int cap)
{
    const char *p = strstr(u, "://");
    p = p ? p + 3 : u;
    int n = 0;
    while (*p && *p != '/' && *p != '?' && *p != '#' && n < cap - 1) out[n++] = *p++;
    out[n] = 0;
}

static int is_url_stop(char c)
{
    return c == '"' || c == '&' || c == '\\' || c == ' ' || c == '>' || c == '\'' || c == 0;
}

static void parse_baidu_results(const char *html)
{
    res_n = 0;
    const char *p = html;
    while (p && *p && res_n < RES_MAX) {
        p = strstr(p, "<article");
        if (!p) break;
        const char *end = strstr(p, "</article>");
        if (!end) break;

        const char *attr = strstr(p, "data-click-info=");
        if (attr && attr < end) {
            const char *u = attr;
            while (u < end && !(u[0] == 'h' && u[1] == 't' && u[2] == 't' && u[3] == 'p')) u++;
            if (u < end) {
                char raw[260]; int rn = 0;
                while (u < end && !is_url_stop(*u) && rn < (int)sizeof(raw) - 1) raw[rn++] = *u++;
                raw[rn] = 0;
                char tmp[260], dec[260];
                pct_decode(raw, tmp, sizeof(tmp));
                if (strstr(tmp, "%")) pct_decode(tmp, dec, sizeof(dec));
                else strcpy(dec, tmp);
                if (!strncmp(dec, "http", 4)) {
                    const char *h3 = strstr(p, "<h3");
                    if (!h3) h3 = strstr(p, "<H3");
                    if (h3 && h3 < end) {
                        const char *gt = strstr(h3, ">");
                        const char *h3e = strstr(gt ? gt : h3, "</h3>");
                        if (!h3e) h3e = strstr(gt ? gt : h3, "</H3>");
                        if (gt && h3e && h3e < end) {
                            char title[160], snip[200];
                            take_title(gt + 1, h3e, title, sizeof(title));
                            take_snippet(h3e, end, snip, sizeof(snip));
                            if (title[0]) {

                                int dup = 0;
                                for (int j = 0; j < res_n; j++)
                                    if (!strcmp(res_title[j], title)) dup = 1;
                                if (!dup) {
                                    strcpy(res_title[res_n], title);
                                    strcpy(res_url[res_n], dec);
                                    url_host(dec, res_host[res_n], sizeof(res_host[res_n]));
                                    strcpy(res_snip[res_n], snip);
                                    res_n++;
                                }
                            }
                        }
                    }
                }
            }
        }
        p = end + 10;
    }
}

static void open_result(int i)
{
    if (i < 0 || i >= res_n) return;
    res_detail = -1;
    if (!strncmp(res_url[i], "http://", 7)) {
        nav_to(res_url[i], 1, -1);
        return;
    }
    if (strstr(res_url[i], "baidu.com")) {
        nav_to(res_url[i], 1, -1);
        return;
    }
    strcpy(url, res_url[i]);
    url_focus = 1; panel = 0;
    ksnprintf(status, sizeof(status), "外站 HTTPS 需证书链，已填入地址栏");
}

static void result_draw(int x, int y, int w, int h)
{
    char hdr[160];
    ksnprintf(hdr, sizeof(hdr), "百度搜索  “%s”", search_q);
    gfx_text(x + 2, y, hdr, C_TEXT_DIM, 1);
    ksnprintf(hdr, sizeof(hdr), "第 %d 页 · %d 条", search_pn / 10 + 1, res_n);
    gfx_text(x + w - 110, y, hdr, C_TEXT_FAINT, 1);
    gfx_hline(x, y + 24, w, 0xE5E9F0);

    int card = 94;
    int visible = (h - 86) / card;
    if (visible < 1) visible = 1;
    search_footer_y = h - 26;
    int maxscroll = res_n - visible;
    if (maxscroll < 0) maxscroll = 0;
    if (res_scroll > maxscroll) res_scroll = maxscroll;
    if (res_scroll < 0) res_scroll = 0;

    res_vis_from = res_scroll; res_vis_to = res_scroll;
    for (int i = res_scroll; i < res_n; i++) {
        int yy = y + 32 + (i - res_scroll) * card;
        if (yy + card > y + h - 34) break;
        res_hit_y[i] = yy - y;
        res_vis_to = i + 1;
        char num[8];
        ksnprintf(num, sizeof(num), "%d", i + 1);
        gfx_text(x + 2, yy + 2, num, C_TEXT_FAINT, 1);
        gfx_text(x + 22, yy, res_title[i], 0x1A0DAB, 1);
        gfx_hline(x + 22, yy + 20, 44, 0x9AA0E8);
        gfx_text(x + 76, yy + 20, res_host[i], 0x0F7B0F, 1);
        char l1[130], l2[130];
        int sn = (int)strlen(res_snip[i]);
        int a = sn > 110 ? 110 : sn;
        int b = sn > 220 ? 220 : sn;
        for (int k = 0; k < a; k++) l1[k] = res_snip[i][k];
        l1[a] = 0;
        int m = 0;
        for (int k = a; k < b; k++) l2[m++] = res_snip[i][k];
        l2[m] = 0;
        gfx_text(x + 22, yy + 38, l1, C_TEXT, 1);
        gfx_text(x + 22, yy + 56, l2, C_TEXT, 1);
        gfx_hline(x, yy + 84, w, 0xE5E9F0);
    }

    gfx_text(x + 2, y + h - 26, "‹ 上一页", search_pn > 0 ? C_ACCENT : C_TEXT_FAINT, 1);
    gfx_text(x + 92, y + h - 26, "下一页 ›", C_ACCENT, 1);
    gfx_text(x + w - 210, y + h - 26, "点击结果查看详情", C_TEXT_FAINT, 1);
}


static void detail_draw(int x, int y, int w, int h)
{
    if (res_detail < 0 || res_detail >= res_n) return;
    int dx = x + 24, dy = y + 16, dw = w - 48, dh = h - 70;
    if (dw < 200) dw = 200;
    if (dh < 180) dh = 180;
    detail_lx = 34;
    detail_ly = content_top_local + 16;
    detail_lw = dw;
    detail_lh = dh;
    detail_btn_y = detail_ly + dh - 36;

    gfx_rrect(dx, dy, dw, dh, 12, 0xF9FAFD);
    gfx_border_aa(dx, dy, dw, dh, 12, 0x9DB7E8, 220);
    gfx_text(dx + 18, dy + 14, "搜索结果详情", C_TEXT_FAINT, 1);
    gfx_set_clip(dx + 10, dy + 30, dw - 20, 28);
    gfx_text(dx + 18, dy + 38, res_title[res_detail], 0x1A0DAB, 1);
    gfx_reset_clip();
    gfx_text(dx + 18, dy + 62, res_host[res_detail], 0x0F7B0F, 1);
    gfx_set_clip(dx + 10, dy + 74, dw - 20, 36);
    gfx_text(dx + 18, dy + 76, res_url[res_detail], 0x4E6EF2, 1);
    gfx_reset_clip();
    gfx_set_clip(dx + 10, dy + 100, dw - 20, dh - 150);
    {
        char a[120], b[120];
        int sn = (int)strlen(res_snip[res_detail]);
        int cut = sn > 120 ? 120 : sn;
        for (int k = 0; k < cut; k++) a[k] = res_snip[res_detail][k];
        a[cut] = 0;
        int m = 0;
        for (int k = cut; k < sn && m < 119; k++) b[m++] = res_snip[res_detail][k];
        b[m] = 0;
        gfx_text(dx + 18, dy + 112, a, C_TEXT, 1);
        gfx_text(dx + 18, dy + 130, b, C_TEXT, 1);
    }
    gfx_reset_clip();

    int by = dy + dh - 40;
    gfx_rrect(dx + 18, by, 68, 26, 7, C_ACCENT);
    gfx_text(dx + 34, by + 5, "打开", 0xFFFFFF, 1);
    gfx_rrect(dx + 94, by, 68, 26, 7, 0xEEF1F6);
    gfx_text(dx + 110, by + 5, "复制", C_TEXT_DIM, 1);
    gfx_rrect(dx + 170, by, 68, 26, 7, 0xEEF1F6);
    gfx_text(dx + 186, by + 5, "返回", C_TEXT_DIM, 1);
}

static void search_next(void)
{
    char enc[160], u[300];
    url_encode(search_q, enc, sizeof(enc));
    ksnprintf(u, sizeof(u), "https://m.baidu.com/s?wd=%s&pn=%d", enc, search_pn + 10);
    nav_to(u, 0, -1);
}
static void search_prev(void)
{
    if (search_pn <= 0) return;
    char enc[160], u[300];
    int pn = search_pn - 10; if (pn < 0) pn = 0;
    url_encode(search_q, enc, sizeof(enc));
    ksnprintf(u, sizeof(u), "https://m.baidu.com/s?wd=%s&pn=%d", enc, pn);
    nav_to(u, 0, -1);
}

static void baidu_draw(int x, int y, int w, int h)
{
    int cx = x + w / 2;
    gfx_fill(x, y, w, h, 0xFFFFFF);
    gfx_text(cx - 40, y + 24, "Bai", 0x2319DC, 2);
    gfx_text(cx + 8, y + 24, "du", 0xE10600, 2);
    gfx_text(cx - 16, y + 62, "百度", 0x30343C, 1);

    int bx = cx - 260, by = y + 108, bw = 520, bh = 44;
    gfx_rrect(bx, by, bw, bh, 10, 0xF7F8FA);
    gfx_border_aa(bx, by, bw, bh, 10, baidu_focus ? 0x4E6EF2 : 0xD0D4DC, 220);
    const char *shown = baidu_q[0] ? baidu_q : "百度一下，输入关键词，回车本地搜索";
    gfx_text(bx + 18, by + 14, shown, baidu_q[0] ? 0x222222 : 0x9AA0A6, 1);
    if (baidu_focus && baidu_q[0]) {
        int tw = (int)strlen(baidu_q) * 8;
        if (tw < bw - 100) gfx_fill(bx + 18 + tw + 1, by + 14, 1, 16, 0x30343C);
    }
    gfx_rrect(bx + bw - 78, by + 6, 68, 32, 8, 0x4E6EF2);
    gfx_text(bx + bw - 58, by + 14, "搜索", 0xFFFFFF, 1);

    if (baidu_home) {
        gfx_text(cx - 260, y + 190, "热门本地搜索", 0x70757A, 1);
        for (int i = 0; i < 6; i++) {
            int col = i % 2, row = i / 2;
            int hx = cx - 260 + col * 270;
            int hy = y + 216 + row * 30;
            gfx_text(hx, hy, baidu_docs[i].title, 0x4E6EF2, 1);
        }
    } else {
        gfx_text(cx - 260, y + 190, "本地搜索结果", 0x70757A, 1);
        if (!baidu_hit_n) {
            gfx_text(cx - 260, y + 222, "没有匹配的本地条目。试试 OmerataOS、MuJS、QEMU。", 0x70757A, 1);
        }
        for (int i = 0; i < baidu_hit_n && i < 4; i++) {
            const baidu_doc_t *d = &baidu_docs[baidu_hit[i]];
            int ry = y + 216 + i * 54;
            gfx_text(cx - 260, ry, d->title, 0x4E6EF2, 1);
            gfx_text(cx - 260, ry + 18, d->desc, 0x30343C, 1);
            gfx_text(cx - 260, ry + 34, d->tag, 0x1A73E8, 1);
        }
    }
    gfx_text(cx - 260, y + h - 28, "本地百度 · 离线索引 · 不依赖宿主机", 0x9AA0A6, 1);
}

static void nav_to(const char *u, int record, int pos)
{
    if (u && u[0]) strcpy(url, u);
    nav_suppress = record ? 0 : 1;
    if (pos >= 0) hist_pos = pos;
    browser_start();
    nav_suppress = 0;
    panel = 0;
}

static void browser_start(void)
{
    /* /path and file:///path open a local ext4 file instead of the network. */
    local_mode = 0;
    if (ci_starts(url, "file://")) {
        char tmp[512];
        strcpy(tmp, url + 7);
        strcpy(url, tmp);
    }
    if (url[0] == '/') {
        local_mode = 1;
    }
    /* A bare word is a search query; a bare host gets HTTPS by default. */
    int scheme = 0, dots = 0;
    for (int i = 0; url[i]; i++) {
        if (url[i] == ':' && url[i+1] == '/' && url[i+2] == '/') scheme = 1;
        if (url[i] == '.') dots = 1;
    }
    if (!scheme && !local_mode) {
        if (!url[0]) strcpy(url, "https://m.baidu.com/");
        else if (dots) {
            char tmp[512];
            ksnprintf(tmp, sizeof(tmp), "https://%s", url);
            strcpy(url, tmp);
        } else {
            char enc[200], tmp[512];
            url_encode(url, enc, sizeof(enc));
            ksnprintf(tmp, sizeof(tmp), "https://m.baidu.com/s?wd=%s", enc);
            strcpy(url, tmp);
        }
    }
    if (!incognito && !nav_suppress) hist_record(url);
    loading = 1; fetch_stage = 0; scroll = 0; page_len = 0;
    search_view = 0; res_n = 0; res_detail = -1; res_scroll = 0;
    bili_mode = 0; bili[0] = 0;
    remote_mode = 0;
    frame_data = 0;
    strcpy(status, local_mode ? "正在读取本地文件 ..." : "正在连接 ...");
    page[0] = 0;
    if (tab_cur >= 0 && tab_cur < TAB_MAX) strcpy(tab_url[tab_cur], url);
}

static void browser_fetch(void)
{
    char err[64] = "";
    fetch_stage = 2;
    if (local_mode) {
        uint32_t sz = 0;
        if (fs_readfile(url, page, RAW_MAX - 1, &sz) != 0) {
            loading = 0;
            ksnprintf(status, sizeof(status), "打不开本地文件：%s", url);
            return;
        }
        page[sz] = 0;
        page_len = (int)sz;
        {
            char *he = strstr(page, "\r\n\r\n");
            if (page_len > 5 && !strncmp(page, "HTTP/", 5) && he) {
                char *body = he + 4;
                int blen = page_len - (int)(body - page);
                if (blen > 0 && strstr(page, "Transfer-Encoding: chunked"))
                    blen = dechunk_body(body, blen);
                for (int k = 0; k < blen; k++) page[k] = body[k];
                page[blen] = 0;
                page_len = blen;
            }
        }
        html_to_text(page, 84);
        loading = 0;
        ksnprintf(status, sizeof(status), "本地文件 · %d bytes · Enter/地址栏可继续导航", page_len);
        return;
    }
    if (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8)) {
        /* Prefer the host Chromium bridge: real HTML/CSS/JS rendered UI.
           When the bridge is not running, fall through to the native
           TLS/HTTP + text renderer below. */
        if (remote_try_navigate()) {
            search_view = 0; baidu_mode = 0; res_detail = -1; res_n = 0;
            return;
        }
        remote_mode = 0; frame_data = 0;
    }
    if (strstr(url, "baidu.com") && !strncmp(url, "https://", 8)) {
        char err[64] = "";
        char fetch_url[320];
        char q[96], enc[160];
        int is_search = 0, pn = 0;
        search_view = 0; res_n = 0; res_detail = -1; res_scroll = 0;
        if (baidu_is_search_url(url, q, sizeof(q))) {
            is_search = 1;
            const char *pp = strstr(url, "pn=");
            if (pp) { pp += 3; while (*pp >= '0' && *pp <= '9') pn = pn * 10 + (*pp++ - '0'); }
            strcpy(search_q, q); search_pn = pn;
            url_encode(q, enc, sizeof(enc));
            ksnprintf(fetch_url, sizeof(fetch_url),
                      "http://m.baidu.com/from=0/s?word=%s&rsv_bp=0&pn=%d", enc, pn);
        } else {
            strcpy(fetch_url, url);
        }
        page_len = http_get_c(fetch_url, page, is_search ? 340000 : RAW_MAX - 1, err, sizeof(err));
        if (page_len > 0) {
            page[page_len] = 0;
            char *scan = page;
            while (scan < page + page_len && scan[0] == 0) scan++;
            char *resp = strstr(scan, "HTTP/");
            if (!resp) resp = strstr(page, "HTTP/");
            if (!resp) resp = scan;
            char *body = 0;
            if (strstr(resp, "HTTP/")) {
                body = strstr(resp, "\r\n\r\n");
                if (body) body += 4;
            }
            if (!body) body = strstr(resp, "<!DOCTYPE");
            if (!body) body = strstr(resp, "<body");
            if (!body) body = strstr(resp, "<html");
            if (!body) body = resp;
            if (strstr(resp, "Transfer-Encoding: chunked") || strstr(resp, "transfer-encoding: chunked")) {
                dechunk_body(body, page_len - (int)(body - page));
            }
            parse_baidu_results(body);
            search_view = is_search && res_n > 0;
            html_to_text(body, 84);
            compact_text();
            baidu_mode = 0; baidu_home = 0; baidu_focus = 0;
            loading = 0; remote_mode = 0; frame_data = 0;
            char dec[40];
            dec_badge(resp, dec, sizeof(dec));
            if (is_search)
                ksnprintf(status, sizeof(status), "百度搜索 · guest 直连 · %d 条结果 · %d bytes%s", res_n, page_len, dec);
            else
                ksnprintf(status, sizeof(status), "百度 TLS · guest 直连 443 · %d bytes%s", page_len, dec);
            return;
        }
        ksnprintf(status, sizeof(status), "百度 TLS 失败（%s）", err[0] ? err : net_last_error());
        loading = 0; remote_mode = 0;
        return;
    }
    if (strstr(url, "baidu.com")) {
        char err[64] = "";
        char direct[320] = "http://m.baidu.com";
        char q[96], enc[160];
        int is_search = 0, pn = 0;
        search_view = 0; res_n = 0; res_detail = -1; res_scroll = 0;
        if (baidu_is_search_url(url, q, sizeof(q))) {
            is_search = 1;
            const char *pp = strstr(url, "pn=");
            if (pp) { pp += 3; while (*pp >= '0' && *pp <= '9') pn = pn * 10 + (*pp++ - '0'); }
            strcpy(search_q, q); search_pn = pn;
            url_encode(q, enc, sizeof(enc));
            ksnprintf(direct, sizeof(direct),
                      "http://m.baidu.com/from=0/s?word=%s&rsv_bp=0&pn=%d", enc, pn);
        }
        page_len = http_get_c(direct, page, is_search ? 340000 : RAW_MAX - 1, err, sizeof(err));
        if (page_len > 0) {
            page[page_len] = 0;
            /* Find the HTML document directly instead of assuming a
               particular header terminator; m.baidu has a long header. */
            char *scan = page;
            while (scan < page + page_len && scan[0] == 0) scan++;
            char *resp = strstr(scan, "HTTP/");
            if (!resp) resp = strstr(page, "HTTP/");
            if (!resp) resp = scan;
            char *body = 0;
            if (strstr(resp, "HTTP/")) {
                body = strstr(resp, "\r\n\r\n");
                if (body) body += 4;
            }
            if (!body) body = strstr(resp, "<!DOCTYPE");
            if (!body) body = strstr(resp, "<body");
            if (!body) body = strstr(resp, "<BODY");
            if (!body) body = strstr(resp, "<html");
            if (!body) body = strstr(resp, "<HTML");
            if (!body) body = resp;
            /* Keep the real HTML text path: Baidu's own inline scripts
               are SPA bootstrap code and would replace the whole page. */
            parse_baidu_results(body);
            search_view = is_search && res_n > 0;
            html_to_text(body, 84);
            compact_text();
            baidu_mode = 0; baidu_home = 0; baidu_focus = 0;
            loading = 0; remote_mode = 0; frame_data = 0;
            ksnprintf(status, sizeof(status), "百度搜索 · guest 直连 · %d 条结果 · %d bytes", res_n, page_len);
            return;
        }
        baidu_enter();
        ksnprintf(status, sizeof(status), "在线百度失败（%s）· 已切本地页", err[0] ? err : net_last_error());
        return;
    }
    if (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8)) {
        char err[96] = "";
        char cur[512];
        int final_code = 0;
        search_view = 0; res_n = 0; res_detail = -1;
        urlinit(url, cur, sizeof(cur));
        for (int hop = 0; hop < 5; hop++) {
            page_len = http_get_c(cur, page, RAW_MAX - 1, err, sizeof(err));
            if (page_len <= 0) break;
            page[page_len] = 0;
            final_code = resp_code(page);
            char loc[512];
            if ((final_code == 301 || final_code == 302 || final_code == 303 ||
                 final_code == 307 || final_code == 308) &&
                header_value(page, "location:", loc, sizeof(loc))) {
                char next[512];
                urljoin(cur, loc, next, sizeof(next));
                if (!next[0] || !strcmp(next, cur)) break;
                urlinit(next, cur, sizeof(cur));
                continue;
            }
            break;
        }
        if (page_len > 0) {
            page[page_len] = 0;
            char *resp = strstr(page, "HTTP/");
            char *body = resp ? strstr(resp, "\r\n\r\n") : 0;
            if (body) body += 4;
            else body = strstr(page, "<!DOCTYPE");
            if (!body) body = strstr(page, "<html");
            if (!body) body = page;
            if (strstr(resp ? resp : page, "Transfer-Encoding: chunked") ||
                strstr(resp ? resp : page, "transfer-encoding: chunked"))
                dechunk_body(body, page_len - (int)(body - page));
            urlinit(cur, url, sizeof(url));
            html_to_text(body, 84);
            compact_text();
            baidu_mode = 0; loading = 0; remote_mode = 0; frame_data = 0;
            char dec[40];
            dec_badge(resp ? resp : page, dec, sizeof(dec));
            if (cookie_n)
                ksnprintf(status, sizeof(status), "%s 外站 · guest 直连 · %d · %d bytes%s · Cookie %d",
                          !strncmp(cur, "https://", 8) ? "HTTPS" : "HTTP", final_code, page_len, dec, cookie_n);
            else
                ksnprintf(status, sizeof(status), "%s 外站 · guest 直连 · %d · %d bytes%s",
                          !strncmp(cur, "https://", 8) ? "HTTPS" : "HTTP", final_code, page_len, dec);
            return;
        }
        loading = 0; remote_mode = 0;
        ksnprintf(status, sizeof(status), "外站失败：%s（HTTP %d）", err[0] ? err : net_last_error(), final_code);
        return;
    }
    if (!strncmp(url, "local://", 8)) {
        char path[140];
        uint32_t sz = 0;
        strcpy(path, url + 8);
        if (fs_readfile(path, page, RAW_MAX - 1, &sz) == 0) {
            page_len = (int)sz;
            page[page_len] = 0;
            ksnprintf(status, sizeof(status), "loaded %d bytes from %s", page_len, url);
            js_render(page, jsout, PAGE_MAX);
            html_to_text(jsout, 84);
            loading = 0;
            return;
        }
        loading = 0;
        ksnprintf(status, sizeof(status), "cannot open %s", path);
        return;
    }
    page_len = http_get_c(url, page, RAW_MAX - 1, err, sizeof(err));
    if (page_len < 0) {
        loading = 0;
        ksnprintf(status, sizeof(status), "error: %s", err[0] ? err : net_last_error());
        return;
    }
    page[page_len] = 0;
    char *body = page;
    int hdr = 1;
    for (int i = 0; i + 3 < page_len; i++)
        if (page[i] == '\r' && page[i + 1] == '\n' && page[i + 2] == '\r' && page[i + 3] == '\n') {
            page[i] = 0;
            body = page + i + 4;
            hdr = 0;
            break;
        }
    if (hdr) body = page;
    int ok = 1;
    for (int i = 0; page[i] && i < 20; i++)
        if (page[i] == '2' && page[i + 1] == '0' && page[i + 2] == '0') { ok = 1; break; }
    if (!ok) ksnprintf(status, sizeof(status), "server said: %.40s", page);
    else ksnprintf(status, sizeof(status), "loaded %d bytes from %s", page_len, url);
    js_render(body, jsout, PAGE_MAX);
    html_to_text(jsout, 84);
    loading = 0;
}

static void browser_draw(int x, int y, int w, int h)
{
    if (loading && fetch_stage == 0) { fetch_stage = 1; gui_invalidate_after(); }
    else if (loading && fetch_stage == 1) browser_fetch();

    gfx_fill(x, y, w, h, 0xFFFFFF);
    gfx_text(x + 12, y + 6, "BROWSER", C_ACCENT, 1);
    gfx_text(x + 76, y + 6, "<", C_TEXT_DIM, 1);
    gfx_text(x + 96, y + 6, ">", C_TEXT_DIM, 1);
    if (panel == 1) gfx_text(x + 124, y + 6, "历史", C_ACCENT, 1);
    else gfx_text(x + 124, y + 6, "历史", C_TEXT_FAINT, 1);
    if (panel == 2) gfx_text(x + 176, y + 6, "书签", C_ACCENT, 1);
    else gfx_text(x + 176, y + 6, "书签", C_TEXT_FAINT, 1);
    if (panel == 3) gfx_text(x + 228, y + 6, "下载", C_ACCENT, 1);
    else gfx_text(x + 228, y + 6, "下载", C_TEXT_FAINT, 1);
    if (incognito) gfx_text(x + 280, y + 6, "无痕", 0x8E44AD, 1);
    else gfx_text(x + 280, y + 6, "无痕", C_TEXT_FAINT, 1);
    gfx_text(x + 332, y + 6, "百度", baidu_mode ? C_ACCENT : C_TEXT_FAINT, 1);
    {
        char tb[32];
        ksnprintf(tb, sizeof(tb), "标签 %d/%d", tab_cur + 1, tab_n);
        gfx_text(x + w - 96, y + 6, tb, panel == 4 ? C_ACCENT : C_TEXT_FAINT, 1);
    }

    int fy = y + 28, fh = 26;
    gfx_rrect(x + 12, fy, w - 196, fh, 7, 0xF1F3F8);
    gfx_border_aa(x + 12, fy, w - 196, fh, 7, 0xCFD7E3, 200);
    gfx_text(x + 20, fy + 5, url, C_TEXT, 1);
    gfx_rrect(x + w - 176, fy, 64, fh, 7, 0x30343C);
    gfx_text(x + w - 164, fy + 5, "BILI", 0xFFFFFF, 1);
    gfx_rrect(x + w - 108, fy, 88, fh, 7, C_ACCENT);
    gfx_text(x + w - 90, fy + 5, "Go", 0xFFFFFF, 1);

    int sy = fy + fh + 4;
    gfx_text(x + 14, sy, status, C_TEXT_FAINT, 1);
    gfx_hline(x + 12, sy + 18, w - 24, 0xE5E9F0);

    int top = sy + 26 - y;   /* client-relative */
    if (top < 0) top = 0;
    if (find_mode) top += 28;   /* keep the find bar from covering line 1 */
    content_top_local = top;
    content_h_local = h - top - 8;
    int lines = (h - top - 10) / 18;
    int start = scroll;
    int n = 0, ln = 0;
    int tx = x + 14;
    int ty = y + top;
    gfx_set_clip(x + 10, y + top, w - 20, h - top - 8);

    if (search_view && !loading) {
        result_draw(x + 10, ty, w - 20, h - top - 8);
    } else if (baidu_mode) {
        baidu_draw(x + 10, ty, w - 20, h - top - 8);
    } else if (loading) {
        gfx_text(tx, ty, fetch_stage == 0 ? "正在加载 ..." : "正在读取 ...", C_TEXT_DIM, 1);
    } else if (remote_mode && frame_data) {
        int vh = h - top - 8;
        if (vh > frame_h) vh = frame_h;
        if (vh < 8) vh = 8;
        gfx_blit_rgb565((const uint16_t *)frame_data, frame_w, vh, x + 10, y + top);
    } else if (bili_mode) {
        bili_render(text, x + 14, y + top, w - 24, h - top - 8);
    } else {
        int line = 0, i = 0;
        while (text[i] && line < start) {
            if (text[i] == '\n') line++;
            i++;
        }
        if (!text[0] && !loading) {
            gfx_text(tx, ty + 8, "空白标签", C_TEXT, 1);
            gfx_text(tx, ty + 34, "输入地址回车打开；Ctrl+T 新建标签，Ctrl+F 页内查找，Ctrl+S 保存当前页。",
                     C_TEXT_DIM, 1);
            gfx_text(tx, ty + 56, "地址栏也可以直接输入 /home/user/xxx.html 打开本地文件。", C_TEXT_FAINT, 1);
        }
        while (text[i] && n < lines) {
            char lbuf[256];
            int k = 0;
            while (text[i] && text[i] != '\n' && k < 250) lbuf[k++] = text[i++];
            lbuf[k] = 0;
            if (text[i] == '\n') i++;
            if (k > 0) {
                if (find_mode && find_q[0] && ci_find(lbuf, find_q) >= 0)
                    gfx_fill(tx - 4, ty - 3, w - 30, 18, 0xFFF2AE);
                gfx_text(tx, ty, lbuf, C_TEXT, 1);
            }
            ty += 18; n++;
        }
    }
    gfx_reset_clip();

    if (find_mode) {
        int fy = y + top - 28;
        char fb[192];
        gfx_fill(x + 10, fy, w - 20, 28, 0xFFF9E0);
        gfx_hline(x + 10, fy + 27, w - 20, 0xEAD9A8);
        ksnprintf(fb, sizeof(fb), "查找: %s   %d/%d", find_q, find_cur, find_hits);
        gfx_text(x + 18, fy + 7, fb, C_TEXT, 1);
        gfx_text(x + w - 210, fy + 7, "Enter 下一个  Ctrl+Z 上一个  Esc 关闭", C_TEXT_FAINT, 1);
    }

    if (res_detail >= 0) detail_draw(x + 10, ty, w - 20, h - top - 8);

    if (panel) {
        int px = x + 14, py = y + 92, pw = w - 28;
        gfx_fill(px, py, pw, h - 112, 0xFFFFFF);
        gfx_hline(px, py + 24, pw, 0xE5E9F0);
        if (panel == 1) {
            gfx_text(px + 4, py + 4, incognito ? "历史（无痕模式不记录）" : "历史记录", C_TEXT, 1);
            for (int i = 0; i < hist_n && i < 9; i++) {
                int ry = py + 34 + i * 24;
                if (i == hist_pos) gfx_fill(px + 2, ry - 3, pw - 4, 22, 0xEDF5FF);
                gfx_text(px + 8, ry, hist[i], C_TEXT_DIM, 1);
            }
            if (!hist_n) gfx_text(px + 8, py + 40, "还没有历史记录", C_TEXT_FAINT, 1);
        } else if (panel == 2) {
            gfx_text(px + 4, py + 4, "书签", C_TEXT, 1);
            gfx_text(px + pw - 120, py + 4, "[ 收藏当前 ]", C_ACCENT, 1);
            for (int i = 0; i < bm_n && i < 9; i++)
                gfx_text(px + 8, py + 34 + i * 24, bookmarks[i], C_TEXT_DIM, 1);
            if (!bm_n) gfx_text(px + 8, py + 40, "书签为空，点上方收藏当前页", C_TEXT_FAINT, 1);
        } else if (panel == 3) {
            gfx_text(px + 4, py + 4, "下载", C_TEXT, 1);
            gfx_text(px + pw - 140, py + 4, "[ 下载当前 ]", C_ACCENT, 1);
            for (int i = 0; i < dl_n && i < 9; i++)
                gfx_text(px + 8, py + 34 + i * 24, downloads[i], C_TEXT_DIM, 1);
            if (!dl_n) gfx_text(px + 8, py + 40, "还没有下载", C_TEXT_FAINT, 1);
        } else {
            char th[128];
            gfx_text(px + 4, py + 4, "标签页 · Ctrl+T 新建 / Ctrl+W 关闭 / Tab 切换", C_TEXT, 1);
            for (int i = 0; i < tab_n; i++) {
                int ry = py + 34 + i * 24;
                if (i == tab_cur) gfx_fill(px + 2, ry - 3, pw - 4, 22, 0xEDF5FF);
                ksnprintf(th, sizeof(th), "%d. %s", i + 1, tab_url[i][0] ? tab_url[i] : "(空白标签)");
                gfx_text(px + 8, ry, th, i == tab_cur ? C_ACCENT : C_TEXT_DIM, 1);
                gfx_text(px + pw - 26, ry, "x", C_TEXT_FAINT, 1);
            }
        }
    }

    if (!search_view && res_detail < 0) {
        if (remote_mode && frame_data)
            gfx_text(x + w - 396, y + h - 22,
                     "Click/Wheel page  Esc address  Ctrl+R reload",
                     C_TEXT_FAINT, 1);
        else
            gfx_text(x + w - 396, y + h - 22,
                     "Enter load  Ctrl+F find  Ctrl+T tab  Ctrl+S save",
                     C_TEXT_FAINT, 1);
    }
}

static void tab_switch(int i)
{
    if (i < 0 || i >= tab_n) return;
    tab_sync();
    tab_cur = i;
    strcpy(url, tab_url[i]);
    scroll = tab_scroll[i];
    panel = 0;
    if (url[0]) { browser_start(); scroll = tab_scroll[i]; }
    else {
        loading = 0; remote_mode = 0; local_mode = 0;
        page[0] = 0; page_len = 0; text[0] = 0;
        strcpy(status, "空白标签 · 输入地址后回车");
    }
}

static void tab_new(void)
{
    tab_sync();
    if (tab_n >= TAB_MAX) { strcpy(status, "标签已满（最多 6 个）"); return; }
    tab_cur = tab_n++;
    tab_url[tab_cur][0] = 0;
    tab_scroll[tab_cur] = 0;
    url[0] = 0;
    scroll = 0; page[0] = 0; page_len = 0; text[0] = 0;
    loading = 0; remote_mode = 0; local_mode = 0;
    url_focus = 1; baidu_focus = 0; panel = 0;
    strcpy(status, "新标签 · 输入地址后回车");
}

static void tab_close(int i)
{
    if (i < 0 || i >= tab_n) return;
    if (tab_n == 1) {                       /* last tab: fall back to home */
        tab_url[0][0] = 0; tab_scroll[0] = 0;
        strcpy(url, "https://m.baidu.com/");
        browser_start();
        return;
    }
    for (int k = i; k < tab_n - 1; k++) {
        strcpy(tab_url[k], tab_url[k + 1]);
        tab_scroll[k] = tab_scroll[k + 1];
    }
    tab_n--;
    if (tab_cur >= tab_n) tab_cur = tab_n - 1;
    tab_skip_sync = 1;
    tab_switch(tab_cur);
    tab_skip_sync = 0;
}

static void browser_key(char c)
{
    if (c == 4) { bm_toggle(); return; }       /* Ctrl+D */
    if (c == 18) { browser_start(); return; }  /* Ctrl+R reload */
    if (c == 20) { tab_new(); return; }        /* Ctrl+T new tab */
    if (c == 23) { tab_close(tab_cur); return; } /* Ctrl+W close tab */
    if (c == 9) { tab_switch((tab_cur + 1) % tab_n); return; } /* Tab: next tab */
    if (c == 19) { download_current(); return; } /* Ctrl+S save page */
    if (c == 6) {                              /* Ctrl+F find in page */
        find_mode = 1; find_q[0] = 0; find_hits = 0; find_cur = 0; find_pos = -1;
        return;
    }
    if (find_mode) {
        if (c == 27) { find_mode = 0; return; }
        if (c == 13 || c == 10) { find_step(1); return; }
        if (c == 26) { find_step(-1); return; }   /* Ctrl+Z: previous hit */
        if (c == 8) {
            int n = (int)strlen(find_q);
            if (n) find_q[n - 1] = 0;
            find_build();
            return;
        }
        if (c >= 32 && c < 127) {
            int n = (int)strlen(find_q);
            if (n < (int)sizeof(find_q) - 1) { find_q[n] = c; find_q[n + 1] = 0; find_build(); }
        }
        return;
    }
    if (baidu_mode && baidu_focus) {
        if (c == 8) { int n = (int)strlen(baidu_q); if (n) baidu_q[n - 1] = 0; return; }
        if (c == 13 || c == 10) { baidu_search(); return; }
        if (c == 27) { baidu_focus = 0; return; }
        if (c >= 32 && c < 127) {
            int n = (int)strlen(baidu_q);
            if (n < (int)sizeof(baidu_q) - 1) { baidu_q[n] = c; baidu_q[n + 1] = 0; }
        }
        return;
    }
    if (remote_mode && frame_data && !url_focus) {
        if (c == 27) { url_focus = 1; return; }
        if (c == 8) { remote_key(c, 1); return; }
        if (c == 13 || c == 10) { remote_key(c, 1); return; }
        if (c >= 32 && c < 127) { remote_key(c, 0); return; }
        return;
    }
    if (c == 13 || c == 10) { browser_start(); return; }
    if (c == 8) {
        int n = (int)strlen(url);
        if (n) url[n - 1] = 0;
        return;
    }
    if (c >= 32 && c < 127) {
        int n = (int)strlen(url);
        if (n < (int)sizeof(url) - 1) { url[n] = c; url[n + 1] = 0; }
    }
    if (c == 0x1B) return;
}

static void browser_click(int x, int y)
{
    if (res_detail >= 0) {
        if (y >= detail_btn_y && y <= detail_btn_y + 26) {
            if (x >= detail_lx + 18 && x <= detail_lx + 86) { open_result(res_detail); return; }
            if (x >= detail_lx + 94 && x <= detail_lx + 162) {
                clip_set(res_url[res_detail]);
                strcpy(status, "链接已复制到剪贴板");
                return;
            }
            if (x >= detail_lx + 170 && x <= detail_lx + 238) { res_detail = -1; return; }
        }
        return;
    }

    if (search_view && !loading) {
        int cy = y - content_top_local;
        for (int i = res_vis_from; i < res_vis_to; i++) {
            if (cy >= res_hit_y[i] && cy < res_hit_y[i] + 88 && x >= 12 && x <= 760) {
                res_detail = i;
                return;
            }
        }
        if (cy >= search_footer_y - 48 && cy <= search_footer_y + 24) {
            if (x >= 12 && x <= 86) { search_prev(); return; }
            if (x >= 100 && x <= 180) { search_next(); return; }
        }
    }

    if (y >= 2 && y <= 26) {
        if (x >= 72 && x <= 92) { if (hist_pos > 0) nav_to(hist[hist_pos - 1], 0, hist_pos - 1); return; }
        if (x >= 92 && x <= 114) { if (hist_pos + 1 < hist_n) nav_to(hist[hist_pos + 1], 0, hist_pos + 1); return; }
        if (x >= 120 && x <= 168) { panel = panel == 1 ? 0 : 1; return; }
        if (x >= 172 && x <= 220) { panel = panel == 2 ? 0 : 2; return; }
        if (x >= 224 && x <= 272) { panel = panel == 3 ? 0 : 3; return; }
        if (x >= 276 && x <= 330) { incognito = !incognito; strcpy(status, incognito ? "无痕模式：不记录历史" : "已退出无痕模式"); return; }
        if (x >= 330 && x <= 390) { nav_to("https://m.baidu.com", 1, -1); return; }
        if (x >= 680 && x <= 780) { panel = panel == 4 ? 0 : 4; return; }
    }
    if (panel) {
        if (y >= 92 && y <= 116 && panel == 2 && x >= 780 - 180) { bm_toggle(); return; }
        if (y >= 92 && y <= 116 && panel == 3 && x >= 780 - 180) { download_current(); return; }
        int row = (y - 126) / 24;
        if (row >= 0) {
            if (panel == 1 && row < hist_n) { nav_to(hist[row], 0, row); return; }
            if (panel == 2 && row < bm_n) { nav_to(bookmarks[row], 1, -1); return; }
            if (panel == 3 && row < dl_n) {
                const char *p = downloads[row];
                int l = (int)strlen(p);
                if (l > 5 && !strcmp(p + l - 5, ".html")) {
                    strcpy(url, p); panel = 0; browser_start(); return;
                }
                if (l > 4 && !strcmp(p + l - 4, ".url")) {
                    static char fb[512];
                    uint32_t sz = 0;
                    if (fs_readfile(p, fb, sizeof(fb) - 1, &sz) == 0) {
                        fb[sz] = 0;
                        char *q = strstr(fb, "URL=");
                        if (q) {
                            q += 4;
                            char *e = q;
                            while (*e && *e != '\r' && *e != '\n') e++;
                            *e = 0;
                            panel = 0;
                            nav_to(q, 1, -1);
                            return;
                        }
                    }
                }
                strcpy(status, p);
                return;
            }
            if (panel == 4 && row < tab_n) {
                if (x >= 700) { tab_close(row); return; }
                tab_switch(row);
                return;
            }
        }
    }
    if (y >= 28 && y <= 56 && x >= 12 && x <= 780 - 196) { url_focus = 1; baidu_focus = 0; return; }
    if (baidu_mode) {
        if (y >= 192 && y <= 240 && x >= 120 && x <= 660) {
            baidu_focus = 1; url_focus = 0; baidu_q[0] = 0; return;
        }
        if (baidu_home && y >= 300 && y <= 390) {
            int row = (y - 300) / 30;
            if (row >= 0 && row < 3) {
                int col = x < 400 ? 0 : 1;
                int idx = row * 2 + col;
                if (idx < 6) { strcpy(baidu_q, baidu_docs[idx].title); baidu_search(); }
                return;
            }
        }
    }
    if (remote_mode && frame_data && !loading && y >= content_top_local &&
        y < content_top_local + frame_h && x >= 10 && x < 10 + RW) {
        url_focus = 0;
        remote_click(x - 10, y - content_top_local);
        return;
    }
    if (y >= 28 && y <= 56 && x >= 780 - 180 && x <= 780 - 112) {
        nav_to("https://www.bilibili.com", 1, -1);
        return;
    }
    if (y >= 28 && y <= 56 && x >= 780 - 112 && x <= 780 - 16) browser_start();
}

static void browser_init(void)
{
    cookie_load();
    hist_load();
    bm_load();
    dl_load();
    panel = 0; incognito = 0; nav_suppress = 1;
    loading = 0; fetch_stage = 0; scroll = 0;
    page[0] = 0; text[0] = 0; bili[0] = 0; bili_mode = 0; frame_data = 0; url_focus = 1;
    browser_start();
    nav_suppress = 0;
    browser_fetch();
}

static void browser_wheel(int dy)
{
    if (res_detail >= 0) return;
    if (search_view) {
        int visible = res_vis_to - res_vis_from;
        if (visible < 1) visible = 4;
        int maxscroll = res_n - visible;
        if (maxscroll < 0) maxscroll = 0;
        res_scroll -= dy;
        if (res_scroll < 0) res_scroll = 0;
        if (res_scroll > maxscroll) res_scroll = maxscroll;
        return;
    }
    if (remote_mode && frame_data) {
        remote_scroll(-dy * 120);
        return;
    }
    scroll -= dy * 2;
    if (scroll < 0) scroll = 0;
}

static const app_t app_browser = {
    "browser", "Browser", "B", ICON_BROWSER, "Browser", 820, 610, 90, 40,
    browser_init, browser_draw, browser_key, browser_click, 0, 0, browser_wheel
};

__attribute__((section(".text.entry")))
app_t *app_entry(appapi_t *api)
{
    A = api;
    return (app_t *)&app_browser;
}
