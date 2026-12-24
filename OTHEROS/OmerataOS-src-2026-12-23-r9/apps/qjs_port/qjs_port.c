/* Freestanding libc for QuickJS inside the ring-3 OmerataOS qjs.app.
   Nothing from the host libc is linked: heap, strings, printf, time and
   ctype all live in the .app image itself. */
#include "port_base.h"

/* ------------------------------------------------------------------ heap */
#define QJS_POOL_BYTES (6u * 1024u * 1024u)
#define QJS_BLK_MAGIC  0x514A5348u   /* 'QJSH' */
#define QJS_ALIGN      8u

typedef struct Hdr {
    uint32_t magic;
    uint32_t size;      /* payload capacity in bytes */
    uint32_t used;
    struct Hdr *next;
} Hdr;

static unsigned char qjs_pool[QJS_POOL_BYTES] __attribute__((aligned(16)));
static Hdr *qjs_first;
static int qjs_heap_ready;
unsigned qjs_heap_used_bytes;
unsigned qjs_heap_total_bytes;

static size_t align_up(size_t n) { return (n + QJS_ALIGN - 1u) & ~(QJS_ALIGN - 1u); }

static void heap_init(void)
{
    if (qjs_heap_ready) return;
    qjs_first = (Hdr *)qjs_pool;
    qjs_first->magic = QJS_BLK_MAGIC;
    qjs_first->size = QJS_POOL_BYTES - sizeof(Hdr);
    qjs_first->used = 0;
    qjs_first->next = NULL;
    qjs_heap_total_bytes = QJS_POOL_BYTES;
    qjs_heap_used_bytes = sizeof(Hdr);
    qjs_heap_ready = 1;
}

static void heap_split(Hdr *h, size_t want)
{
    if (h->size >= want + sizeof(Hdr) + 32u) {
        Hdr *n = (Hdr *)((char *)(h + 1) + want);
        n->magic = QJS_BLK_MAGIC;
        n->size = h->size - want - sizeof(Hdr);
        n->used = 0;
        n->next = h->next;
        h->size = want;
        h->next = n;
    }
}

static void heap_coalesce(void)
{
    for (Hdr *h = qjs_first; h && h->next; ) {
        if (!h->used && !h->next->used) {
            h->size += (uint32_t)sizeof(Hdr) + h->next->size;
            h->next = h->next->next;
        } else {
            h = h->next;
        }
    }
}

void *malloc(size_t n)
{
    heap_init();
    if (n == 0) n = 1;
    size_t want = align_up(n);
    if (want < n) return NULL;
    for (Hdr *h = qjs_first; h; h = h->next) {
        if (!h->used && h->size >= want) {
            heap_split(h, want);
            h->used = 1;
            qjs_heap_used_bytes += (unsigned)h->size + (unsigned)sizeof(Hdr);
            return (void *)(h + 1);
        }
    }
    return NULL;
}

void free(void *p)
{
    if (!p) return;
    heap_init();
    Hdr *h = ((Hdr *)p) - 1;
    if (h->magic != QJS_BLK_MAGIC || !h->used) return;
    h->used = 0;
    qjs_heap_used_bytes -= (unsigned)h->size + (unsigned)sizeof(Hdr);
    heap_coalesce();
}

void *realloc(void *p, size_t n)
{
    heap_init();
    if (!p) return malloc(n);
    if (n == 0) { free(p); return NULL; }
    Hdr *h = ((Hdr *)p) - 1;
    if (h->magic != QJS_BLK_MAGIC) return NULL;
    size_t want = align_up(n);
    if (want <= h->size) {
        if (h->size >= want + sizeof(Hdr) + 32u) {
            size_t old = h->size;
            heap_split(h, want);
            qjs_heap_used_bytes -= (unsigned)(old - h->size);
        }
        return p;
    }
    /* grow in place when the following block is free */
    if (h->next && !h->next->used && h->size + sizeof(Hdr) + h->next->size >= want) {
        size_t old = h->size;
        Hdr *nx = h->next;
        h->size += (uint32_t)sizeof(Hdr) + nx->size;
        h->next = nx->next;
        nx->magic = 0;
        heap_split(h, want);
        qjs_heap_used_bytes += (unsigned)(h->size - old);
        return p;
    }
    void *np = malloc(n);
    if (!np) return NULL;
    size_t copy = h->size < n ? h->size : n;
    memcpy(np, p, copy);
    free(p);
    return np;
}

