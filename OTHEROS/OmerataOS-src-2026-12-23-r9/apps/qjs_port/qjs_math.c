/* Floating point support for QuickJS (x87 on i386, plus pure C fallbacks).
   This file is freestanding: it only talks to the FPU and plain C
   arithmetic, never to the host libm.  It can also be compiled on the host
   with QJS_HOST_TEST to validate the x87 sequences against glibc. */
#ifdef QJS_HOST_TEST
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#define fabs q_fabs
#define floor q_floor
#define ceil q_ceil
#define trunc q_trunc
#define round q_round
#define rint q_rint
#define nearbyint q_nearbyint
#define fmod q_fmod
#define pow q_pow
#define sqrt q_sqrt
#define exp q_exp
#define exp2 q_exp2
#define expm1 q_expm1
#define log q_log
#define log2 q_log2
#define log10 q_log10
#define log1p q_log1p
#define sin q_sin
#define cos q_cos
#define tan q_tan
#define asin q_asin
#define acos q_acos
#define atan q_atan
#define atan2 q_atan2
#define sinh q_sinh
#define cosh q_cosh
#define tanh q_tanh
#define asinh q_asinh
#define acosh q_acosh
#define atanh q_atanh
#define cbrt q_cbrt
#define hypot q_hypot
#define fmin q_fmin
#define fmax q_fmax
#define fma q_fma
#define copysign q_copysign
#define frexp q_frexp
#define ldexp q_ldexp
#define modf q_modf
#define scalbn q_scalbn
#define nextafter q_nextafter
#else
#include "port_base.h"
#endif

typedef union { double d; uint64_t u; } qjs_dbits;

/* ---- x87 helpers ---- */
static double x87_round_mode(double x, unsigned short rc)
{
    double r;
    unsigned short old, cw;
    __asm__ volatile ("fnstcw %0" : "=m"(old));
    cw = (unsigned short)((old & ~0x0C00u) | (rc << 10));
    __asm__ volatile ("fldcw %0" : : "m"(cw));
    __asm__ volatile ("fldl %1; frndint; fstpl %0" : "=m"(r) : "m"(x));
    __asm__ volatile ("fldcw %0" : : "m"(old));
    return r;
}

double fabs(double x) { qjs_dbits b; b.d = x; b.u &= 0x7fffffffffffffffULL; return b.d; }

double copysign(double x, double y)
{
    qjs_dbits a, b;
    a.d = x; b.d = y;
    a.u = (a.u & 0x7fffffffffffffffULL) | (b.u & 0x8000000000000000ULL);
    return a.d;
}

double floor(double x) { return x87_round_mode(x, 1); }  /* toward -inf */
double ceil(double x)  { return x87_round_mode(x, 2); }  /* toward +inf */
double trunc(double x) { return x87_round_mode(x, 3); }  /* toward zero */
double rint(double x)  { return x87_round_mode(x, 0); }  /* nearest      */
double nearbyint(double x) { return rint(x); }

double round(double x)
{
    if (isnan(x) || isinf(x)) return x;
    double t = trunc(x);
    double f = x - t;
    if (f >= 0.5) t += 1.0;
    else if (f <= -0.5) t -= 1.0;
    if (t == 0.0) return copysign(t, x);
    return t;
}

double modf(double x, double *ip)
{
    double t = trunc(x);
    if (isinf(x)) { if (ip) *ip = x; return copysign(0.0, x); }
    if (ip) *ip = t;
    return x - t;
}

