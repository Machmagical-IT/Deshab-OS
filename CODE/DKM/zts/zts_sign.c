/* zts_sign.c — ZTS 签名清单与验签（RSA-2048 / SHA-256 / PKCS#1 v1.5）
 *
 * 为什么需要：ZTS 的远程/离线热更通道必须能证明"这批模块确实出自厂商"。
 * 现有 CRC32 + A/B + SEQ 只能防损坏，防不了伪造与降级。本文件补上：
 *
 *   ZTS/TRUST.RSA    2048-bit 模数（256 字节，大端十进制？否，原始大端字节）
 *   ZTS/MANIFEST     文本清单：EPOCH <n>  +  每行 "<sha256hex>  <文件名>"
 *   ZTS/MANIFEST.SIG 对 MANIFEST 原始字节的 RSA-2048/SHA-256 签名（256 字节）
 *   ZTS/EPOCH        本机已接受的最高 EPOCH（"EPOCH <n>" + "CRC32 <hex>"）
 *
 * 规则（fail-closed）：
 *   - 没有 TRUST.RSA  → 未签名模式（开发机），加载不受限，日志明确标注；
 *   - 有 TRUST.RSA 但清单/签名缺失或验签失败 → 之后所有模块加载一律 ZTS-E11；
 *   - 模块文件的 SHA-256 必须与清单条目一致，未登记模块同样 ZTS-E11；
 *   - MANIFEST 的 EPOCH 低于 EPOCH 文件记录值 → 拒绝（防降级回滚攻击）。
 *
 * 依赖：仅标准整数运算，无 libc；SHA-256 与 RSA 均是本文件内自包含实现。
 */
#include "zts.h"
#include "zts_sign_kat.h"

#define SG_L            64            /* 2048 bit / 32 bit limb */
#define SG_BYTES        256
#define SG_MAX_ENTRIES  32u
#define SG_NAME_MAX     40u
#define SG_MANIFEST_MAX 8192u
#define SG_MAX_LINE     512u
#define SG_EPOCH_MAX    0xFFFFFFFFu

typedef struct {
    char name[SG_NAME_MAX];
    u8   digest[32];
} sg_entry;

/* 0 = 未签名（无公钥/未强制） / 1 = 已验签生效 / -1 = 信任根损坏或强制签名但缺失 */
static int  g_sg_state;
static int  g_sg_required;      /* FUCK [zts] require_signature */
static u32  g_sg_epoch;
static int  g_sg_entry_count;
static int  g_sg_epoch_persist_ok = 1;
static sg_entry g_sg_entries[SG_MAX_ENTRIES];
static u8   g_sg_modulus[SG_BYTES];
static u8   g_sg_manifest[SG_MANIFEST_MAX];
static u32  g_sg_manifest_len;

/* ============================================================
 * SHA-256
 * ============================================================ */
static const u32 sg_sha_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static u32 sg_rotr(u32 x, u32 n) { return (x >> n) | (x << (32 - n)); }