void *calloc(size_t a, size_t b)
{
    size_t n = a * b;
    void *p = malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

size_t malloc_usable_size(const void *cp)
{
    void *p = (void *)cp;
    if (!p) return 0;
    Hdr *h = ((Hdr *)p) - 1;
    if (h->magic != QJS_BLK_MAGIC) return 0;
    return h->size;
}

void abort(void) { for (;;) { __asm__ volatile("hlt"); } }
void exit(int code) { (void)code; abort(); }

/* ---------------------------------------------------------------- strings */
void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *a = d; const unsigned char *b = s;
    if ((((uintptr_t)a | (uintptr_t)b) & 3u) == 0) {
        while (n >= 4) { *(uint32_t *)a = *(const uint32_t *)b; a += 4; b += 4; n -= 4; }
    }
    while (n--) *a++ = *b++;
    return d;
}

void *memmove(void *d, const void *s, size_t n)
{
    unsigned char *a = d; const unsigned char *b = s;
    if (a < b) { while (n--) *a++ = *b++; }
    else { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}

void *memset(void *d, int c, size_t n)
{
    unsigned char *a = d;
    unsigned char v = (unsigned char)c;
    while (n && ((uintptr_t)a & 3u)) { *a++ = v; n--; }
    uint32_t w = (uint32_t)v * 0x01010101u;
    while (n >= 4) { *(uint32_t *)a = w; a += 4; n -= 4; }
    while (n--) *a++ = v;
    return d;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}

void *memchr(const void *s, int c, size_t n)
{
    const unsigned char *p = s;
    while (n--) { if (*p == (unsigned char)c) return (void *)p; p++; }
    return NULL;
}

size_t strlen(const char *s) { size_t n = 0; while (s && s[n]) n++; return n; }
size_t strnlen(const char *s, size_t m) { size_t n = 0; while (s && n < m && s[n]) n++; return n; }

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? (int)(unsigned char)*a - (int)(unsigned char)*b : 0;
}

char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) ; return r; }

char *strncpy(char *d, const char *s, size_t n)
{
    char *r = d;
    while (n && *s) { *d++ = *s++; n--; }
    while (n--) *d++ = 0;
    return r;
}

char *strcat(char *d, const char *s) { char *r = d; while (*d) d++; while ((*d++ = *s++)) ; return r; }

char *strncat(char *d, const char *s, size_t n)
{
    char *r = d;
    while (*d) d++;
    while (n-- && *s) *d++ = *s++;
    *d = 0;
    return r;
}

char *strchr(const char *s, int c)
{
    while (*s) { if (*s == (char)c) return (char *)s; s++; }
    return c ? NULL : (char *)s;
}

char *strrchr(const char *s, int c)
{
    const char *r = NULL;
    do { if (*s == (char)c) r = s; } while (*s++);
    return (char *)r;
}

char *strstr(const char *a, const char *b)
{
    if (!*b) return (char *)a;
    for (; *a; a++) {
        const char *x = a, *y = b;
        while (*x && *y && *x == *y) { x++; y++; }
        if (!*y) return (char *)a;
    }
    return NULL;
}

char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

char *strerror(int e) { (void)e; return (char *)"error"; }

/* --------------------------------------------------------------- numbers */
long strtol(const char *s, char **end, int base)
{
    const char *p = s;
    long v = 0; int neg = 0;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    if (base == 0) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16; p += 2; }
        else if (p[0] == '0') { base = 8; }
        else base = 10;
    } else if (base == 16 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    while (*p) {
        int d;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'z') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'Z') d = *p - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * base + d; p++;
    }
    if (end) *end = (char *)p;
    return neg ? -v : v;
}

unsigned long strtoul(const char *s, char **end, int base) { return (unsigned long)strtol(s, end, base); }
long long strtoll(const char *s, char **end, int base) { return (long long)strtol(s, end, base); }
unsigned long long strtoull(const char *s, char **end, int base) { return (unsigned long long)strtol(s, end, base); }
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }

