/* sec_core.c — freestanding SHA-256/HMAC/PBKDF2, V2 credentials and A/B snapshots.
 * No libc dependencies. Host tests compile this exact file.
 */
#include "sec_core.h"

#define SEC_U64_MAX 0xffffffffffffffffULL

static int sec_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static size_t sec_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void sec_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static int sec_streq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

void sec_bzero(void *p, size_t len) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (len--) *v++ = 0;
}

int sec_consttime_eq(const void *a, const void *b, size_t len) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= (uint8_t)(x[i] ^ y[i]);
    return diff == 0;
}

static uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

static const uint32_t sha_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static uint32_t load32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void store32_be(uint8_t *p, uint32_t x) {
    p[0]=(uint8_t)(x>>24); p[1]=(uint8_t)(x>>16); p[2]=(uint8_t)(x>>8); p[3]=(uint8_t)x;
}
static void store64_be(uint8_t *p, uint64_t x) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(x >> (56 - 8*i));
}
static uint32_t load32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t load64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static void store32_le(uint8_t *p, uint32_t x) {
    p[0]=(uint8_t)x; p[1]=(uint8_t)(x>>8); p[2]=(uint8_t)(x>>16); p[3]=(uint8_t)(x>>24);
}
static void store64_le(uint8_t *p, uint64_t x) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(x >> (8*i));
}

