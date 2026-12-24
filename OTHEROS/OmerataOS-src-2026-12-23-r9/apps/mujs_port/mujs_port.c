/* Freestanding support for MuJS inside the OmerataOS browser.
   This is not host libc: every byte lives in the .app image. */
#include "port_base.h"

/* ------------------------------------------------------------------ heap */
#define MJS_POOL_BYTES (768 * 1024)
static unsigned char mjs_pool[MJS_POOL_BYTES];
typedef struct Hdr {
    size_t size;
    int free;
    struct Hdr *next;
} Hdr;

static Hdr *mjs_first;
static size_t mjs_used;

static void mjs_init(void)
{
    if (!mjs_first) {
        mjs_first = (Hdr *)mjs_pool;
        mjs_first->size = MJS_POOL_BYTES - sizeof(Hdr);
        mjs_first->free = 1;
        mjs_first->next = NULL;
        mjs_used = sizeof(Hdr);
    }
}

static void mjs_split(Hdr *h, size_t want)
{
    if (h->size >= want + sizeof(Hdr) + 16) {
        Hdr *n = (Hdr *)((char *)h + sizeof(Hdr) + want);
        n->size = h->size - want - sizeof(Hdr);
        n->free = 1;
        n->next = h->next;
        h->size = want;
        h->next = n;
    }
}

static void mjs_coalesce(void)
{
    for (Hdr *h = mjs_first; h && h->next; ) {
        if (h->free && h->next->free) {
            h->size += sizeof(Hdr) + h->next->size;
            h->next = h->next->next;
        } else h = h->next;
    }
}

void *mjs_alloc(void *ctx, void *ptr, int size)
{
    (void)ctx;
    mjs_init();
    if (size == 0) {
        if (ptr) {
            Hdr *h = (Hdr *)((char *)ptr - sizeof(Hdr));
            h->free = 1;
            mjs_coalesce();
        }
        return NULL;
    }
    size_t want = (size_t)size;
    if (ptr) {
        Hdr *old = (Hdr *)((char *)ptr - sizeof(Hdr));
        if ((size_t)size <= old->size) return ptr;
        void *np = mjs_alloc(ctx, NULL, size);
        if (!np) return NULL;
        memcpy(np, ptr, old->size);
        old->free = 1;
        mjs_coalesce();
        return np;
    }
    for (Hdr *h = mjs_first; h; h = h->next) {
        if (h->free && h->size >= want) {
            mjs_split(h, want);
            h->free = 0;
            return (char *)h + sizeof(Hdr);
        }
    }
    return NULL;
}

/* Host-facing fallbacks (MuJS only uses them if no allocator is supplied). */
void *malloc(size_t n) { return mjs_alloc(NULL, NULL, (int)n); }
void *calloc(size_t n, size_t s) {
    void *p = mjs_alloc(NULL, NULL, (int)(n * s));
    if (p) memset(p, 0, n * s);
    return p;
}
void *realloc(void *p, size_t n) { return mjs_alloc(NULL, p, (int)n); }
void free(void *p) { (void)mjs_alloc(NULL, p, 0); }
void abort(void) { for (;;) { } }