static int lower_d(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

double strtod(const char *s, char **end)
{
    const char *p = s;
    double v = 0; int neg = 0;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    while (*p >= '0' && *p <= '9') { v = v * 10.0 + (double)(*p - '0'); p++; }
    if (*p == '.') {
        p++;
        double scale = 0.1;
        while (*p >= '0' && *p <= '9') { v += (double)(*p - '0') * scale; scale *= 0.1; p++; }
    }
    if (lower_d(*p) == 'e') {
        const char *e0 = p;
        p++;
        int en = 0, ev = 0;
        if (*p == '-') { en = 1; p++; } else if (*p == '+') p++;
        if (*p >= '0' && *p <= '9') {
            while (*p >= '0' && *p <= '9') { if (ev < 10000) ev = ev * 10 + (*p - '0'); p++; }
            while (ev > 308) { v = en ? v / 1e308 : v * 1e308; ev -= 308; }
            while (ev) {
                double step = ev > 22 ? 1e22 : 1e1;
                int n = ev > 22 ? 22 : 1;
                if (ev < 10 && ev <= 22) { for (int i = 0; i < ev; i++) step *= 10.0, n = 0; }
                if (n) { int k = ev > 22 ? 22 : ev; double m = 1; for (int i = 0; i < k; i++) m *= 10.0; v = en ? v / m : v * m; ev -= k; }
                else break;
            }
        } else {
            p = e0;
        }
    }
    if (end) *end = (char *)p;
    return neg ? -v : v;
}

double atof(const char *s) { return strtod(s, NULL); }

/* ------------------------------------------------------------------ qsort */
static void swap_bytes(unsigned char *a, unsigned char *b, size_t n)
{
    while (n--) { unsigned char t = *a; *a++ = *b; *b++ = t; }
}

void qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *))
{
    unsigned char *a = base;
    if (n < 2 || sz == 0) return;
    /* heapsort: no recursion, no malloc, worst case O(n log n) */
    for (size_t start = n / 2; start-- > 0; ) {
        size_t root = start;
        while (root * 2 + 1 < n) {
            size_t child = root * 2 + 1;
            if (child + 1 < n && cmp(a + child * sz, a + (child + 1) * sz) < 0) child++;
            if (cmp(a + root * sz, a + child * sz) < 0) {
                swap_bytes(a + root * sz, a + child * sz, sz);
                root = child;
            } else break;
        }
    }
    for (size_t end = n - 1; end > 0; end--) {
        swap_bytes(a, a + end * sz, sz);
        size_t root = 0;
        while (root * 2 + 1 < end) {
            size_t child = root * 2 + 1;
            if (child + 1 < end && cmp(a + child * sz, a + (child + 1) * sz) < 0) child++;
            if (cmp(a + root * sz, a + child * sz) < 0) {
                swap_bytes(a + root * sz, a + child * sz, sz);
                root = child;
            } else break;
        }
    }
}

void *bsearch(const void *key, const void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *))
{
    const unsigned char *a = base;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int r = cmp(key, a + mid * sz);
        if (r < 0) hi = mid;
        else if (r > 0) lo = mid + 1;
        else return (void *)(a + mid * sz);
    }
    return NULL;
}

/* ----------------------------------------------------------------- printf */
struct out_s { char *buf; size_t cap; int n; };
static void out_ch(struct out_s *o, char c)
{
    if (o->cap && (size_t)o->n + 1 < o->cap) o->buf[o->n] = c;
    o->n++;
}

static int fmt_u64(char *tmp, unsigned long long v, int base, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char t[32]; int k = 0;
    if (!v) t[k++] = '0';
    while (v) { t[k++] = digits[v % (unsigned)base]; v /= (unsigned)base; }
    for (int i = 0; i < k; i++) tmp[i] = t[k - 1 - i];
    return k;
}

