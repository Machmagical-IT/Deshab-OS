/* driver_hash.c — DRIVER.SHA 解析与 ELF 加载前完整性校验。
 * 注意：清单不是签名；它与 FUCK/驱动同处可写 ESP，只能防损坏和构建漂移。 */

#include <utsm/dkm.h>
#include <utsm/sha256.h>
#include <utsm/log.h>
#include <utsm/panic.h>
#include "../kernel/ini_parser.h"
#include "../arch/x86_64/limine.h"

extern volatile struct limine_module_request g_module_request;
extern const ini_config *utsm_boot_cfg_get(void);

static const char *g_hash_text;
static u64 g_hash_size;
static int g_hash_probed;
static int g_require_hashes;

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int path_eq(const char *manifest_path, const char *line_path, u64 len) {
    while (len && (line_path[0] == '/' || line_path[0] == '\\')) { line_path++; len--; }
    /* 引导器可能写 /SYSTEM/driver/...，manifest 用 driver/...。 */
    if (len >= 7) {
        const char *prefix = line_path;
        const char *sys = "SYSTEM/";
        u64 i = 0;
        for (; i < 7 && i < len; i++) {
            char a = prefix[i];
            if (a == '\\') a = '/';
            if (a != sys[i]) break;
        }
        if (i == 7) { line_path += 7; len -= 7; }
    }
    u64 n = 0;
    while (manifest_path[n]) n++;
    if (n != len) return 0;
    for (u64 i = 0; i < n; i++) {
        char a = line_path[i], b = manifest_path[i];
        if (a == '\\') a = '/';
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}

static void hash_init_source(void) {
    if (g_hash_probed) return;
    g_hash_probed = 1;
    const ini_config *cfg = utsm_boot_cfg_get();
    if (cfg) {
        /* 默认开发审计；release 配置显式置 1。 */
        g_require_hashes = ini_get_bool(cfg, "security", "require_driver_hashes", 0);
    }
    struct limine_module_response *rsp = g_module_request.response;
    if (!rsp) return;
    for (u64 i = 0; i < rsp->module_count; i++) {
        struct limine_file *f = rsp->modules[i];
        if (!f || !f->cmdline) continue;
        const char *c = f->cmdline;
        const char want[] = "dkm:hashes";
        u32 n = 0;
        while (want[n]) n++;
        u32 m = 0;
        while (c[m]) m++;
        if (m == n) {
            u32 k = 0;
            while (k < n && c[k] == want[k]) k++;
            if (k == n) {
                g_hash_text = (const char *)f->address;
                g_hash_size = f->size;
                log_info("[DKM] DRIVER.SHA loaded");
                return;
            }
        }
    }
}

const char *dkm_hash_for_path(const char *path) {
    hash_init_source();
    if (!g_hash_text || !path) return 0;
    u64 pos = 0;
    while (pos < g_hash_size) {
        u64 line_start = pos;
        while (pos < g_hash_size && g_hash_text[pos] != '\n') pos++;
        u64 line_end = pos;
        if (pos < g_hash_size) pos++;
        while (line_start < line_end &&
               (g_hash_text[line_start] == ' ' || g_hash_text[line_start] == '\t' ||
                g_hash_text[line_start] == '\r')) line_start++;
        if (line_end - line_start < 66) continue;
        u64 p = line_start + 64;
        if (g_hash_text[p] != ' ' && g_hash_text[p] != '\t') continue;
        while (p < line_end && (g_hash_text[p] == ' ' || g_hash_text[p] == '\t')) p++;
        while (line_end > p && (g_hash_text[line_end - 1] == '\r' ||
                                g_hash_text[line_end - 1] == ' ' ||
                                g_hash_text[line_end - 1] == '\t')) line_end--;
        if (path_eq(path, g_hash_text + p, line_end - p))
            return g_hash_text + line_start; /* 仅保证前 64 字节可读 */
    }
    return 0;
}

static int parse_expected(const char *hex, u8 out[32]) {
    if (!hex) return -1;
    for (u32 i = 0; i < 32; i++) {
        int hi = hexval(hex[i*2]), lo = hexval(hex[i*2+1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (u8)((hi << 4) | lo);
    }
    return 0;
}

int dkm_driver_hash_verify(const void *address, u64 size, const char *expected_hex) {
    hash_init_source();
    u8 actual[32], expected[32];
    utsm_sha256(address, (usize)size, actual);

    if (!expected_hex || parse_expected(expected_hex, expected) != 0) {
        if (g_require_hashes) {
            log_error("[DKM] driver hash missing");
            panic_full("DKM-E55 DRIVER HASH MISSING",
                       "require_driver_hashes=1 but DRIVER.SHA entry is absent/invalid", 0);
            return -1;
        }
        log_warn("[DKM-AUDIT] driver hash missing; dev audit allowed");
        return 0;
    }

    u8 diff = 0;
    for (u32 i = 0; i < 32; i++) diff |= actual[i] ^ expected[i];
    if (diff) {
        log_error("[DKM] driver SHA-256 mismatch");
        panic_full("DKM-E54 DRIVER HASH MISMATCH",
                   "driver ELF changed after build; refusing driver_init", 0);
        return -1;
    }
    return 0;
}

int dkm_driver_hash_selftest(void) {
    static const char msg[] = "abc";
    static const u8 expect[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    u8 actual[32];
    utsm_sha256(msg, 3, actual);
    u8 diff = 0;
    for (u32 i = 0; i < 32; i++) diff |= actual[i] ^ expect[i];
    log_hex64("[DKM] SHA-256 abc vector diff=", diff);
    return diff ? -1 : 0;
}