static void sha256_transform(sec_sha256_ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = load32_be(block + 4*i);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15],7) ^ rotr32(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2],17) ^ rotr32(w[i-2],19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=ctx->state[0],b=ctx->state[1],c=ctx->state[2],d=ctx->state[3];
    uint32_t e=ctx->state[4],f=ctx->state[5],g=ctx->state[6],h=ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e,6) ^ rotr32(e,11) ^ rotr32(e,25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + sha_k[i] + w[i];
        uint32_t S0 = rotr32(a,2) ^ rotr32(a,13) ^ rotr32(a,22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    ctx->state[0]+=a; ctx->state[1]+=b; ctx->state[2]+=c; ctx->state[3]+=d;
    ctx->state[4]+=e; ctx->state[5]+=f; ctx->state[6]+=g; ctx->state[7]+=h;
    sec_bzero(w, sizeof(w));
}

void sec_sha256_init(sec_sha256_ctx *ctx) {
    static const uint32_t iv[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    sec_copy(ctx->state, iv, sizeof(iv));
    ctx->length = 0; ctx->curlen = 0;
}

void sec_sha256_update(sec_sha256_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->length += (uint64_t)len;
    while (len) {
        uint32_t room = 64u - ctx->curlen;
        uint32_t take = len < room ? (uint32_t)len : room;
        sec_copy(ctx->block + ctx->curlen, p, take);
        ctx->curlen += take; p += take; len -= take;
        if (ctx->curlen == 64) {
            sha256_transform(ctx, ctx->block);
            ctx->curlen = 0;
        }
    }
}

void sec_sha256_final(sec_sha256_ctx *ctx, uint8_t out[32]) {
    uint64_t bits = ctx->length * 8u;
    uint8_t one = 0x80;
    sec_sha256_update(ctx, &one, 1);
    uint8_t zero = 0;
    while (ctx->curlen != 56) sec_sha256_update(ctx, &zero, 1);
    uint8_t lenbuf[8];
    store64_be(lenbuf, bits);
    sec_sha256_update(ctx, lenbuf, 8);
    for (int i = 0; i < 8; i++) store32_be(out + 4*i, ctx->state[i]);
    sec_bzero(ctx, sizeof(*ctx));
}

void sec_sha256(const void *data, size_t len, uint8_t out[32]) {
    sec_sha256_ctx ctx;
    sec_sha256_init(&ctx);
    sec_sha256_update(&ctx, data, len);
    sec_sha256_final(&ctx, out);
}

static void hmac_init_key(uint8_t ipad[64], uint8_t opad[64],
                          const void *key, size_t key_len) {
    uint8_t k[64];
    sec_bzero(k, sizeof(k));
    if (key_len <= 64) {
        if (key_len) sec_copy(k, key, key_len);
    } else {
        sec_sha256(key, key_len, k);
    }
    for (int i = 0; i < 64; i++) {
        ipad[i] = (uint8_t)(k[i] ^ 0x36);
        opad[i] = (uint8_t)(k[i] ^ 0x5c);
    }
    sec_bzero(k, sizeof(k));
}

void sec_hmac_sha256_two(const void *key, size_t key_len,
                         const void *a, size_t a_len,
                         const void *b, size_t b_len, uint8_t out[32]) {
    uint8_t ipad[64], opad[64], inner[32];
    sec_sha256_ctx ctx;
    hmac_init_key(ipad, opad, key, key_len);
    sec_sha256_init(&ctx);
    sec_sha256_update(&ctx, ipad, 64);
    if (a_len) sec_sha256_update(&ctx, a, a_len);
    if (b_len) sec_sha256_update(&ctx, b, b_len);
    sec_sha256_final(&ctx, inner);
    sec_sha256_init(&ctx);
    sec_sha256_update(&ctx, opad, 64);
    sec_sha256_update(&ctx, inner, 32);
    sec_sha256_final(&ctx, out);
    sec_bzero(ipad, sizeof(ipad)); sec_bzero(opad, sizeof(opad));
    sec_bzero(inner, sizeof(inner));
}

void sec_hmac_sha256(const void *key, size_t key_len,
                     const void *data, size_t data_len, uint8_t out[32]) {
    sec_hmac_sha256_two(key, key_len, data, data_len, 0, 0, out);
}

int sec_pbkdf2_sha256(const void *password, size_t password_len,
                      const void *salt, size_t salt_len,
                      uint32_t iterations, uint8_t out[32]) {
    if (!password || !salt || !out || salt_len == 0 || salt_len > 1024 ||
        iterations < SEC_PBKDF2_ITER_MIN || iterations > SEC_PBKDF2_ITER_MAX)
        return CRED_E04_ITERATIONS;
    if (password_len > 4096) return CRED_E07_PASSWORD;
    uint8_t u[32], t[32], block[4];
    /* Only derived block 1 is needed for the 32-byte verifier. */
    block[0]=0; block[1]=0; block[2]=0; block[3]=1;
    sec_hmac_sha256_two(password, password_len, salt, salt_len, block, 4, u);
    sec_copy(t, u, 32);
    for (uint32_t i = 1; i < iterations; i++) {
        sec_hmac_sha256(password, password_len, u, 32, u);
        for (int j = 0; j < 32; j++) t[j] ^= u[j];
    }
    sec_copy(out, t, 32);
    sec_bzero(u, sizeof(u)); sec_bzero(t, sizeof(t)); sec_bzero(block, sizeof(block));
    return SEC_OK;
}

int sec_hex_decode(const char *hex, size_t chars, uint8_t *out, size_t out_cap) {
    if (!hex || !out || (chars & 1u) || chars / 2 > out_cap) return SEC_E02_BOUNDS;
    for (size_t i = 0; i < chars; i++) {
        char c = hex[i];
        uint8_t v;
        if (c >= '0' && c <= '9') v = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (uint8_t)(c - 'A' + 10);
        else return SEC_E03_FORMAT;
        if ((i & 1u) == 0) out[i/2] = (uint8_t)(v << 4);
        else out[i/2] |= v;
    }
    return SEC_OK;
}

void sec_hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2*i] = hx[in[i] >> 4]; out[2*i+1] = hx[in[i] & 15];
    }
    out[2*len] = 0;
}

int sec_conf_value(const uint8_t *buf, size_t size, const char *key,
                   char *out, size_t out_cap) {
    if (!buf || !key || !out || out_cap == 0) return SEC_E01_ARG;
    size_t klen = sec_strlen(key);
    size_t pos = 0;
    while (pos < size) {
        size_t end = pos;
        while (end < size && buf[end] != '\n') end++;
        size_t line_end = end;
        while (line_end > pos && (buf[line_end-1] == '\r' || buf[line_end-1] == ' ')) line_end--;
        if (line_end - pos > klen && buf[pos+klen] == '=' &&
            sec_streq((const char *)buf + pos, key, klen)) {
            size_t vs = pos + klen + 1;
            size_t ve = line_end;
            while (ve > vs && sec_is_space((char)buf[ve-1])) ve--;
            size_t n = ve - vs;
            if (n >= out_cap) return SEC_E02_BOUNDS;
            for (size_t i = 0; i < n; i++) out[i] = (char)buf[vs+i];
            out[n] = 0;
            return (int)n;
        }
        if (end >= size) break;
        pos = end + 1;
    }
    return SEC_E03_FORMAT;
}

