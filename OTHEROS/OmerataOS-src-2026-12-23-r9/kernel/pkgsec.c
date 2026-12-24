#include "pkgsec.h"
#include "sha256.h"
#include "ext4.h"
#include "settings.h"

/* Built-in publisher key for HMAC-SHA256 package signatures.  This is a
   symmetric trust anchor: it detects unsigned and modified packages, and it
   is kept in the kernel rather than in the package.  It is not a replacement
   for hardware-backed public-key boot; that needs UEFI Secure Boot keys. */
static const uint8_t pkg_key[32] = {
    0x4F,0x6D,0x65,0x72,0x61,0x74,0x61,0x2D,0x50,0x6B,0x67,0x2D,0x4B,0x65,0x79,
    0x2D,0x32,0x30,0x32,0x36,0x2D,0x53,0x65,0x63,0x2D,0x41,0x75,0x74,0x68,0x2D,0x76
};

static int copy_msg(char *msg, int mlen, const char *s)
{
    int i = 0;
    if (!msg || mlen <= 0) return -1;
    while (s && s[i] && i < mlen - 1) { msg[i] = s[i]; i++; }
    msg[i] = 0;
    return 0;
}

void pkg_hex32(const uint8_t *d, char out[65])
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[i*2] = hx[d[i] >> 4]; out[i*2+1] = hx[d[i] & 15]; }
    out[64] = 0;
}