/* ---------------------------------------------------------------- strings */
void *memcpy(void *d, const void *s, size_t n) {
    char *a = d; const char *b = s;
    while (n--) *a++ = *b++;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    char *a = d; const char *b = s;
    if (a < b) { while (n--) *a++ = *b++; }
    else { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}
void *memset(void *d, int c, size_t n) {
    char *a = d; while (n--) *a++ = (char)c; return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const char *x = a, *y = b;
    while (n--) { if (*x != *y) return *x - *y; x++; y++; }
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s && s[n]) n++; return n; }
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a - *b;
}
int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? *a - *b : 0;
}
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) ; return r; }
char *strncpy(char *d, const char *s, size_t n) {
    char *r = d; while (n && *s) { *d++ = *s++; n--; }
    while (n--) *d++ = 0; return r;
}
char *strcat(char *d, const char *s) { char *r = d; while (*d) d++; while ((*d++ = *s++)) ; return r; }
char *strchr(const char *s, int c) { while (*s) { if (*s == c) return (char *)s; s++; } return c ? NULL : (char *)s; }
char *strrchr(const char *s, int c) {
    const char *r = NULL; do { if (*s == c) r = s; } while (*s++);
    return (char *)r;
}
char *strstr(const char *a, const char *b) {
    if (!*b) return (char *)a;
    for (; *a; a++) {
        const char *x = a, *y = b;
        while (*x && *y && *x == *y) { x++; y++; }
        if (!*y) return (char *)a;
    }
    return NULL;
}
long strtol(const char *s, char **end, int base) {
    long v = 0; int neg = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * base + d; s++;
    }
    if (end) *end = (char *)s;
    return neg ? -v : v;
}
unsigned long strtoul(const char *s, char **end, int base) { return (unsigned long)strtol(s, end, base); }
double strtod(const char *s, char **end) {
    double v = 0, scale = 1; int neg = 0, frac = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    if (*s == '.') { s++; while (*s >= '0' && *s <= '9') { scale /= 10; v += (*s - '0') * scale; s++; frac = 1; } }
    if (*s == 'e' || *s == 'E') {
        int e = 0, en = 0; s++;
        if (*s == '-') { en = 1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') { e = e * 10 + (*s - '0'); s++; }
        while (e--) v = en ? v / 10 : v * 10;
    }
    (void)frac;
    if (end) *end = (char *)s;
    return neg ? -v : v;
}

/* -------------------------------------------------------------- formatting */
static int fmt_int(char *out, int n, long v, int width, int zero) {
    char tmp[24]; int k = 0, neg = 0;
    if (v < 0) { neg = 1; v = -v; }
    if (!v) tmp[k++] = '0';
    while (v) { tmp[k++] = (char)('0' + v % 10); v /= 10; }
    if (neg) tmp[k++] = '-';
    while (k < width) tmp[k++] = zero ? '0' : ' ';
    while (k) out[n++] = tmp[--k];
    return n;
}

int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap)
{
    int n = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { if ((size_t)n + 1 < cap) out[n] = *p; n++; continue; }
        p++;
        int width = 0, zero = 0;
        if (*p == '0') { zero = 1; p++; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p++ - '0'); }
        int prec = -1;
        if (*p == '.') { p++; prec = 0; while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0'); }

        if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            int k = 0;
            while (s && s[k] && (prec < 0 || k < prec)) k++;
            while (k < width) { if ((size_t)n + 1 < cap) out[n] = ' '; n++; width--; }
            for (int i = 0; i < k; i++) { if ((size_t)n + 1 < cap) out[n] = s[i]; n++; }
            continue;
        }
        if (*p == 'c') {
            int c = va_arg(ap, int);
            if ((size_t)n + 1 < cap) out[n] = (char)c; n++; continue;
        }
        if (*p == '%') { if ((size_t)n + 1 < cap) out[n] = '%'; n++; continue; }
        if (*p == 'd' || *p == 'i' || *p == 'u' || *p == 'l') {
            long v;
            if (*p == 'l') { p++; if (*p == 'd' || *p == 'i') v = va_arg(ap, long); else v = (long)va_arg(ap, unsigned long); }
            else v = va_arg(ap, int);
            if (*p == 'u' && v < 0) v = -(long)v;
            n = fmt_int(out, n, v, width, zero);
            continue;
        }
        if (*p == 'f' || *p == 'e' || *p == 'g') {
            double v = va_arg(ap, double);
            int digits = prec >= 0 ? prec : 6;
            if (v < 0) { if ((size_t)n + 1 < cap) out[n] = '-'; n++; v = -v; }
            int ip = (int)v;
            n = fmt_int(out, n, ip, 0, 0);
            if (digits > 0) { if ((size_t)n + 1 < cap) out[n] = '.'; n++; v -= ip; }
            for (int i = 0; i < digits; i++) {
                v *= 10; int d = (int)v;
                if (d > 9) d = 9; if (d < 0) d = 0;
                if ((size_t)n + 1 < cap) out[n] = (char)('0' + d); n++;
                v -= d;
            }
            continue;
        }
        if ((size_t)n + 1 < cap) out[n] = *p; n++;
    }
    if (cap) out[n < (int)cap ? n : (int)cap - 1] = 0;
    return n;
}

int snprintf(char *out, size_t cap, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = vsnprintf(out, cap, fmt, ap); va_end(ap); return r;
}
int sprintf(char *out, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = vsnprintf(out, 0x7fffffff, fmt, ap); va_end(ap); return r;
}
int printf(const char *fmt, ...) { (void)fmt; return 0; }
int putchar(int c) { (void)c; return c; }
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
char *strerror(int e) { (void)e; return (char *)"error"; }

/* ------------------------------------------------------------------ files */
struct __port_FILE { int dummy; };
static FILE mjs_file;
int errno;
FILE *stderr = &mjs_file;
FILE *stdout = &mjs_file;
FILE *stdin = &mjs_file;
FILE *fopen(const char *p, const char *m) { (void)p; (void)m; return NULL; }
int fclose(FILE *f) { (void)f; return 0; }
size_t fread(void *p, size_t s, size_t n, FILE *f) { (void)p; (void)s; (void)n; (void)f; return 0; }
int fseek(FILE *f, long o, int w) { (void)f; (void)o; (void)w; return -1; }
long ftell(FILE *f) { (void)f; return 0; }
int fputs(const char *s, FILE *f) { (void)s; (void)f; return 0; }
int fputc(int c, FILE *f) { (void)c; (void)f; return c; }

/* ------------------------------------------------------------------- time */
static struct tm mjs_tm;
time_t time(time_t *t) { time_t v = 0; if (t) *t = v; return v; }
struct tm *gmtime(const time_t *t) { (void)t; for (int i=0;i<9;i++) ((int*)&mjs_tm)[i]=0; return &mjs_tm; }
struct tm *localtime(const time_t *t) { return gmtime(t); }
time_t mktime(struct tm *t) { (void)t; return 0; }
size_t strftime(char *o, size_t n, const char *f, const struct tm *t) { (void)t; if (n) { o[0]=0; } (void)f; return 0; }