int sec_conf_present(const uint8_t *buf, size_t size, const char *key) {
    char one[2];
    int rc = sec_conf_value(buf, size, key, one, sizeof(one));
    /* 空值返回 0 且 one[0]=0；至少一个字符返回 1，过长返回 BOUNDS。 */
    return rc > 0 || rc == SEC_E02_BOUNDS;
}

static int parse_u32_bounded(const char *s, uint32_t *out) {
    if (!s || !*s) return -1;
    uint64_t v = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (uint64_t)(s[i] - '0');
        if (v > 0xffffffffu) return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int starts(const uint8_t *buf, size_t size, const char *s) {
    size_t n = sec_strlen(s);
    return n <= size && sec_streq((const char *)buf, s, n);
}

static int append(char *out, size_t cap, size_t *p, const void *data, size_t n) {
    if (*p > cap || n > cap - *p || *p + n + 1 > cap) return SEC_E02_BOUNDS;
    sec_copy(out + *p, data, n);
    *p += n;
    out[*p] = 0;
    return SEC_OK;
}
static int append_str(char *out, size_t cap, size_t *p, const char *s) {
    return append(out, cap, p, s, sec_strlen(s));
}
static int append_u32(char *out, size_t cap, size_t *p, uint32_t v) {
    char tmp[16]; int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 15);
    char rev[16];
    for (int i = 0; i < n; i++) rev[i] = tmp[n-1-i];
    return append(out, cap, p, rev, (size_t)n);
}

int sec_cred_build_header(char *out, size_t cap,
                          const char *username,
                          const char *password, size_t password_len,
                          uint32_t iterations,
                          const uint8_t salt[SEC_SALT_SIZE],
                          uint32_t entropy_flags) {
    if (!out || !username || !password || !salt || password_len == 0) return SEC_E01_ARG;
    size_t ulen = sec_strlen(username);
    if (ulen == 0 || ulen > 64 || password_len > 256) return CRED_E07_PASSWORD;
    if (iterations < SEC_PBKDF2_ITER_MIN || iterations > SEC_PBKDF2_ITER_MAX)
        return CRED_E04_ITERATIONS;
    for (size_t i = 0; i < ulen; i++) {
        char c = username[i];
        if (c == '\n' || c == '\r' || c == '=' || (uint8_t)c < 0x20) return CRED_E03_KDF;
    }
    uint8_t verifier[32];
    int rc = sec_pbkdf2_sha256(password, password_len, salt, SEC_SALT_SIZE,
                               iterations, verifier);
    if (rc != SEC_OK) return rc;
    char hex[65];
    sec_hex_encode(salt, 16, hex);
    size_t p = 0;
    rc  = append_str(out, cap, &p, "DESHAB_USERCONF_V2\nkdf=PBKDF2-HMAC-SHA256\niterations=");
    if (!rc) rc = append_u32(out, cap, &p, iterations);
    if (!rc) rc = append_str(out, cap, &p, "\nsalt=");
    if (!rc) rc = append_str(out, cap, &p, hex);
    if (!rc) { sec_hex_encode(verifier, 32, hex); rc = append_str(out, cap, &p, "\nverifier="); }
    if (!rc) rc = append_str(out, cap, &p, hex);
    if (!rc) rc = append_str(out, cap, &p, "\nentropy=");
    if (!rc) rc = append_str(out, cap, &p, (entropy_flags & SEC_ENTROPY_RDRAND) ? "rdrand" : "tsc-weak");
    if (!rc) rc = append_str(out, cap, &p, "\nusername=");
    if (!rc) rc = append_str(out, cap, &p, username);
    if (!rc) rc = append_str(out, cap, &p, "\n");
    sec_bzero(verifier, sizeof(verifier)); sec_bzero(hex, sizeof(hex));
    return rc ? rc : (int)p;
}