static int fmt_double(char *out, double v, int prec, int is_g, int upper)
{
    int n = 0;
    if (isnan(v)) { const char *s = "nan"; for (int i=0;i<3;i++) out[n++]=s[i]; return n; }
    if (isinf(v)) { const char *s = v < 0 ? "-inf" : "inf"; for (int i=0;s[i];i++) out[n++]=s[i]; return n; }
    if (v < 0) { out[n++] = '-'; v = -v; }
    if (prec < 0) prec = 6;
    /* scientific for very large / tiny magnitudes when %g or %e */
    int exp10 = 0;
    if (v != 0 && (is_g || upper)) {
        double t = v;
        while (t >= 10.0) { t /= 10.0; exp10++; }
        while (t > 0 && t < 1.0) { t *= 10.0; exp10--; }
        if (is_g && exp10 >= -4 && exp10 < prec) { /* fall through to fixed */ exp10 = 0; }
        else {
            int p = is_g ? (prec - 1) : prec;
            double r = t;
            long ip = (long)r;
            n += fmt_u64(out + n, (unsigned long)ip, 10, 0);
            if (p > 0) { out[n++] = '.'; r -= (double)ip; for (int i = 0; i < p; i++) { r *= 10.0; int d = (int)r; if (d > 9) d = 9; if (d < 0) d = 0; out[n++] = (char)('0' + d); r -= d; } }
            out[n++] = upper ? 'E' : 'e';
            out[n++] = exp10 < 0 ? '-' : '+';
            int e = exp10 < 0 ? -exp10 : exp10;
            if (e < 10) out[n++] = '0';
            n += fmt_u64(out + n, (unsigned long)e, 10, 0);
            return n;
        }
    }
    double ipd = floor(v);
    double frac = v - ipd;
    unsigned long long ip = (unsigned long long)ipd;
    if (ipd >= 1.0e18) {
        /* too large for u64: emit scientific */
        int e = 0; double t = v;
        while (t >= 10.0) { t /= 10.0; e++; }
        long ii = (long)t; n += fmt_u64(out + n, (unsigned long)ii, 10, 0);
        if (prec > 0) { out[n++] = '.'; t -= (double)ii; for (int i = 0; i < prec; i++) { t *= 10.0; int d = (int)t; out[n++] = (char)('0' + d); t -= d; } }
        out[n++] = upper ? 'E' : 'e'; out[n++] = '+';
        if (e < 10) out[n++] = '0';
        n += fmt_u64(out + n, (unsigned long)e, 10, 0);
        return n;
    }
    n += fmt_u64(out + n, ip, 10, 0);
    if (prec > 0) {
        out[n++] = '.';
        for (int i = 0; i < prec; i++) {
            frac *= 10.0; int d = (int)frac;
            if (d < 0) d = 0; if (d > 9) d = 9;
            if (i == prec - 1 && frac - (double)d >= 0.5) d++;
            if (d >= 10) { /* carry is rare in debug output; saturate */
                int j = n - 1; while (j >= 0 && out[j] == '9') { out[j] = '0'; j--; }
                if (j >= 0 && out[j] >= '0' && out[j] <= '8') out[j]++;
                else if (j >= 0 && out[j] == '.') { /* carry into integer part */ }
                d = 0;
            }
            out[n++] = (char)('0' + d);
            frac -= (double)(int)frac;
        }
    }
    return n;
}