double sqrt(double x)
{
    double r;
    __asm__ volatile ("fldl %1; fsqrt; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double sin(double x)
{
    double r;
    __asm__ volatile ("fldl %1; fsin; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double cos(double x)
{
    double r;
    __asm__ volatile ("fldl %1; fcos; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double tan(double x)
{
    double r;
    __asm__ volatile ("fldl %1; fptan; fstp %%st(0); fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double atan2(double y, double x)
{
    double r;
    __asm__ volatile ("fldl %1; fldl %2; fpatan; fstpl %0" : "=m"(r) : "m"(y), "m"(x));
    return r;
}

double atan(double x) { return atan2(x, 1.0); }

double asin(double x)
{
    if (isnan(x)) return x;
    if (x > 1.0 || x < -1.0) return NAN;
    if (x == 1.0) return 1.57079632679489661923;
    if (x == -1.0) return -1.57079632679489661923;
    return atan2(x, sqrt(1.0 - x * x));
}

double acos(double x)
{
    if (isnan(x)) return x;
    if (x > 1.0 || x < -1.0) return NAN;
    if (x == 1.0) return 0.0;
    if (x == -1.0) return 3.14159265358979323846;
    return atan2(sqrt(1.0 - x * x), x);
}

double fmod(double x, double y)
{
    double r;
    if (y == 0.0 || isnan(x) || isnan(y) || isinf(x)) return NAN;
    if (isinf(y)) return x;
    __asm__ volatile (
        "fldl %2\n\t"
        "fldl %1\n\t"
        "1%=:\n\t"
        "fprem\n\t"
        "fnstsw %%ax\n\t"
        "testb $4, %%ah\n\t"
        "jnz 1%=b\n\t"
        "fstpl %0\n\t"
        "fstp %%st(0)\n\t"
        : "=m"(r) : "m"(x), "m"(y) : "ax", "memory");
    return r;
}

double log(double x)
{
    double r;
    __asm__ volatile ("fldln2; fldl %1; fyl2x; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double log2(double x)
{
    double r;
    __asm__ volatile ("fld1; fldl %1; fyl2x; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double log10(double x)
{
    double r;
    __asm__ volatile ("fldlg2; fldl %1; fyl2x; fstpl %0" : "=m"(r) : "m"(x));
    return r;
}

double exp2(double x)
{
    double r;
    __asm__ volatile (
        "fldl %1\n\t"
        "fld %%st(0)\n\t"
        "frndint\n\t"
        "fxch %%st(1)\n\t"
        "fsub %%st(1), %%st(0)\n\t"
        "f2xm1\n\t"
        "fld1\n\t"
        "faddp\n\t"
        "fscale\n\t"
        "fstp %%st(1)\n\t"
        "fstpl %0"
        : "=m"(r) : "m"(x));
    return r;
}

double exp(double x)
{
    double r;
    if (isnan(x)) return x;
    if (x > 709.782712893384) return INFINITY;
    if (x < -745.1332191019412) return 0.0;
    __asm__ volatile (
        "fldl2e\n\t"
        "fmull %1\n\t"
        "fld %%st(0)\n\t"
        "frndint\n\t"
        "fxch %%st(1)\n\t"
        "fsub %%st(1), %%st(0)\n\t"
        "f2xm1\n\t"
        "fld1\n\t"
        "faddp\n\t"
        "fscale\n\t"
        "fstp %%st(1)\n\t"
        "fstpl %0"
        : "=m"(r) : "m"(x));
    return r;
}

double expm1(double x)
{
    if (isnan(x) || isinf(x)) return x;
    if (fabs(x) < 1e-4) {
        double x2 = x * x;
        return x + x2 * (0.5 + x * (1.0 / 6.0 + x * (1.0 / 24.0 + x * (1.0 / 120.0 + x / 720.0))));
    }
    return exp(x) - 1.0;
}

double log1p(double x)
{
    if (isnan(x)) return x;
    if (x < -1.0) return NAN;
    if (x == -1.0) return -INFINITY;
    double ax = fabs(x);
    if (ax < 1e-4) {
        double x2 = x * x;
        return x - x2 * (0.5 - x * (1.0 / 3.0 - x * (0.25 - x * (0.2 - x / 6.0))));
    }
    /* keep precision when x is small compared to 1: log(1+x) via atanh-like series */
    if (ax < 0.25) {
        double u = x / (2.0 + x);
        double u2 = u * u;
        double s = u * (2.0 + u2 * (2.0 / 3.0 + u2 * (2.0 / 5.0 + u2 * (2.0 / 7.0 + u2 * (2.0 / 9.0)))));
        return s;
    }
    return log(1.0 + x);
}

static int is_int_double(double y) { return isfinite(y) && trunc(y) == y; }

double pow(double x, double y)
{
    if (y == 0.0) return 1.0;
    if (x == 1.0) return 1.0;
    if (isnan(x) || isnan(y)) return NAN;
    if (y == 1.0) return x;
    if (y == 2.0) return x * x;
    if (y == 0.5) { if (x < 0.0) return NAN; return sqrt(x); }
    if (x == 0.0) {
        if (y < 0.0) return INFINITY;
        if (y > 0.0) return 0.0;
        return 1.0;
    }
    if (isinf(y)) {
        double ax = fabs(x);
        if (ax == 1.0) return 1.0;
        if ((ax > 1.0) == (y > 0.0)) return INFINITY;
        return 0.0;
    }
    if (x < 0.0) {
        if (!is_int_double(y)) return NAN;
        double r = pow(-x, y);
        /* odd integer -> negative result */
        double ay = fabs(y);
        if (ay < 9007199254740992.0) {
            long long iy = (long long)ay;
            if (iy & 1LL) return -r;
        }
        return r;
    }
    if (is_int_double(y) && fabs(y) <= 64.0) {
        double r = 1.0, b = x;
        int n = (int)fabs(y);
        while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
        if (y < 0.0) return 1.0 / r;
        return r;
    }
    double t = y * log(x);
    if (t > 709.782712893384) return INFINITY;
    if (t < -745.1332191019412) return 0.0;
    return exp(t);
}

double sinh(double x)
{
    if (isnan(x) || isinf(x)) return x;
    double ax = fabs(x);
    if (ax > 709.0) return copysign(INFINITY, x);
    double e = exp(ax);
    double r = 0.5 * (e - 1.0 / e);
    return copysign(r, x);
}

double cosh(double x)
{
    if (isnan(x)) return x;
    double ax = fabs(x);
    if (ax > 709.9) return INFINITY;
    double e = exp(ax);
    return 0.5 * (e + 1.0 / e);
}

double tanh(double x)
{
    if (isnan(x)) return x;
    if (x > 20.0) return 1.0;
    if (x < -20.0) return -1.0;
    if (x >= 0.0) { double e = exp(-2.0 * x); return (1.0 - e) / (1.0 + e); }
    double e = exp(2.0 * x);
    return (e - 1.0) / (e + 1.0);
}

double asinh(double x)
{
    if (isnan(x) || isinf(x)) return x;
    double ax = fabs(x);
    double r;
    if (ax > 1e8) r = log(ax) + 0.69314718055994530942;
    else r = log(ax + sqrt(ax * ax + 1.0));
    return copysign(r, x);
}

double acosh(double x)
{
    if (isnan(x)) return x;
    if (x < 1.0) return NAN;
    if (x > 1e8) return log(x) + 0.69314718055994530942;
    return log(x + sqrt(x * x - 1.0));
}

double atanh(double x)
{
    if (isnan(x)) return x;
    double ax = fabs(x);
    if (ax > 1.0) return NAN;
    if (ax == 1.0) return copysign(INFINITY, x);
    return 0.5 * log((1.0 + x) / (1.0 - x));
}

double cbrt(double x)
{
    if (isnan(x) || isinf(x) || x == 0.0) return x;
    double ax = fabs(x);
    double y = exp(log(ax) / 3.0);
    for (int i = 0; i < 4; i++) y = (2.0 * y + ax / (y * y)) / 3.0;
    return copysign(y, x);
}

double hypot(double a, double b)
{
    a = fabs(a); b = fabs(b);
    if (isinf(a) || isinf(b)) return INFINITY;
    if (isnan(a) || isnan(b)) return NAN;
    if (a < b) { double t = a; a = b; b = t; }
    if (a == 0.0) return 0.0;
    double r = b / a;
    return a * sqrt(1.0 + r * r);
}

double fmin(double a, double b)
{
    if (isnan(a)) return b;
    if (isnan(b)) return a;
    if (a == 0.0 && b == 0.0) return signbit(a) ? a : b;
    return a < b ? a : b;
}

double fmax(double a, double b)
{
    if (isnan(a)) return b;
    if (isnan(b)) return a;
    if (a == 0.0 && b == 0.0) return signbit(a) ? b : a;
    return a > b ? a : b;
}

double fma(double a, double b, double c) { return a * b + c; }

double frexp(double x, int *e)
{
    qjs_dbits b; b.d = x;
    int ex = (int)((b.u >> 52) & 0x7ffu);
    if (ex == 0) {
        if (x == 0.0) { if (e) *e = 0; return x; }
        /* subnormal: scale up then retry */
        double y = x * 18014398509481984.0; /* 2^54 */
        double r = frexp(y, e);
        if (e) *e -= 54;
        return r;
    }
    if (ex == 0x7ff) { if (e) *e = 0; return x; }
    if (e) *e = ex - 1022;
    b.u = (b.u & 0x800fffffffffffffULL) | (1022ULL << 52);
    return b.d;
}

double ldexp(double x, int n)
{
    if (x == 0.0 || isnan(x) || isinf(x) || n == 0) return x;
    while (n > 1000) { x *= 8.98846567431158e307; n -= 1023; }
    while (n < -1000) { x *= 5.562684646268003e-309; n += 1022; }
    qjs_dbits b; b.d = 1.0;
    /* build 2^n via exponent field when possible */
    int e = n + 1023;
    if (e > 0 && e < 2047) { b.u = (uint64_t)e << 52; return x * b.d; }
    return x * pow(2.0, (double)n);
}

double scalbn(double x, int n) { return ldexp(x, n); }

double nextafter(double x, double y)
{
    if (isnan(x) || isnan(y)) return NAN;
    if (x == y) return y;
    qjs_dbits b; b.d = x;
    if (x == 0.0) {
        b.u = (y > 0.0 ? 1ULL : 0x8000000000000001ULL);
        return b.d;
    }
    if ((x > 0.0) == (y > x)) b.u++; else b.u--;
    return b.d;
}
long lrint(double x) { return (long)rint(x); }
long long llrint(double x) { return (long long)rint(x); }
double nan(const char *tag) { (void)tag; return NAN; }