int sec_cred_verify_v2(const uint8_t *conf, size_t size,
                       const char *username,
                       const char *password, size_t password_len,
                       uint32_t *iterations_out) {
    if (!conf || !password || password_len == 0 || size > SEC_USERCONF_CAP * 2)
        return CRED_E07_PASSWORD;
    if (!starts(conf, size, "DESHAB_USERCONF_V2\n") &&
        !starts(conf, size, "DESHAB_USERCONF_V2\r\n")) return CRED_E01_MAGIC;
    char value[160];
    int n = sec_conf_value(conf, size, "kdf", value, sizeof(value));
    if (n < 0 || sec_strlen(value) != 18 ||
        !sec_streq(value, "PBKDF2-HMAC-SHA256", 18)) return CRED_E03_KDF;
    n = sec_conf_value(conf, size, "iterations", value, sizeof(value));
    uint32_t iterations = 0;
    if (n < 0 || parse_u32_bounded(value, &iterations) != 0) return CRED_E04_ITERATIONS;
    if (iterations < SEC_PBKDF2_ITER_MIN || iterations > SEC_PBKDF2_ITER_MAX)
        return CRED_E04_ITERATIONS;
    n = sec_conf_value(conf, size, "salt", value, sizeof(value));
    uint8_t salt[16], expected[32], actual[32];
    if (n != 32 || sec_hex_decode(value, 32, salt, sizeof(salt)) != 0) return CRED_E05_SALT;
    n = sec_conf_value(conf, size, "verifier", value, sizeof(value));
    if (n != 64 || sec_hex_decode(value, 64, expected, sizeof(expected)) != 0)
        return CRED_E06_VERIFIER;
    if (username) {
        char account[80];
        n = sec_conf_value(conf, size, "username", account, sizeof(account));
        if (n < 0 || sec_strlen(account) != sec_strlen(username) ||
            !sec_streq(account, username, sec_strlen(username))) return CRED_E06_VERIFIER;
    }
    int rc = sec_pbkdf2_sha256(password, password_len, salt, sizeof(salt), iterations, actual);
    if (rc == SEC_OK && !sec_consttime_eq(actual, expected, 32)) rc = CRED_E06_VERIFIER;
    if (rc == SEC_OK && iterations_out) *iterations_out = iterations;
    sec_bzero(salt, sizeof(salt)); sec_bzero(expected, sizeof(expected)); sec_bzero(actual, sizeof(actual));
    sec_bzero(value, sizeof(value));
    return rc;
}

static int allowed_v1_key(const char *key, size_t n) {
    static const char *const keys[] = {
        "computer", "locale", "region", "timezone", "keyboard", "theme",
        "network.mode", "network.ssid", "network.password", "network.ip", "network.dns"
    };
    for (unsigned i = 0; i < sizeof(keys)/sizeof(keys[0]); i++) {
        if (sec_strlen(keys[i]) == n && sec_streq(key, keys[i], n)) return 1;
    }
    return 0;
}

int sec_cred_migrate_v1(const uint8_t *v1, size_t v1_len,
                        const char *password, size_t password_len,
                        const uint8_t salt[SEC_SALT_SIZE],
                        uint32_t entropy_flags,
                        char *out, size_t out_cap) {
    if (!v1 || !password || !salt || !out || out_cap > SEC_USERCONF_CAP) return SEC_E01_ARG;
    if (!starts(v1, v1_len, "DESHAB_USERCONF_V1\n")) return CRED_E01_MAGIC;
    char user[80];
    int un = sec_conf_value(v1, v1_len, "username", user, sizeof(user));
    if (un < 0) return CRED_E08_MIGRATE;
    /* 调用者负责先验证 V1 口令；这里再次要求非空口令以避免无口令迁移。 */
    if (password_len == 0) return CRED_E07_PASSWORD;
    int hp = sec_cred_build_header(out, out_cap, user, password, password_len,
                                  SEC_PBKDF2_ITER_DEFAULT, salt, entropy_flags);
    if (hp < 0) return hp;
    size_t p = (size_t)hp;
    size_t pos = 0;
    while (pos < v1_len) {
        size_t end = pos;
        while (end < v1_len && v1[end] != '\n') end++;
        size_t line_end = end;
        while (line_end > pos && v1[line_end-1] == '\r') line_end--;
        size_t eq = pos;
        while (eq < line_end && v1[eq] != '=') eq++;
        if (eq < line_end && allowed_v1_key((const char *)v1 + pos, eq-pos)) {
            if (append(out, out_cap, &p, v1 + pos, line_end-pos) != SEC_OK ||
                append_str(out, out_cap, &p, "\n") != SEC_OK) {
                sec_bzero(out, out_cap);
                return CRED_E08_MIGRATE;
            }
        }
        if (end >= v1_len) break;
        pos = end + 1;
    }
    sec_bzero(user, sizeof(user));
    return (int)p;
}