int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap)
{
    struct out_s o = { out, cap, 0 };
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { out_ch(&o, *p); continue; }
        p++;
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') space = 1;
            else if (*p == '#') alt = 1;
            else break;
        }
        int width = 0, prec = -1;
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p++ - '0'); }
        if (*p == '*') { width = va_arg(ap, int); p++; }
        if (*p == '.') {
            p++; prec = 0;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
        }
        int len = 0; /* 0 int, 1 long, 2 long long, 3 short, 4 char, 5 size_t/ptr */
        for (;; p++) {
            if (*p == 'l') { len++; }
            else if (*p == 'h') { len = (len == 1) ? 4 : 3; }
            else if (*p == 'z' || *p == 't') len = 5;
            else if (*p == 'j') len = 2;
            else break;
        }
        char spec = *p;
        char buf[512];
        int blen = 0;
        const char *neg = "";
        if (spec == '%') { out_ch(&o, '%'); continue; }
        if (spec == 'c') {
            buf[0] = (char)va_arg(ap, int); blen = 1;
        } else if (spec == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int slen = 0;
            while (s[slen] && (prec < 0 || slen < prec)) slen++;
            if (slen > (int)sizeof(buf)) slen = (int)sizeof(buf);
            for (int i = 0; i < slen; i++) buf[i] = s[i];
            blen = slen;
        } else if (spec == 'd' || spec == 'i') {
            long long v;
            if (len >= 2) v = va_arg(ap, long long);
            else v = va_arg(ap, int);
            unsigned long long u;
            if (v < 0) { neg = "-"; u = (unsigned long long)(-(v + 1)) + 1ULL; }
            else { neg = plus ? "+" : (space ? " " : ""); u = (unsigned long long)v; }
            blen = fmt_u64(buf, u, 10, 0);
            if (prec == 0 && u == 0) blen = 0;
        } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
            unsigned long long v;
            if (len >= 2) v = va_arg(ap, unsigned long long);
            else if (len == 1 || len == 5) v = va_arg(ap, unsigned long);
            else v = va_arg(ap, unsigned int);
            int base = spec == 'u' ? 10 : (spec == 'o' ? 8 : 16);
            blen = fmt_u64(buf, v, base, spec == 'X');
            if (prec == 0 && v == 0) blen = 0;
            if (alt && v) {
                if (spec == 'x') neg = "0x";
                else if (spec == 'X') neg = "0X";
                else if (spec == 'o') neg = "0";
            }
        } else if (spec == 'p') {
            void *v = va_arg(ap, void *);
            neg = "0x";
            if (!v) { buf[0] = '0'; blen = 1; } else blen = fmt_u64(buf, (uintptr_t)v, 16, 0);
        } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
            double v = va_arg(ap, double);
            char nb[400];
            int nlen = fmt_double(nb, v, prec, spec == 'g' || spec == 'G', spec == 'E' || spec == 'G');
            int copy = nlen < (int)sizeof(buf) ? nlen : (int)sizeof(buf);
            for (int i = 0; i < copy; i++) buf[i] = nb[i];
            blen = copy;
        } else {
            buf[0] = spec; blen = 1;
        }
        int plen = (int)strlen(neg);
        int pad = width > plen + blen ? width - plen - blen : 0;
        if (!left && !zero) for (int i = 0; i < pad; i++) out_ch(&o, ' ');
        for (int i = 0; i < plen; i++) out_ch(&o, neg[i]);
        if (!left && zero) for (int i = 0; i < pad; i++) out_ch(&o, '0');
        for (int i = 0; i < blen; i++) out_ch(&o, buf[i]);
        if (left) for (int i = 0; i < pad; i++) out_ch(&o, ' ');
    }
    if (cap) out[o.n < (int)cap ? o.n : (int)cap - 1] = 0;
    return o.n;
}

int snprintf(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return r;
}

int sprintf(char *out, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(out, 0x7fffffffu, fmt, ap);
    va_end(ap);
    return r;
}

int vfprintf(FILE *f, const char *fmt, va_list ap) { (void)f; (void)fmt; (void)ap; return 0; }
int fprintf(FILE *f, const char *fmt, ...) { (void)f; (void)fmt; return 0; }
int printf(const char *fmt, ...) { (void)fmt; return 0; }
int putchar(int c) { (void)c; return c; }

/* ---------------------------------------------------------------- stdio */
FILE *stderr = NULL;
FILE *stdout = NULL;
FILE *stdin = NULL;
static struct __port_FILE qjs_file;
int errno;

FILE *fopen(const char *p, const char *m) { (void)p; (void)m; return NULL; }
int fclose(FILE *f) { (void)f; return 0; }
size_t fread(void *p, size_t s, size_t n, FILE *f) { (void)p; (void)s; (void)n; (void)f; return 0; }
size_t fwrite(const void *p, size_t s, size_t n, FILE *f) { (void)p; (void)s; (void)n; (void)f; return 0; }
int fseek(FILE *f, long o, int w) { (void)f; (void)o; (void)w; return -1; }
long ftell(FILE *f) { (void)f; return 0; }
int fputs(const char *s, FILE *f) { (void)s; (void)f; return 0; }
int fputc(int c, FILE *f) { (void)f; return c; }