int pkg_hex_ok(const char *s, int n)
{
    if (!s || n != 64) return 0;
    for (int i = 0; i < n; i++) if (!((s[i] >= '0' && s[i] <= '9') ||
        (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F'))) return 0;
    return 1;
}

static int hex2(const char *s, uint8_t *out, int n)
{
    if (!pkg_hex_ok(s, n)) return -1;
    for (int i = 0; i < 32; i++) {
        int a = s[i*2], b = s[i*2+1];
        a = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : a - 'A' + 10;
        b = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : b - 'A' + 10;
        out[i] = (uint8_t)((a << 4) | b);
    }
    return 0;
}

/* Copy a line value from key= to the end of the line.  Returns 1 if found. */
static int field(const char *data, uint32_t len, const char *key, char *out, int cap)
{
    uint32_t i = 0, kl = (uint32_t)strlen(key);
    int found = 0;
    while (i < len) {
        uint32_t e = i;
        while (e < len && data[e] != '\n' && data[e] != '\r') e++;
        if (e - i >= kl + 1 && !memcmp(data + i, key, kl) && data[i + kl] == '=') {
            if (found) return -2;
            int n = (int)(e - i - kl - 1);
            if (n >= cap) n = cap - 1;
            for (int j = 0; j < n; j++) out[j] = data[i + kl + 1 + j];
            out[n] = 0;
            found = 1;
        }
        i = e;
        while (i < len && (data[i] == '\n' || data[i] == '\r')) i++;
    }
    return found;
}

static int is_key_line(const char *p, uint32_t n, const char *key)
{
    uint32_t kl = (uint32_t)strlen(key);
    return n >= kl + 1 && !memcmp(p, key, kl) && p[kl] == '=';
}

/* Canonical body = package text without the sha256= and sig= lines.  The
   digest and signature cover every other byte, so metadata cannot be edited
   without invalidating the package. */
static int body_copy(const char *data, uint32_t len, char *out, uint32_t cap,
                     uint32_t *out_len, int strip_crc)
{
    uint32_t i = 0, o = 0;
    while (i < len) {
        uint32_t e = i;
        while (e < len && data[e] != '\n') e++;
        uint32_t n = e - i;
        int skip = is_key_line(data + i, n, "sha256") || is_key_line(data + i, n, "sig");
        if (strip_crc && is_key_line(data + i, n, "crc")) skip = 1;
        if (!skip) {
            uint32_t need = n + (e < len ? 1 : 0);
            if (o + need > cap) return -1;
            memcpy(out + o, data + i, n);
            o += n;
            if (e < len) out[o++] = '\n';
        }
        i = e + (e < len ? 1 : 0);
    }
    *out_len = o;
    return 0;
}

static int crc_line(const char *data, uint32_t len, uint32_t *crc, int *have)
{
    *have = 0;
    uint32_t i = 0;
    while (i < len) {
        uint32_t e = i;
        while (e < len && data[e] != '\n' && data[e] != '\r') e++;
        if (is_key_line(data + i, e - i, "crc")) {
            uint32_t h = 0;
            for (uint32_t j = i + 4; j < e; j++) {
                char c = data[j];
                int d = (c >= '0' && c <= '9') ? c - '0' :
                        (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                        (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                if (d < 0) return -1;
                h = (h << 4) | (uint32_t)d;
            }
            *crc = h; *have = 1;
            return (int)i;
        }
        i = e;
        while (i < len && (data[i] == '\n' || data[i] == '\r')) i++;
    }
    return -1;
}

static uint32_t crc32_bytes(const char *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint8_t)data[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t caps_parse(const char *s)
{
    uint32_t caps = 0;
    if (!s || !s[0]) return 0;
    if (s[0] >= '0' && s[0] <= '9') {
        for (int i = 0; s[i]; i++) {
            int d = (s[i] >= '0' && s[i] <= '9') ? s[i] - '0' :
                    (s[i] >= 'a' && s[i] <= 'f') ? s[i] - 'a' + 10 : -1;
            if (d < 0) return 0;
            caps = (caps << 4) | (uint32_t)d;
        }
        return caps;
    }
    char name[12];
    int n = 0;
    for (const char *p = s;; p++) {
        if (*p == ',' || *p == 0 || n >= 11) {
            name[n] = 0;
            if (!strcmp(name, "ui")) caps |= PKG_CAP_UI;
            else if (!strcmp(name, "fs-read")) caps |= PKG_CAP_FS_READ;
            else if (!strcmp(name, "fs-write")) caps |= PKG_CAP_FS_WRITE;
            else if (!strcmp(name, "net")) caps |= PKG_CAP_NET;
            else if (!strcmp(name, "install")) caps |= PKG_CAP_INSTALL;
            n = 0;
            if (!*p) break;
        } else name[n++] = *p;
    }
    return caps;
}

static int text_level(pkg_sec_t *r)
{
    if (r->have_sha && r->have_sig && r->sig_ok) return PKG_LEVEL_SIGNED;
    if (r->have_sha) return PKG_LEVEL_SHA;
    return PKG_LEVEL_LEGACY;
}

int pkg_verify_text(const char *data, uint32_t len, pkg_sec_t *r)
{
    if (!r) return -1;
    memset(r, 0, sizeof(*r));
    r->size = len;
    if (!data || len < 11) { copy_msg(r->error, sizeof(r->error), "package is too short"); r->level = PKG_LEVEL_NONE; return -2; }
    if (strncmp(data, "OMERATAPKG1", 11) && strncmp(data, "OMERATAAPP1", 11)) {
        copy_msg(r->error, sizeof(r->error), "missing OMERATAPKG1 header");
        r->level = PKG_LEVEL_NONE; return -3;
    }

    char sha[80], sig[80], id[24], caps[80];
    int hsha = field(data, len, "sha256", sha, sizeof(sha));
    int hsig = field(data, len, "sig", sig, sizeof(sig));
    int hid = field(data, len, "id", id, sizeof(id));
    int hcap = field(data, len, "caps", caps, sizeof(caps));
    if (hsha == -2 || hsig == -2) {
        copy_msg(r->error, sizeof(r->error), "duplicate sha256/sig field");
        r->level = PKG_LEVEL_NONE; return -4;
    }
    if (hsha == 1) {
        if (hex2(sha, r->digest, 64)) {
            copy_msg(r->error, sizeof(r->error), "sha256 must be 64 hex chars");
            r->level = PKG_LEVEL_NONE; return -5;
        }
        r->have_sha = 1;
    }
    if (hsig == 1) {
        if (hex2(sig, r->sig, 64)) {
            copy_msg(r->error, sizeof(r->error), "sig must be 64 hex chars");
            r->level = PKG_LEVEL_NONE; return -5;
        }
        r->have_sig = 1;
    }
    if (hid == 1) {
        int i = 0; while (id[i] && i < 23) { r->id[i] = id[i]; i++; } r->id[i] = 0;
    }
    if (hcap == 1) r->caps = caps_parse(caps);

    /* Legacy CRC is still checked when no SHA is supplied. */
    uint32_t want_crc = 0; int have_crc = 0;
    int crc_at = crc_line(data, len, &want_crc, &have_crc);
    if (crc_at >= 0) {
        r->crc = want_crc;
        uint32_t calc = crc32_bytes(data, (uint32_t)crc_at);
        if (calc != want_crc) {
            copy_msg(r->error, sizeof(r->error), "CRC32 mismatch");
            r->level = PKG_LEVEL_NONE; return -6;
        }
    } else if (!r->have_sha) {
        copy_msg(r->error, sizeof(r->error), "missing crc= checksum");
        r->level = PKG_LEVEL_NONE; return -7;
    }

    if (r->have_sha) {
        char body[PKG_MAX + 2];
        uint32_t blen = 0;
        if (body_copy(data, len, body, PKG_MAX, &blen, 0)) {
            copy_msg(r->error, sizeof(r->error), "package body too large");
            r->level = PKG_LEVEL_NONE; return -8;
        }
        uint8_t calc[32];
        sha256(body, blen, calc);
        int diff = 0;
        for (int i = 0; i < 32; i++) diff |= calc[i] ^ r->digest[i];
        if (diff) {
            copy_msg(r->error, sizeof(r->error), "SHA-256 mismatch");
            r->level = PKG_LEVEL_NONE; return -9;
        }
        if (r->have_sig) {
            uint8_t mac[32];
            hmac_sha256(pkg_key, sizeof(pkg_key), r->digest, 32, mac);
            diff = 0;
            for (int i = 0; i < 32; i++) diff |= mac[i] ^ r->sig[i];
            if (diff) {
                copy_msg(r->error, sizeof(r->error), "publisher signature mismatch");
                r->level = PKG_LEVEL_NONE; return -10;
            }
            r->sig_ok = 1;
        }
    }

    r->level = text_level(r);
    r->valid = (r->level >= PKG_LEVEL_SIGNED);
    if (r->level == PKG_LEVEL_LEGACY)
        copy_msg(r->error, sizeof(r->error), "legacy CRC package: unsigned");
    else if (r->level == PKG_LEVEL_SHA)
        copy_msg(r->error, sizeof(r->error), "SHA-256 only: unsigned");
    else
        copy_msg(r->error, sizeof(r->error), "signature verified");
    return 0;
}

int pkg_verify_file(const char *path, pkg_sec_t *out)
{
    if (!path || !out) return -1;
    memset(out, 0, sizeof(*out));
    fs_node_t n;
    if (fs_stat(path, &n) != 0 || n.type != FS_TYPE_FILE) {
        out->level = PKG_LEVEL_NONE;
        copy_msg(out->error, sizeof(out->error), "package not found");
        return -2;
    }
    if (n.size > PKG_MAX) {
        out->level = PKG_LEVEL_NONE;
        copy_msg(out->error, sizeof(out->error), "package exceeds 8 KiB limit");
        return -3;
    }
    char *buf = (char *)kmalloc(PKG_MAX + 2);
    if (!buf) {
        out->level = PKG_LEVEL_NONE;
        copy_msg(out->error, sizeof(out->error), "out of memory");
        return -4;
    }
    uint32_t sz = 0;
    int rc = fs_readfile(path, buf, PKG_MAX, &sz);
    if (rc != 0 || !sz || sz != n.size) {
        kfree(buf);
        out->level = PKG_LEVEL_NONE;
        copy_msg(out->error, sizeof(out->error), "cannot read package");
        return -5;
    }
    buf[sz] = 0;
    rc = pkg_verify_text(buf, sz, out);
    kfree(buf);
    return rc;
}

int pkg_build_signed(const char *body, uint32_t len, char *out, uint32_t cap,
                     char *msg, int mlen)
{
    if (!body || !out || cap < len + 160) {
        copy_msg(msg, mlen, "package buffer too small");
        return -1;
    }
    char canon[PKG_MAX + 2];
    uint32_t clen = 0;
    if (body_copy(body, len, canon, PKG_MAX, &clen, 1)) {
        copy_msg(msg, mlen, "package body too large");
        return -2;
    }
    if (!clen || strncmp(canon, "OMERATAPKG1", 11) && strncmp(canon, "OMERATAAPP1", 11)) {
        copy_msg(msg, mlen, "missing package header");
        return -3;
    }
    uint8_t digest[32], sig[32];
    sha256(canon, clen, digest);
    hmac_sha256(pkg_key, sizeof(pkg_key), digest, 32, sig);
    char hx[65];
    uint32_t o = 0;
    memcpy(out, canon, clen); o = clen;
    if (o && out[o-1] != '\n') out[o++] = '\n';
    pkg_hex32(digest, hx);
    int room = (int)(cap - o);
    ksnprintf(out + o, (uint32_t)room, "sha256=%s\n", hx);
    o += (uint32_t)strlen(out + o);
    pkg_hex32(sig, hx);
    room = (int)(cap - o);
    ksnprintf(out + o, (uint32_t)room, "sig=%s\n", hx);
    o += (uint32_t)strlen(out + o);
    copy_msg(msg, mlen, "signed + sha256");
    return (int)o;
}

int pkg_report_text(const pkg_sec_t *r, char *out, int cap)
{
    if (!r || !out || cap < 72) return -1;
    char hx[65];
    pkg_hex32(r->digest, hx);
    const char *st = r->level >= PKG_LEVEL_SIGNED ? "signature ok" :
                     r->level == PKG_LEVEL_SHA ? "sha256 ok / unsigned" :
                     "legacy crc / unsigned";
    ksnprintf(out, (size_t)cap, "%s sha256=%.16s caps=%x id=%s", st, hx,
              (unsigned)r->caps, r->id[0] ? r->id : "-");
    return (int)strlen(out);
}

/* /bin/apps.sha256 lines: <64 hex>  <absolute path> */
int pkg_bin_trusted(const char *path, const void *data, uint32_t len)
{
    if (!path || !data) return 0;
    char *buf = (char *)kmalloc(4096);
    if (!buf) return 0;
    uint32_t sz = 0;
    if (fs_readfile("/bin/apps.sha256", buf, 4096, &sz) != 0 || !sz) { kfree(buf); return 0; }
    buf[sz] = 0;
    uint8_t hash[32];
    sha256(data, len, hash);
    char hex[65];
    pkg_hex32(hash, hex);
    int trusted = 0;
    uint32_t i = 0;
    while (i < sz) {
        uint32_t e = i;
        while (e < sz && buf[e] != '\n' && buf[e] != '\r') e++;
        uint32_t n = e - i;
        if (n > 66 && pkg_hex_ok(buf + i, 64)) {
            uint32_t p = 64;
            while (p < n && (buf[i+p] == ' ' || buf[i+p] == '\t')) p++;
            uint32_t pl = n - p;
            if (pl == strlen(path) && !memcmp(buf + i + p, path, pl) &&
                !memcmp(buf + i, hex, 64)) { trusted = 1; break; }
        }
        i = e;
        while (i < sz && (buf[i] == '\n' || buf[i] == '\r')) i++;
    }
    kfree(buf);
    return trusted;
}