#if defined(__x86_64__) || defined(_M_X64)
static void cpuid_ex(uint32_t leaf, uint32_t subleaf, uint32_t *r) {
    __asm__ volatile("cpuid"
                     : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3])
                     : "a"(leaf), "c"(subleaf));
}
static uint64_t read_tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
#else
static uint64_t read_tsc(void) { return 0; }
#endif

uint32_t sec_random_salt(uint8_t salt[SEC_SALT_SIZE]) {
    if (!salt) return 0;
    uint32_t flags = 0;
    int have_rdrand = 0;
#if defined(__x86_64__) || defined(_M_X64)
    uint32_t r[4];
    cpuid_ex(1, 0, r);
    have_rdrand = (r[2] & (1u << 30)) != 0;
#endif
    if (have_rdrand) {
        int ok = 1;
        for (unsigned i = 0; i < 2 && ok; i++) {
            uint64_t v = 0;
            int carried = 0;
            for (unsigned retry = 0; retry < 32; retry++) {
                uint8_t cf;
                __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(cf) :: "cc");
                if (cf) { carried = 1; break; }
            }
            if (!carried) { ok = 0; break; }
            for (unsigned j = 0; j < 8; j++) salt[i*8+j] = (uint8_t)(v >> (8*j));
        }
        if (ok) {
            flags = SEC_ENTROPY_RDRAND;
            return flags;
        }
    }
    uint64_t t = read_tsc();
    for (unsigned i = 0; i < SEC_SALT_SIZE; i++) {
        uint64_t next = t;
        for (unsigned retry = 0; retry < 4096 && next == t; retry++) next = read_tsc();
        t = next ^ ((uint64_t)i * 0x9e3779b97f4a7c15ULL);
        salt[i] = (uint8_t)(t ^ (t >> 8) ^ (i * 0x9eu));
    }
    return SEC_ENTROPY_TSC | SEC_ENTROPY_WEAK;
}

/* ------------------------------ snapshots ------------------------------ */

static const char snap_magic[8] = { 'D','E','S','S','A','V','0','1' };
#define SO_MAGIC 0
#define SO_VERSION 8
#define SO_HEADER_SIZE 10
#define SO_FLAGS 12
#define SO_SEQUENCE 16
#define SO_CREATED 24
#define SO_ITERATIONS 32
#define SO_ENTRY_COUNT 36
#define SO_PAYLOAD_LEN 40
#define SO_TOTAL_LEN 44
#define SO_SALT 48
#define SO_PAYLOAD_SHA 64
#define SO_AUTH_TAG 96

static int valid_file_id(uint32_t id) {
    return id == SEC_SNAP_FILE_USERCONF || id == SEC_SNAP_FILE_FIRSTINIT;
}

int sec_snap_build_init(sec_snap_builder *b, void *buf, size_t cap,
                        uint64_t sequence, uint64_t created_ms,
                        const uint8_t salt[SEC_SALT_SIZE],
                        uint32_t iterations, int authenticated) {
    if (!b || !buf || cap < SEC_SNAP_HEADER_SIZE || cap > SEC_SNAP_MAX_SIZE ||
        sequence == 0 || sequence == SEC_U64_MAX || (authenticated && (!salt ||
        (iterations < SEC_PBKDF2_ITER_MIN || iterations > SEC_PBKDF2_ITER_MAX))))
        return SAVE_E03_LENGTH;
    sec_bzero(b, sizeof(*b));
    b->buf = (uint8_t *)buf; b->cap = cap; b->payload_len = 0; b->count = 0;
    b->sequence = sequence; b->created_ms = created_ms;
    b->iterations = authenticated ? iterations : 0;
    b->flags = authenticated ? SEC_SNAP_FLAG_AUTH : 0;
    if (authenticated) sec_copy(b->salt, salt, 16);
    sec_bzero(buf, SEC_SNAP_HEADER_SIZE);
    return SEC_OK;
}

