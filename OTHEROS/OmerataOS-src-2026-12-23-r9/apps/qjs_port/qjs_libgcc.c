/* 64-bit integer helpers normally supplied by libgcc (not linked into
   OmerataOS ring-3 images).  QuickJS BigInt and dtoa use these heavily. */

unsigned long long __udivmoddi4(unsigned long long a, unsigned long long b,
                                unsigned long long *rem)
{
    unsigned long long q = 0, r = 0;
    if (b == 0) {
        if (rem) *rem = 0;
        return 0;
    }
    if (a < b) {
        if (rem) *rem = a;
        return 0;
    }
    if ((a >> 32) == 0 && (b >> 32) == 0) {
        unsigned int a32 = (unsigned int)a, b32 = (unsigned int)b;
        unsigned int q32 = a32 / b32;
        unsigned int r32 = a32 % b32;
        if (rem) *rem = r32;
        return q32;
    }
    /* binary long division (normalised fast path when b fits 32 bits) */
    if ((b >> 32) == 0) {
        unsigned int d = (unsigned int)b;
        unsigned long long r2 = 0, q2 = 0;
        for (int i = 63; i >= 0; i--) {
            r2 = (r2 << 1) | ((a >> i) & 1ULL);
            if (r2 >= d) { r2 -= d; q2 |= (1ULL << i); }
        }
        if (rem) *rem = r2;
        return q2;
    }
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1ULL);
        if (r >= b) { r -= b; q |= (1ULL << i); }
    }
    if (rem) *rem = r;
    return q;
}

unsigned long long __udivdi3(unsigned long long a, unsigned long long b)
{
    return __udivmoddi4(a, b, 0);
}

unsigned long long __umoddi3(unsigned long long a, unsigned long long b)
{
    unsigned long long r = 0;
    __udivmoddi4(a, b, &r);
    return r;
}

long long __divdi3(long long a, long long b)
{
    int neg = (a < 0) != (b < 0);
    unsigned long long ua = a < 0 ? (unsigned long long)(-(a + 1)) + 1ULL : (unsigned long long)a;
    unsigned long long ub = b < 0 ? (unsigned long long)(-(b + 1)) + 1ULL : (unsigned long long)b;
    unsigned long long q = __udivdi3(ua, ub);
    return neg ? -(long long)q : (long long)q;
}

long long __moddi3(long long a, long long b)
{
    unsigned long long ua = a < 0 ? (unsigned long long)(-(a + 1)) + 1ULL : (unsigned long long)a;
    unsigned long long ub = b < 0 ? (unsigned long long)(-(b + 1)) + 1ULL : (unsigned long long)b;
    unsigned long long r = __umoddi3(ua, ub);
    return a < 0 ? -(long long)r : (long long)r;
}

long long __divmoddi4(long long a, long long b, long long *rem)
{
    long long q = __divdi3(a, b);
    if (rem) *rem = __moddi3(a, b);
    return q;
}