/* ------------------------------------------------------------------ time */
static long g_epoch_sec;
static int g_tz_min;
static int g_uptime_ms;
static int g_time_set;

void qjs_port_set_time(long epoch_sec, int tz_min, int uptime_ms)
{
    g_epoch_sec = epoch_sec;
    g_tz_min = tz_min;
    g_uptime_ms = uptime_ms;
    g_time_set = 1;
}

static long long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long long)era * 146097 + (long long)doe - 719468;
}

static void civil_from_days(long long z, int *yy, int *mm, int *dd)
{
    z += 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
    *yy = (int)y; *mm = (int)m; *dd = (int)d;
}

time_t time(time_t *t)
{
    long v = g_time_set ? g_epoch_sec : 0;
    if (t) *t = v;
    return v;
}

struct tm *gmtime_r(const time_t *t, struct tm *out)
{
    long long sec = t ? (long long)*t : 0;
    long long days = sec / 86400;
    long long rem = sec % 86400;
    if (rem < 0) { rem += 86400; days--; }
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    out->tm_hour = (int)(rem / 3600);
    out->tm_min = (int)((rem % 3600) / 60);
    out->tm_sec = (int)(rem % 60);
    out->tm_mday = d; out->tm_mon = m - 1; out->tm_year = y - 1900;
    long long wd = (days + 4) % 7;
    if (wd < 0) wd += 7;
    out->tm_wday = (int)wd;
    out->tm_yday = (int)(days - days_from_civil(y, 1, 1));
    out->tm_isdst = 0;
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
    return out;
}

static struct tm g_tm;
struct tm *gmtime(const time_t *t) { return gmtime_r(t, &g_tm); }

struct tm *localtime_r(const time_t *t, struct tm *out)
{
    long long sec = (t ? (long long)*t : 0) + (long long)g_tz_min * 60;
    time_t tt = (time_t)sec;
    gmtime_r(&tt, out);
    out->tm_isdst = 0;
    out->tm_gmtoff = (long)g_tz_min * 60;
    out->tm_zone = "LOCAL";
    return out;
}

struct tm *localtime(const time_t *t) { return localtime_r(t, &g_tm); }

time_t timegm(struct tm *tm)
{
    int y = tm->tm_year + 1900, m = tm->tm_mon + 1;
    long long days = days_from_civil(y, m, tm->tm_mday);
    long long sec = days * 86400 + (long long)tm->tm_hour * 3600 +
                    (long long)tm->tm_min * 60 + tm->tm_sec;
    return (time_t)sec;
}

time_t mktime(struct tm *tm)
{
    time_t t = timegm(tm) - (time_t)g_tz_min * 60;
    struct tm tmp;
    localtime_r(&t, &tmp);
    *tm = tmp;
    return t;
}

size_t strftime(char *o, size_t cap, const char *fmt, const struct tm *t)
{
    (void)fmt; (void)t;
    if (cap) o[0] = 0;
    return 0;
}

int gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    if (!tv) return -1;
    tv->tv_sec = g_epoch_sec;
    tv->tv_usec = 0;
    return 0;
}

int clock_gettime(clockid_t id, struct timespec *ts)
{
    if (!ts) return -1;
    if (id == CLOCK_MONOTONIC) {
        ts->tv_sec = g_uptime_ms / 1000;
        ts->tv_nsec = (long)(g_uptime_ms % 1000) * 1000000L;
    } else {
        ts->tv_sec = g_epoch_sec;
        ts->tv_nsec = 0;
    }
    return 0;
}

char *getenv(const char *name) { (void)name; return NULL; }

/* ----------------------------------------------------------------- ctype */
int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int isprint(int c) { return c >= 0x20 && c < 0x7f; }
int isgraph(int c) { return c > 0x20 && c < 0x7f; }
int iscntrl(int c) { return (c >= 0 && c < 0x20) || c == 0x7f; }
int ispunct(int c) { return isgraph(c) && !isalnum(c); }
int isblank(int c) { return c == ' ' || c == '\t'; }
int tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int toupper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }
int isascii(int c) { return (unsigned)c < 128u; }