/* ------------------------------------------------------------------- ctype */
int isalpha(int c){ return (c>='a'&&c<='z')||(c>='A'&&c<='Z'); }
int isdigit(int c){ return c>='0'&&c<='9'; }
int isalnum(int c){ return isalpha(c)||isdigit(c); }
int isspace(int c){ return c==' '||c=='\t'||c=='\n'||c=='\r'||c=='\f'; }
int tolower(int c){ return (c>='A'&&c<='Z')?c+32:c; }
int toupper(int c){ return (c>='a'&&c<='z')?c-32:c; }

/* -------------------------------------------------------------------- math */
double fabs(double x) { return x < 0 ? -x : x; }
double floor(double x) { long i = (long)x; if (x < 0 && x != (double)i) i--; return (double)i; }
double ceil(double x) { long i = (long)x; if (x > 0 && x != (double)i) i++; return (double)i; }
double sqrt(double x) {
    double r;
    __asm__ volatile ("fldl %1; fsqrt; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}
double sin(double x) {
    double r;
    __asm__ volatile ("fldl %1; fsin; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}
double cos(double x) {
    double r;
    __asm__ volatile ("fldl %1; fcos; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}
double tan(double x) {
    double r;
    __asm__ volatile ("fldl %1; fptan; fstp %%st(0); fstpl %0" : "=m"(r) : "m"(x));
    return r;
}
double atan2(double y, double x) {
    double r;
    __asm__ volatile ("fldl %1; fldl %2; fpatan; fstpl %0" : "=m"(r) : "m"(y), "m"(x));
    return r;
}
double atan(double x) { return atan2(x, 1.0); }
double log(double x) {
    double r;
    __asm__ volatile ("fldln2; fldl %1; fyl2x; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}
double log10(double x) {
    double r;
    __asm__ volatile ("fldlg2; fldl %1; fyl2x; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}
double exp(double x) {
    /* e^x = 2^(x*log2(e)); build it from the x87 log/exp pair. */
    double t = x * 1.4426950408889634;
    int i = (int)floor(t);
    t -= i;
    double f = 1.0 + t * (0.6931471805599453 + t * (0.2402265069591007 +
               t * (0.05550410866482158 + t * 0.009618129107628477)));
    while (i > 0) { f *= 2; i--; }
    while (i < 0) { f /= 2; i++; }
    return f;
}
double pow(double x, double y) {
    if (y == 0) return 1.0;
    if (x == 0) return y > 0 ? 0.0 : 1.0;
    if (x > 0) return exp(y * log(x));
    int iy = (int)y;
    if ((double)iy != y) return 0.0;
    double r = 1.0, b = x; int neg = 0;
    if (iy < 0) { neg = 1; iy = -iy; }
    while (iy) { if (iy & 1) r *= b; b *= b; iy >>= 1; }
    return neg ? 1.0 / r : r;
}
double fmod(double x, double y) {
    if (y == 0) return 0.0;
    double q = floor(x / y);
    return x - q * y;
}
int isnan(double x) { return x != x; }
int isinf(double x) { return x == __builtin_inf() || x == -__builtin_inf(); }
int isfinite(double x) { return !isnan(x) && !isinf(x); }
double asin(double x) { return atan2(x, sqrt(1.0 - x * x)); }
double acos(double x) { return atan2(sqrt(1.0 - x * x), x); }

/* 64-bit helpers normally supplied by libgcc, needed by MuJS dtoa. */
unsigned long long __udivdi3(unsigned long long a, unsigned long long b) {
    unsigned long long q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1ULL);
        if (r >= b) { r -= b; q |= (1ULL << i); }
    }
    return q;
}
unsigned long long __umoddi3(unsigned long long a, unsigned long long b) {
    unsigned long long r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1ULL);
        if (r >= b) r -= b;
    }
    return r;
}
long long __divdi3(long long a, long long b) {
    int neg = (a < 0) != (b < 0);
    unsigned long long ua = a < 0 ? (unsigned long long)(-a) : (unsigned long long)a;
    unsigned long long ub = b < 0 ? (unsigned long long)(-b) : (unsigned long long)b;
    unsigned long long q = __udivdi3(ua, ub);
    return neg ? -(long long)q : (long long)q;
}
unsigned long long __udivmoddi4(unsigned long long a, unsigned long long b, unsigned long long *rem) {
    unsigned long long q = __udivdi3(a, b);
    if (rem) *rem = __umoddi3(a, b);
    return q;
}
long long __moddi3(long long a, long long b) {
    unsigned long long ua = a < 0 ? (unsigned long long)(-a) : (unsigned long long)a;
    unsigned long long ub = b < 0 ? (unsigned long long)(-b) : (unsigned long long)b;
    unsigned long long r = __umoddi3(ua, ub);
    return a < 0 ? -(long long)r : (long long)r;
}