static void sg_sha_block(u32 st[8], const u8 p[64]) {
    u32 w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((u32)p[i * 4] << 24) | ((u32)p[i * 4 + 1] << 16) |
               ((u32)p[i * 4 + 2] << 8) | (u32)p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        u32 s0 = sg_rotr(w[i - 15], 7) ^ sg_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = sg_rotr(w[i - 2], 17) ^ sg_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = st[0], b = st[1], c = st[2], d = st[3];
    u32 e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        u32 S1 = sg_rotr(e, 6) ^ sg_rotr(e, 11) ^ sg_rotr(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = h + S1 + ch + sg_sha_k[i] + w[i];
        u32 S0 = sg_rotr(a, 2) ^ sg_rotr(a, 13) ^ sg_rotr(a, 22);
        u32 mj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void zts_sha256(const u8 *data, u32 len, u8 out[32]) {
    u32 st[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
    u32 full = len & ~63u;
    for (u32 off = 0; off < full; off += 64) sg_sha_block(st, data + off);

    u8 tail[128];
    u32 rem = len - full;
    zts_memset(tail, 0, sizeof(tail));
    if (rem) zts_memcpy(tail, data + full, rem);
    tail[rem] = 0x80;
    u32 tail_len = (rem < 56) ? 64u : 128u;
    u64 bits = (u64)len * 8;
    for (int i = 0; i < 8; i++) tail[tail_len - 1 - i] = (u8)(bits >> (i * 8));
    sg_sha_block(st, tail);
    if (tail_len == 128) sg_sha_block(st, tail + 64);

    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (u8)(st[i] >> 24);
        out[i * 4 + 1] = (u8)(st[i] >> 16);
        out[i * 4 + 2] = (u8)(st[i] >> 8);
        out[i * 4 + 3] = (u8)st[i];
    }
}

/* ============================================================
 * 大整数（32-bit limb，小端 limb 序）
 * ============================================================ */
static void bn_zero(u32 *a, int n) { for (int i = 0; i < n; i++) a[i] = 0; }

static int bn_cmp(const u32 *a, const u32 *b, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if (a[i] > b[i]) return 1;
        if (a[i] < b[i]) return -1;
    }
    return 0;
}

/* r = a - b（要求 a >= b） */
static void bn_sub(u32 *r, const u32 *a, const u32 *b, int n) {
    u64 borrow = 0;
    for (int i = 0; i < n; i++) {
        u64 t = (u64)a[i] - b[i] - borrow;
        r[i] = (u32)t;
        borrow = (t >> 63) & 1u;
    }
}

static void bn_mul(u32 *r, const u32 *a, const u32 *b, int n) {
    bn_zero(r, n * 2);
    for (int i = 0; i < n; i++) {
        u64 carry = 0;
        for (int j = 0; j < n; j++) {
            u64 t = (u64)a[i] * (u64)b[j] + (u64)r[i + j] + carry;
            r[i + j] = (u32)t;
            carry = t >> 32;
        }
        r[i + n] = (u32)carry;
    }
}

/* r = a mod m（逐位长除法；a 为 2n limb） */
static void bn_mod(u32 *r, const u32 *a, const u32 *m, int n) {
    u32 rem[SG_L + 1];
    u32 mm[SG_L + 1];
    bn_zero(rem, n + 1);
    for (int i = 0; i < n; i++) mm[i] = m[i];
    mm[n] = 0;

    for (int bit = n * 64 - 1; bit >= 0; bit--) {
        u32 carry = (a[bit >> 5] >> (bit & 31)) & 1u;
        for (int i = 0; i < n + 1; i++) {
            u32 nc = rem[i] >> 31;
            rem[i] = (rem[i] << 1) | carry;
            carry = nc;
        }
        if (bn_cmp(rem, mm, n + 1) >= 0) bn_sub(rem, rem, mm, n + 1);
    }
    for (int i = 0; i < n; i++) r[i] = rem[i];
}

/* out = base^exp mod m；exp 很小（65537），逐位平方乘 */
static void bn_modexp(u32 *out, const u32 *base, u32 exp, const u32 *m, int n) {
    u32 res[SG_L], b[SG_L], prod[SG_L * 2];
    bn_zero(res, n);
    res[0] = 1;
    for (int i = 0; i < n; i++) b[i] = base[i];

    int top = 31;
    while (top > 0 && ((exp >> top) & 1u) == 0) top--;
    for (int bit = top; bit >= 0; bit--) {
        bn_mul(prod, res, res, n);
        bn_mod(res, prod, m, n);
        if ((exp >> bit) & 1u) {
            bn_mul(prod, res, b, n);
            bn_mod(res, prod, m, n);
        }
    }
    for (int i = 0; i < n; i++) out[i] = res[i];
}

static void sg_bytes_to_bn(const u8 *in, u32 *out, int n) {
    for (int i = 0; i < n; i++) {
        int o = (n - 1 - i) * 4;
        out[i] = ((u32)in[o] << 24) | ((u32)in[o + 1] << 16) |
                 ((u32)in[o + 2] << 8) | (u32)in[o + 3];
    }
}

static void sg_bn_to_bytes(const u32 *in, u8 *out, int n) {
    for (int i = 0; i < n; i++) {
        int o = (n - 1 - i) * 4;
        out[o]     = (u8)(in[i] >> 24);
        out[o + 1] = (u8)(in[i] >> 16);
        out[o + 2] = (u8)(in[i] >> 8);
        out[o + 3] = (u8)in[i];
    }
}

/* PKCS#1 v1.5 (SHA-256) 验签：sig^65537 mod n 必须等于 EM */
static int sg_rsa_verify(const u8 *modulus, const u8 *sig, const u8 hash[32]) {
    static const u8 digest_info[19] = {
        0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20
    };
    u32 n[SG_L], s[SG_L], r[SG_L];
    u8 em[SG_BYTES];

    sg_bytes_to_bn(modulus, n, SG_L);
    sg_bytes_to_bn(sig, s, SG_L);
    if (bn_cmp(s, n, SG_L) >= 0) return -1;
    bn_modexp(r, s, 65537u, n, SG_L);
    sg_bn_to_bytes(r, em, SG_L);

    /* 00 01 FF..FF 00 || DigestInfo || digest */
    if (em[0] != 0x00 || em[1] != 0x01) return -1;
    u32 pad_end = SG_BYTES - 32 - 19;
    if (em[pad_end - 1] != 0x00) return -1;
    for (u32 i = 2; i < pad_end - 1; i++) if (em[i] != 0xFF) return -1;
    for (int i = 0; i < 19; i++) if (em[pad_end + i] != digest_info[i]) return -1;
    for (int i = 0; i < 32; i++) if (em[SG_BYTES - 32 + i] != hash[i]) return -1;
    return 0;
}

/* ============================================================
 * 文本工具
 * ============================================================ */
static int sg_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char sg_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static const char *sg_basename(const char *p) {
    const char *b = p;
    for (const char *s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}

static int sg_streq_nocase(const char *a, const char *b) {
    while (*a && *b) {
        if (sg_lower(*a) != sg_lower(*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static int sg_name_eq_nocase(const char *a, const u8 *b, u32 b_len) {
    u32 i = 0;
    while (i < b_len && a[i]) {
        if (sg_lower(a[i]) != sg_lower((char)b[i])) return 0;
        i++;
    }
    return i == b_len && a[i] == 0;
}

/* ============================================================
 * 清单解析 / 加载
 * ============================================================ */
static u32 sg_crc32(const u8 *data, u32 len) { return zts_crc32(data, len); }

static int sg_is_space(u8 c) { return c == ' ' || c == '\t'; }

static int sg_name_valid(const u8 *name, u32 len) {
    if (len == 0 || len >= SG_NAME_MAX) return 0;
    if ((len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.')) return 0;
    for (u32 i = 0; i < len; i++) {
        u8 c = name[i];
        /* 单一 ASCII 基本文件名；拒绝路径分隔符、空白、控制字符和 FAT 元字符。 */
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return 0;
    }
    return 1;
}

static int sg_epoch_value(const u8 *digits, u32 len, u32 *out) {
    if (len == 0) return 0;
    u64 v = 0;
    for (u32 i = 0; i < len; i++) {
        if (digits[i] < '0' || digits[i] > '9') return 0;
        u64 d = (u64)(digits[i] - '0');
        if (v > ((u64)SG_EPOCH_MAX - d) / 10u) return 0;
        v = v * 10u + d;
    }
    *out = (u32)v;
    return 1;
}

/* 严格解析到调用方临时表；任何一行失败都不得提交全局信任状态。 */
static int sg_parse_manifest(const u8 *data, u32 len, sg_entry *entries,
                             u32 *epoch_out, int *count_out) {
    if (!data || !entries || !epoch_out || !count_out || len > SG_MANIFEST_MAX) return -1;

    for (u32 i = 0; i < len; i++) {
        u8 c = data[i];
        if (c == 0 || c == 0x7f ||
            (c < 0x20 && c != '\n' && c != '\r' && c != '\t')) return -1;
    }

    u32 epoch = 0;
    int epoch_seen = 0;
    int count = 0;
    u32 i = 0;
    while (i < len) {
        u32 line_start = i;
        while (i < len && data[i] != '\n') i++;
        u32 line_end = i;
        if (line_end - line_start > SG_MAX_LINE) return -1;
        if (i < len) i++;
        if (line_end > line_start && data[line_end - 1] == '\r') line_end--;

        u32 p = line_start;
        while (p < line_end && sg_is_space(data[p])) p++;
        if (p >= line_end) continue;             /* 空白行 */
        if (data[p] == '#') continue;            /* 既有注释格式；其他未知行不得跳过 */

        if (line_end - p >= 5 &&
            sg_lower((char)data[p]) == 'e' &&
            sg_lower((char)data[p + 1]) == 'p' &&
            sg_lower((char)data[p + 2]) == 'o' &&
            sg_lower((char)data[p + 3]) == 'c' &&
            sg_lower((char)data[p + 4]) == 'h') {
            if (epoch_seen || count != 0) return -1;
            epoch_seen = 1;
            u32 q = p + 5;
            if (q >= line_end || !sg_is_space(data[q])) return -1;
            while (q < line_end && sg_is_space(data[q])) q++;
            u32 digits = q;
            while (q < line_end && data[q] >= '0' && data[q] <= '9') q++;
            if (q == digits) return -1;
            u32 value = 0;
            if (!sg_epoch_value(data + digits, q - digits, &value)) return -1;
            while (q < line_end && sg_is_space(data[q])) q++;
            if (q != line_end) return -1;
            epoch = value;
            continue;
        }

        /* <64 hex><至少一个空白><基本文件名> */
        if (line_end - p < 64) return -1;
        u8 digest[32];
        for (int k = 0; k < 32; k++) {
            int hi = sg_hexval((char)data[p + (u32)k * 2u]);
            int lo = sg_hexval((char)data[p + (u32)k * 2u + 1u]);
            if (hi < 0 || lo < 0) return -1;
            digest[k] = (u8)((hi << 4) | lo);
        }
        u32 q = p + 64;
        if (q >= line_end || !sg_is_space(data[q])) return -1;
        while (q < line_end && sg_is_space(data[q])) q++;
        u32 nlen = line_end - q;
        if (!sg_name_valid(data + q, nlen)) return -1;
        if ((u32)count >= SG_MAX_ENTRIES) return -1;

        for (int j = 0; j < count; j++) {
            if (sg_name_eq_nocase(entries[j].name, data + q, nlen)) {
                /* 同名重复和同文件不同摘要冲突都拒绝，不能靠后者覆盖前者。 */
                return -1;
            }
        }

        sg_entry *e = &entries[count++];
        zts_memset(e, 0, sizeof(*e));
        for (u32 k = 0; k < nlen; k++) e->name[k] = sg_lower((char)data[q + k]);
        e->name[nlen] = 0;
        zts_memcpy(e->digest, digest, 32);
    }

    /* EPOCH 必须恰好出现一次；空清单只含 EPOCH 时仍可解析。 */
    if (!epoch_seen) return -1;
    *epoch_out = epoch;
    *count_out = count;
    return 0;
}

static void sg_clear_entries(void) {
    zts_memset(g_sg_entries, 0, sizeof(g_sg_entries));
    g_sg_entry_count = 0;
}

/* EPOCH 文件："EPOCH <n>\nCRC32 <8 hex>\n"，CRC32 覆盖 "EPOCH <n>" */
static u32 sg_read_epoch_file(void) {
    u8 *data = 0;
    u32 size = 0;
    if (zts_store_read("EPOCH", &data, &size) != 0 || !data || size < 8) return 0;

    static char line[64];
    u32 n = (size < sizeof(line) - 1) ? size : (u32)(sizeof(line) - 1);
    zts_memcpy(line, data, n);
    line[n] = 0;

    /* 第一行结束位置 */
    u32 end = 0;
    while (end < n && line[end] != '\n' && line[end] != '\r') end++;

    /* 校验 CRC32 */
    u32 crc = sg_crc32((const u8 *)line, end);
    u32 p = end;
    while (p < n && (line[p] == '\n' || line[p] == '\r')) p++;
    if (p + 5 < n && sg_lower(line[p]) == 'c' && sg_lower(line[p + 1]) == 'r' &&
        sg_lower(line[p + 2]) == 'c' && line[p + 3] == '3' && line[p + 4] == '2') {
        u32 q = p + 5;
        while (q < n && line[q] == ' ') q++;
        u32 v = 0;
        for (int k = 0; k < 8 && q < n; k++, q++) {
            int h = sg_hexval(line[q]);
            if (h < 0) return 0;
            v = (v << 4) | (u32)h;
        }
        if (v != crc) {
            zts_log("[zts] EPOCH file CRC mismatch; ignoring");
            return 0;
        }
    } else {
        return 0;
    }

    /* 解析 "EPOCH <n>" */
    u32 q = 0;
    while (q < end && line[q] == ' ') q++;
    if (end - q < 6) return 0;
    q += 5; /* 跳过 "EPOCH" */
    while (q < end && line[q] == ' ') q++;
    u64 v = 0;
    while (q < end && line[q] >= '0' && line[q] <= '9') {
        v = v * 10 + (u64)(line[q] - '0');
        q++;
    }
    return (u32)v;
}

static int sg_write_epoch_file(u32 epoch) {
    char buf[64];
    int i = 0;
    const char *tag = "EPOCH ";
    while (*tag) buf[i++] = *tag++;
    char digits[12];
    int d = 0;
    if (epoch == 0) digits[d++] = '0';
    while (epoch > 0 && d < (int)sizeof(digits)) {
        digits[d++] = (char)('0' + (epoch % 10));
        epoch /= 10;
    }
    while (d > 0) buf[i++] = digits[--d];
    u32 crc = sg_crc32((const u8 *)buf, (u32)i);
    buf[i++] = '\n';
    const char *ct = "CRC32 ";
    for (const char *s = ct; *s; s++) buf[i++] = *s;
    static const char hx[] = "0123456789abcdef";
    for (int k = 7; k >= 0; k--) buf[i++] = hx[(crc >> (k * 4)) & 0xF];
    buf[i++] = '\n';

    return zts_store_write("EPOCH", (const u8 *)buf, (u32)i);
}

/* ============================================================
 * 对外接口
 * ============================================================ */
/* 信任根异常：强制签名时 fail-closed；否则降级为未签名模式并明确记录 */
static void sg_trust_fail(const char *why) {
    sg_clear_entries();
    zts_log(ZTS_E11_SIGNATURE);
    zts_log(why);
    zts_security_record(SEC_AUDIT_EVENT_SIGNATURE, -11, 2, "manifest/key failure");
    if (g_sg_required) {
        g_sg_state = -1;
    } else {
        zts_log("[zts] signature ignored (require_signature=0)");
        g_sg_state = 0;
    }
}

void zts_sign_init(int require_signature) {
    g_sg_state = 0;
    g_sg_required = require_signature ? 1 : 0;
    g_sg_epoch = 0;
    g_sg_epoch_persist_ok = 1;
    g_sg_manifest_len = 0;
    sg_clear_entries();

    u8 *key = 0, *man = 0, *sig = 0;
    u32 key_sz = 0, man_sz = 0, sig_sz = 0;

    int key_rc = zts_store_read("TRUST.RSA", &key, &key_sz);
    if (key_rc != 0 || !key) {
        if (g_sg_required) {
            zts_log(ZTS_E11_SIGNATURE);
            zts_log("[zts] require_signature=1 but TRUST.RSA missing");
            zts_security_record(SEC_AUDIT_EVENT_SIGNATURE, -11, 2, "trust root missing");
            g_sg_state = -1;
            return;
        }
        zts_log("[zts] unsigned mode: no TRUST.RSA (dev images)");
        return;
    }
    if (key_sz != SG_BYTES) {
        sg_trust_fail("[zts] TRUST.RSA has invalid length");
        return;
    }
    zts_memcpy(g_sg_modulus, key, SG_BYTES);

    if (zts_store_read("MANIFEST", &man, &man_sz) != 0 || !man || man_sz == 0) {
        sg_trust_fail("[zts] TRUST.RSA present but MANIFEST missing");
        return;
    }
    if (man_sz > SG_MANIFEST_MAX) {
        sg_trust_fail("[zts] MANIFEST exceeds fixed buffer / line limit");
        return;
    }
    zts_memcpy(g_sg_manifest, man, man_sz);
    g_sg_manifest_len = man_sz;

    if (zts_store_read("MANIFEST.SIG", &sig, &sig_sz) != 0 || !sig || sig_sz != SG_BYTES) {
        sg_trust_fail("[zts] MANIFEST.SIG missing or wrong size");
        return;
    }

    u8 hash[32];
    zts_sha256(g_sg_manifest, g_sg_manifest_len, hash);
    if (sg_rsa_verify(g_sg_modulus, sig, hash) != 0) {
        sg_trust_fail("[zts] MANIFEST signature verify failed");
        return;
    }

    sg_entry parsed[SG_MAX_ENTRIES];
    u32 parsed_epoch = 0;
    int parsed_count = 0;
    if (sg_parse_manifest(g_sg_manifest, g_sg_manifest_len, parsed,
                           &parsed_epoch, &parsed_count) != 0) {
        sg_trust_fail("[zts] MANIFEST strict parse failed");
        return;
    }

    u32 stored = sg_read_epoch_file();
    if (parsed_epoch < stored) {
        zts_log(ZTS_E11_SIGNATURE);
        zts_log("[zts] EPOCH downgrade rejected");
        zts_log_dec("  manifest=", parsed_epoch);
        zts_log_dec("  stored=", stored);
        g_sg_state = -1;
        return;
    }
    if (parsed_epoch > stored && sg_write_epoch_file(parsed_epoch) != 0) {
        g_sg_epoch_persist_ok = 0;
        sg_clear_entries();
        zts_log(ZTS_E10_STORE);
        zts_log("[zts] EPOCH persist failed; anti-rollback state not confirmed");
        if (g_sg_required) {
            zts_log(ZTS_E11_SIGNATURE);
            zts_log("[zts] signed MANIFEST refused: EPOCH cannot be persisted");
            g_sg_state = -1;
        } else {
            zts_log("[zts] degraded: signed MANIFEST ignored (require_signature=0)");
            g_sg_state = 0;
        }
        return;
    }

    /* 全部检查通过后一次性提交解析结果。 */
    zts_memcpy(g_sg_entries, parsed, (u64)parsed_count * sizeof(parsed[0]));
    g_sg_entry_count = parsed_count;
    g_sg_epoch = parsed_epoch;
    g_sg_state = 1;
    zts_log("[zts] MANIFEST verified");
    zts_log_dec("  epoch=", g_sg_epoch);
    zts_log_dec("  entries=", (u64)g_sg_entry_count);
}

int zts_sign_state(void) { return g_sg_state; }

int zts_sign_check_module(const char *file, const u8 *data, u32 size) {
    if (g_sg_state == 0) return 0;          /* 未签名模式放行 */
    if (g_sg_state < 0) {
        zts_log(ZTS_E11_SIGNATURE);
        zts_log("[zts] trust root invalid; module load refused");
        return -1;
    }
    const char *base = sg_basename(file ? file : "");
    for (int i = 0; i < g_sg_entry_count; i++) {
        if (!sg_streq_nocase(g_sg_entries[i].name, base)) continue;
        u8 digest[32];
        zts_sha256(data, size, digest);
        for (int k = 0; k < 32; k++) {
            if (digest[k] != g_sg_entries[i].digest[k]) {
                zts_log(ZTS_E11_SIGNATURE);
                zts_log("[zts] module digest mismatch:");
                zts_log(base);
                return -1;
            }
        }
        return 0;
    }
    zts_log(ZTS_E11_SIGNATURE);
    zts_log("[zts] module not in MANIFEST:");
    zts_log(base);
    return -1;
}

u32 zts_sign_epoch(void) { return g_sg_epoch; }
u32 zts_sign_entry_count(void) { return (u32)g_sg_entry_count; }
int zts_sign_required(void) { return g_sg_required; }

int zts_sign_epoch_persisted(void) { return g_sg_epoch_persist_ok; }

static int sg_parse_selftest_case(const char *text, u32 len, int expect_valid) {
    sg_entry entries[SG_MAX_ENTRIES];
    u32 epoch = 0;
    int count = 0;
    int rc = sg_parse_manifest((const u8 *)text, len, entries, &epoch, &count);
    if (!expect_valid) return rc != 0;
    return rc == 0 && epoch == 7 && count == 1;
}

/* 自检：SHA-256 已知向量 + RSA 验签已知向量（测试密钥，非生产） */
int zts_sign_selftest(void) {
    static const u8 kat_in[3] = { 'a', 'b', 'c' };
    static const u8 kat_exp[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
    };
    u8 got[32];
    zts_sha256(kat_in, 3, got);
    for (int i = 0; i < 32; i++) if (got[i] != kat_exp[i]) return 0;

    /* RSA 向量（zts_sign_kat.h，测试密钥）：签名验过 + 篡改哈希必须失败 */
    u8 h[32];
    zts_sha256((const u8 *)sg_kat_msg, (u32)(sizeof(sg_kat_msg) - 1), h);
    if (sg_rsa_verify(sg_kat_modulus, sg_kat_sig, h) != 0) return 0;
    h[0] ^= 0xFF;
    if (sg_rsa_verify(sg_kat_modulus, sg_kat_sig, h) == 0) return 0;

    /* 解析负向向量：不依赖文件系统，任何一项被放行都视为自检失败。 */
#define SG_ST_D64 "0123456789abcdef" "0123456789abcdef" \
                  "0123456789abcdef" "0123456789abcdef"
    static const char valid_manifest[] =
        "EPOCH 7\n" SG_ST_D64 "  mod.zts\n";
    if (!sg_parse_selftest_case(valid_manifest, (u32)sizeof(valid_manifest) - 1u, 1))
        return 0;

    struct sg_bad_case { const char *text; u32 len; };
#define SG_BAD(s) { (s), (u32)sizeof(s) - 1u }
    static const struct sg_bad_case bad_cases[] = {
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  mod.zts\n"
               SG_ST_D64 "  mod.zts\n"),                    /* 完全重复 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  mod.zts\n"
               SG_ST_D64 "  MOD.ZTS\n"),                    /* 大小写同名 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  mod.zts\n"
               "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
               "  MOD.ZTS\n"),                              /* 同文件冲突摘要 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  ../mod.zts\n"),      /* 父目录 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  dir\\mod.zts\n"),    /* 路径分隔符 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  bad:name.zts\n"),    /* FAT/流元字符 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  bad\x01.zts\n"),     /* 控制字符 */
        SG_BAD("EPOCH 7\n" SG_ST_D64 "  mod\0.zts\n"),       /* 嵌入 NUL */
        SG_BAD(SG_ST_D64 "  mod.zts\n"),                    /* 缺 EPOCH */
        SG_BAD("EPOCH 7\nEPOCH 8\n" SG_ST_D64 "  mod.zts\n"),/* 重复 EPOCH */
        SG_BAD("EPOCH 4294967296\n"),                       /* EPOCH 溢出 */
        SG_BAD("EPOCH 7 junk\n"),                           /* EPOCH 尾随垃圾 */
        SG_BAD("EPOCH 7\n" "g0123456789abcdef0123456789abcdef0123456789abcdef"
               "0123456789abcdef0123456789abcdef0123456789abcdef\n"), /* 坏摘要 */
        SG_BAD("EPOCH 7\nUNKNOWN LINE\n")                   /* 未知非空行 */
    };
#undef SG_BAD
    for (u32 i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
        if (!sg_parse_selftest_case(bad_cases[i].text, bad_cases[i].len, 0)) return 0;
    }

    static char many[3072];
    u32 n = 0;
    const char *ep = "EPOCH 7\n";
    while (*ep) many[n++] = *ep++;
    for (u32 i = 0; i <= SG_MAX_ENTRIES; i++) {
        for (u32 k = 0; k < 64; k++) many[n++] = 'a';
        many[n++] = ' ';
        many[n++] = ' ';
        many[n++] = 'm';
        many[n++] = (char)('0' + (i / 10u) % 10u);
        many[n++] = (char)('0' + i % 10u);
        many[n++] = '.';
        many[n++] = 'z';
        many[n++] = 't';
        many[n++] = 's';
        many[n++] = '\n';
    }
    if (!sg_parse_selftest_case(many, n, 0)) return 0;

    u8 long_line[SG_MAX_LINE + 1u];
    zts_memset(long_line, 'a', sizeof(long_line));
    sg_entry entries[SG_MAX_ENTRIES];
    u32 epoch = 0;
    int count = 0;
    if (sg_parse_manifest(long_line, sizeof(long_line), entries, &epoch, &count) == 0)
        return 0;
#undef SG_ST_D64
    return 1;
}