int sec_snap_add(sec_snap_builder *b, uint32_t file_id,
                 const void *data, uint32_t len) {
    if (!b || (!data && len) || !valid_file_id(file_id) || len > SEC_USERCONF_CAP)
        return SAVE_E06_ENTRY;
    /* 先检查重复 ID，再检查槽位/容量，确保错误码稳定。 */
    size_t off = 0;
    for (uint32_t i = 0; i < b->count && i < SEC_SNAP_MAX_FILES; i++) {
        uint32_t id = load32_le(b->buf + SEC_SNAP_HEADER_SIZE + off);
        uint32_t oldlen = load32_le(b->buf + SEC_SNAP_HEADER_SIZE + off + 4);
        if (id == file_id) return SAVE_E07_DUPLICATE;
        off += 8u + oldlen;
    }
    if (b->count >= SEC_SNAP_MAX_FILES) return SAVE_E06_ENTRY;
    size_t need = (size_t)len + SEC_SNAP_ENTRY_HEADER;
    if (b->payload_len > b->cap - SEC_SNAP_HEADER_SIZE ||
        need > b->cap - SEC_SNAP_HEADER_SIZE - b->payload_len ||
        SEC_SNAP_HEADER_SIZE + b->payload_len + need > SEC_SNAP_MAX_SIZE)
        return SAVE_E03_LENGTH;
    uint8_t *p = b->buf + SEC_SNAP_HEADER_SIZE + b->payload_len;
    store32_le(p, file_id); store32_le(p + 4, len);
    if (len) sec_copy(p + 8, data, len);
    b->payload_len += need;
    b->count++;
    return SEC_OK;
}

int sec_snap_finish(sec_snap_builder *b,
                    const char *recovery_password, size_t password_len,
                    size_t *total_len_out) {
    if (!b || !b->buf || b->count == 0) return SAVE_E06_ENTRY;
    int authenticated = (b->flags & SEC_SNAP_FLAG_AUTH) != 0;
    if (authenticated && (!recovery_password || password_len == 0)) return SAVE_E09_AUTH;
    uint8_t *h = b->buf;
    uint32_t total = SEC_SNAP_HEADER_SIZE + (uint32_t)b->payload_len;
    sec_copy(h + SO_MAGIC, snap_magic, 8);
    store32_le(h + SO_VERSION, 1 | (SEC_SNAP_HEADER_SIZE << 16));
    store32_le(h + SO_FLAGS, b->flags);
    store64_le(h + SO_SEQUENCE, b->sequence);
    store64_le(h + SO_CREATED, b->created_ms);
    store32_le(h + SO_ITERATIONS, b->iterations);
    store32_le(h + SO_ENTRY_COUNT, b->count);
    store32_le(h + SO_PAYLOAD_LEN, (uint32_t)b->payload_len);
    store32_le(h + SO_TOTAL_LEN, total);
    sec_copy(h + SO_SALT, b->salt, 16);
    sec_sha256(h + SEC_SNAP_HEADER_SIZE, b->payload_len, h + SO_PAYLOAD_SHA);
    sec_bzero(h + SO_AUTH_TAG, 32);
    if (authenticated) {
        uint8_t key[32];
        int rc = sec_pbkdf2_sha256(recovery_password, password_len, b->salt, 16,
                                   b->iterations, key);
        if (rc != SEC_OK) return rc;
        sec_hmac_sha256_two(key, 32, h, SEC_SNAP_HEADER_SIZE,
                            h + SEC_SNAP_HEADER_SIZE, b->payload_len, h + SO_AUTH_TAG);
        sec_bzero(key, sizeof(key));
    }
    if (total_len_out) *total_len_out = total;
    return SEC_OK;
}

int sec_snap_verify(const void *buf, size_t len,
                    const char *recovery_password, size_t password_len,
                    sec_snap_info *info_out) {
    if (info_out) sec_bzero(info_out, sizeof(*info_out));
    if (!buf || len < SEC_SNAP_HEADER_SIZE || len > SEC_SNAP_MAX_SIZE) return SAVE_E03_LENGTH;
    const uint8_t *h = (const uint8_t *)buf;
    if (!sec_consttime_eq(h + SO_MAGIC, snap_magic, 8)) return SAVE_E01_MAGIC;
    uint32_t ver = load32_le(h + SO_VERSION);
    if ((ver & 0xffffu) != 1 || (ver >> 16) != SEC_SNAP_HEADER_SIZE) return SAVE_E02_VERSION;
    uint32_t flags = load32_le(h + SO_FLAGS);
    if (flags & ~SEC_SNAP_FLAG_KNOWN) return SAVE_E04_FLAGS;
    uint32_t iterations = load32_le(h + SO_ITERATIONS);
    uint64_t sequence = load64_le(h + SO_SEQUENCE);
    int authenticated = (flags & SEC_SNAP_FLAG_AUTH) != 0;
    /* 提供口令表示调用方要求认证；禁止通过清除 AUTH 标志把认证快照
     * 降级为 integrity-only 后恢复/覆盖。无口令调用仍可显式检查后者。 */
    if (!authenticated && recovery_password && password_len != 0)
        return SAVE_E09_AUTH;
    if (sequence == 0 || sequence == SEC_U64_MAX)
        return SAVE_E10_SEQUENCE;
    if (authenticated) {
        if (iterations < SEC_PBKDF2_ITER_MIN || iterations > SEC_PBKDF2_ITER_MAX)
            return SAVE_E04_FLAGS;
    } else {
        if (iterations != 0) return SAVE_E04_FLAGS;
        for (uint32_t i = 0; i < SEC_SALT_SIZE; i++)
            if (h[SO_SALT + i] != 0) return SAVE_E04_FLAGS;
        for (uint32_t i = 0; i < 32; i++)
            if (h[SO_AUTH_TAG + i] != 0) return SAVE_E04_FLAGS;
    }
    uint32_t count = load32_le(h + SO_ENTRY_COUNT);
    uint32_t payload_len = load32_le(h + SO_PAYLOAD_LEN);
    uint32_t total_len = load32_le(h + SO_TOTAL_LEN);
    if (count == 0 || count > SEC_SNAP_MAX_FILES) return SAVE_E06_ENTRY;
    if (payload_len != len - SEC_SNAP_HEADER_SIZE || total_len != len)
        return SAVE_E03_LENGTH;
    uint8_t hash[32];
    sec_sha256(h + SEC_SNAP_HEADER_SIZE, payload_len, hash);
    if (!sec_consttime_eq(h + SO_PAYLOAD_SHA, hash, 32)) return SAVE_E08_HASH;
    size_t off = 0;
    sec_snap_info local;
    sec_bzero(&local, sizeof(local));
    for (uint32_t i = 0; i < count; i++) {
        if (payload_len - off < 8) return SAVE_E06_ENTRY;
        uint32_t id = load32_le(h + SEC_SNAP_HEADER_SIZE + off);
        uint32_t elen = load32_le(h + SEC_SNAP_HEADER_SIZE + off + 4);
        if (!valid_file_id(id) || elen > SEC_USERCONF_CAP ||
            elen > payload_len - off - 8) return SAVE_E06_ENTRY;
        for (uint32_t j = 0; j < i; j++) if (local.entry_id[j] == id) return SAVE_E07_DUPLICATE;
        local.entry_id[i] = id;
        local.entry_len[i] = elen;
        local.entry_data[i] = h + SEC_SNAP_HEADER_SIZE + off + 8;
        off += 8u + elen;
    }
    if (off != payload_len) return SAVE_E03_LENGTH;
    if (authenticated) {
        if (!recovery_password || password_len == 0) return SAVE_E09_AUTH;
        uint8_t key[32], hcopy[SEC_SNAP_HEADER_SIZE], tag[32];
        const uint8_t *salt = h + SO_SALT;
        int rc = sec_pbkdf2_sha256(recovery_password, password_len, salt, 16,
                                   iterations, key);
        if (rc != SEC_OK) return rc;
        sec_copy(hcopy, h, SEC_SNAP_HEADER_SIZE);
        sec_bzero(hcopy + SO_AUTH_TAG, 32);
        sec_hmac_sha256_two(key, 32, hcopy, sizeof(hcopy),
                            h + SEC_SNAP_HEADER_SIZE, payload_len, tag);
        sec_bzero(key, sizeof(key)); sec_bzero(hcopy, sizeof(hcopy));
        if (!sec_consttime_eq(tag, h + SO_AUTH_TAG, 32)) {
            sec_bzero(tag, sizeof(tag));
            return SAVE_E09_AUTH;
        }
        sec_bzero(tag, sizeof(tag));
    }
    local.sequence = load64_le(h + SO_SEQUENCE);
    local.created_ms = load64_le(h + SO_CREATED);
    local.flags = flags; local.iterations = iterations;
    local.entry_count = count; local.payload_len = payload_len;
    if (info_out) *info_out = local;
    sec_bzero(hash, sizeof(hash));
    return SEC_OK;
}

int sec_snap_entry(const sec_snap_info *info, uint32_t file_id,
                   const uint8_t **data, uint32_t *len) {
    if (!info || !data || !len || !valid_file_id(file_id)) return SAVE_E06_ENTRY;
    for (uint32_t i = 0; i < info->entry_count && i < SEC_SNAP_MAX_FILES; i++) {
        if (info->entry_id[i] == file_id) {
            *data = info->entry_data[i]; *len = info->entry_len[i];
            return SEC_OK;
        }
    }
    return SAVE_E06_ENTRY;
}

int sec_snap_choose(const sec_snap_info *a, int a_valid,
                    const sec_snap_info *b, int b_valid) {
    if (!a_valid && !b_valid) return SAVE_E11_SLOT;
    if (!a_valid) return 1;
    if (!b_valid) return 0;
    if (b->sequence >= a->sequence) return 1;
    return 0;
}

int sec_bypass_allowed(int dev_mode, int allow_insecure_bypass, int skip_requested) {
    return dev_mode == 1 && allow_insecure_bypass == 1 && skip_requested == 1;
}

const char *sec_error_code(int err) {
    switch (err) {
    case SEC_OK: return "SEC_OK";
    case SEC_E01_ARG: return "SEC-E01 ARG";
    case SEC_E02_BOUNDS: return "SEC-E02 BOUNDS";
    case SEC_E03_FORMAT: return "SEC-E03 FORMAT";
    case SEC_E04_RANDOM: return "SEC-E04 RANDOM";
    case SEC_E05_STATE: return "SEC-E05 STATE";
    case CRED_E01_MAGIC: return "CRED-E01 MAGIC";
    case CRED_E02_VERSION: return "CRED-E02 VERSION";
    case CRED_E03_KDF: return "CRED-E03 KDF";
    case CRED_E04_ITERATIONS: return "CRED-E04 ITERATIONS";
    case CRED_E05_SALT: return "CRED-E05 SALT";
    case CRED_E06_VERIFIER: return "CRED-E06 VERIFIER";
    case CRED_E07_PASSWORD: return "CRED-E07 PASSWORD";
    case CRED_E08_MIGRATE: return "CRED-E08 MIGRATE";
    case SAVE_E01_MAGIC: return "SAVE-E01 MAGIC";
    case SAVE_E02_VERSION: return "SAVE-E02 VERSION";
    case SAVE_E03_LENGTH: return "SAVE-E03 LENGTH";
    case SAVE_E04_FLAGS: return "SAVE-E04 FLAGS";
    case SAVE_E05_PAYLOAD: return "SAVE-E05 PAYLOAD";
    case SAVE_E06_ENTRY: return "SAVE-E06 ENTRY";
    case SAVE_E07_DUPLICATE: return "SAVE-E07 DUPLICATE";
    case SAVE_E08_HASH: return "SAVE-E08 HASH";
    case SAVE_E09_AUTH: return "SAVE-E09 AUTH";
    case SAVE_E10_SEQUENCE: return "SAVE-E10 SEQUENCE";
    case SAVE_E11_SLOT: return "SAVE-E11 SLOT";
    case SAVE_E12_IO: return "SAVE-E12 IO";
    case AUDIT_E01_FULL: return "AUDIT-E01 FULL";
    default: return "SEC-E00 UNKNOWN";
    }
}
