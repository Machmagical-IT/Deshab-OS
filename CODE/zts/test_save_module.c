/* Host harness for save_module.c. No real FAT32/ESP access. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static void *h_alloc(uint64_t n) { return malloc((size_t)n); }
static void h_free(void *p) { free(p); }
static void h_log(const char *level, const char *msg) { (void)level; (void)msg; }
static uint64_t h_now(void) { return 1700000000000ULL; }
static void *h_memcpy(void *d, const void *s, uint64_t n) { return memcpy(d, s, (size_t)n); }
static void *h_memset(void *d, int c, uint64_t n) { return memset(d, c, (size_t)n); }
static int h_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static uint32_t h_crc(const void *p, uint64_t n) { (void)p; (void)n; return 0; }

#include "modules/save_module.c"

static uint8_t disk_user[2048], disk_first[64], disk_a[SEC_SNAP_MAX_SIZE], disk_b[SEC_SNAP_MAX_SIZE];
static uint32_t disk_user_len, disk_first_len, disk_a_len, disk_b_len;
static uint8_t readbuf[SEC_SNAP_MAX_SIZE];
static int fail_write;
static int fail_read_slot;
static int fail_stat_slot;
static int cfg_missing;
static int status_missing;
static int status_bad_size;
static int audit_events;

static const char *canonical(const char *name) {
    if (!strcmp(name, "USER    CON")) return "user";
    if (!strcmp(name, "FIRSTINTXT") || !strcmp(name, "firstInit.txt")) return "first";
    if (!strcmp(name, "SAVEAP  BIN")) return "a";
    if (!strcmp(name, "SAVEAN  BIN")) return "b";
    return 0;
}

static int h_read(const char *name, uint8_t **out, uint32_t *len) {
    const char *id = canonical(name);
    if (fail_read_slot && id && (!strcmp(id, "a") || !strcmp(id, "b"))) return -5;
    if (!id) return -4;
    uint8_t *src; uint32_t n;
    if (!strcmp(id, "user")) { src = disk_user; n = disk_user_len; }
    else if (!strcmp(id, "first")) { src = disk_first; n = disk_first_len; }
    else if (!strcmp(id, "a")) { src = disk_a; n = disk_a_len; }
    else { src = disk_b; n = disk_b_len; }
    if (!n) return -4;
    /* Match fat32.c: one reused read buffer; later reads overwrite earlier data. */
    memcpy(readbuf, src, n);
    *out = readbuf; *len = n;
    return 0;
}

static int h_write(const char *name, const uint8_t *data, uint32_t len) {
    if (fail_write) return -5;
    const char *id = canonical(name);
    if (!id || len > SEC_SNAP_MAX_SIZE) return -2;
    if (!strcmp(id, "user")) { memcpy(disk_user, data, len); disk_user_len = len; }
    else if (!strcmp(id, "first")) { memcpy(disk_first, data, len); disk_first_len = len; }
    else if (!strcmp(id, "a")) { memcpy(disk_a, data, len); disk_a_len = len; }
    else { memcpy(disk_b, data, len); disk_b_len = len; }
    return 0;
}

static int h_stat(const char *name, uint32_t *size) {
    const char *id = canonical(name);
    if (fail_stat_slot && id && (!strcmp(id, "a") || !strcmp(id, "b"))) return -5;
    if (!id) return -4;
    uint32_t n = !strcmp(id, "user") ? disk_user_len :
                 !strcmp(id, "first") ? disk_first_len :
                 !strcmp(id, "a") ? disk_a_len : disk_b_len;
    if (!n) return -4;
    *size = n;
    return 0;
}

static const char *h_cfg(const char *section, const char *key) {
    if (cfg_missing) return 0;
    if (!strcmp(section, "panic") && !strcmp(key, "mode")) return "strict";
    if (!strcmp(section, "boot") && !strcmp(key, "dev_mode")) return "1";
    if (!strcmp(section, "security") && !strcmp(key, "allow_insecure_bypass")) return "0";
    if (!strcmp(section, "security") && !strcmp(key, "allow_legacy_userconf")) return "0";
    if (!strcmp(section, "dsk") && (!strcmp(key, "skip_login") || !strcmp(key, "skip_firstinit"))) return "0";
    return 0;
}

static security_status h_status;
static int h_security_status(security_status *st) {
    if (status_missing) return -1;
    *st = h_status;
    if (status_bad_size) st->size = 4;
    return 0;
}
static int h_audit_recent(sec_audit_event *events, uint32_t max, uint32_t *count) {
    (void)events; (void)max; *count = 0; return 0;
}
static int h_audit_push(const sec_audit_event *ev) {
    if (ev->event_type == SEC_AUDIT_EVENT_BASELINE) audit_events++;
    return 0;
}

static int h_bus(const char *name, void **fn) {
    if (!strcmp(name, "srv.fs.fat32.read_path")) { *fn = (void *)h_read; return 0; }
    if (!strcmp(name, "srv.fs.fat32.write_root_file")) { *fn = (void *)h_write; return 0; }
    if (!strcmp(name, "srv.fs.fat32.stat_root")) { *fn = (void *)h_stat; return 0; }
    if (!strcmp(name, "kern.config.get")) {
        if (cfg_missing) return -1;
        *fn = (void *)h_cfg; return 0;
    }
    if (!strcmp(name, "srv.security.status")) {
        if (status_missing) return -1;
        *fn = (void *)h_security_status; return 0;
    }
    if (!strcmp(name, "srv.security.audit_recent")) { *fn = (void *)h_audit_recent; return 0; }
    if (!strcmp(name, "srv.security.audit")) { *fn = (void *)h_audit_push; return 0; }
    return -1;
}

zts_api_table *zts_api;
static zts_api_table api;

static int exec(const char *command, zts_save_response *r) {
    memset(r, 0, sizeof(*r));
    return save_exec((void *)command, r, 0);
}

int main(void) {
    memset(&api, 0, sizeof(api));
    api.alloc = h_alloc; api.free = h_free; api.log_print = h_log;
    api.time_ms = h_now; api.memcpy = h_memcpy; api.memset = h_memset;
    api.strcmp = h_strcmp; api.crc32 = h_crc; api.bus_probe = h_bus;
    zts_api = &api;
    save_init(&api);
    memset(&h_status, 0, sizeof(h_status));
    h_status.version = SECURITY_STATUS_VERSION;
    h_status.size = sizeof(h_status);
    h_status.sign_state = 1;
    h_status.sign_epoch_persist = 1;
    h_status.entropy_flags = SEC_ENTROPY_TSC | SEC_ENTROPY_WEAK;
    h_status.flags = SEC_STATUS_SIGN_REQUIRED | SEC_STATUS_CONFIG_KNOWN |
                     SEC_STATUS_PANIC_KNOWN | SEC_STATUS_WEAK_ENTROPY;

    const char *uc = "DESHAB_USERCONF_V2\nkdf=PBKDF2-HMAC-SHA256\niterations=10000\n"
                     "salt=000102030405060708090a0b0c0d0e0f\n"
                     "verifier=0000000000000000000000000000000000000000000000000000000000000000\n"
                     "username=tester\nnetwork.password=secret\n";
    disk_user_len = (uint32_t)strlen(uc); memcpy(disk_user, uc, disk_user_len);
    disk_first_len = 3; memcpy(disk_first, "1\n0", 3);

    zts_save_response r;
    assert(exec("ping", &r) == 0 && strstr(r.text, "pong"));
    assert(exec("unknown", &r) == SEC_E03_FORMAT && strstr(r.text, "SEC-E03"));
    assert(exec("", &r) == 0 && strstr(r.text, "security="));
    char too_long[257]; memset(too_long, 'x', 256); too_long[256] = 0;
    assert(exec(too_long, &r) == SEC_E02_BOUNDS);
    assert(exec("baseline", &r) == 0 && strstr(r.text, "network-secret=PLAINTEXT"));
    if (!strstr(r.text, "panic-mode=strict") || !strstr(r.text, "entropy=TSC-WEAK") ||
        !strstr(r.text, "unknown=0") || !strstr(r.text, "critical=0")) {
        fprintf(stderr, "baseline mismatch:\n%s\n", r.text);
        return 1;
    }
    assert(strstr(r.text, "panic-mode=strict") && strstr(r.text, "entropy=TSC-WEAK") &&
           strstr(r.text, "unknown=0") && strstr(r.text, "critical=0"));

    h_status.flags &= ~SEC_STATUS_SIGN_REQUIRED; h_status.sign_state = 0;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "zts-signature=disabled"));
    h_status.flags |= SEC_STATUS_SIGN_REQUIRED; h_status.sign_state = -1;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "CRITICAL zts-signature=enforcement-failed"));
    h_status.sign_state = 1;
    h_status.flags |= SEC_STATUS_LEGACY_ALLOWED | SEC_STATUS_BYPASS_ACTIVE;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "legacy-credential-migration=allowed") &&
           strstr(r.text, "CRITICAL auth-bypass=ACTIVE"));
    h_status.flags &= ~(SEC_STATUS_LEGACY_ALLOWED | SEC_STATUS_BYPASS_ACTIVE);
    status_missing = 1;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "CRITICAL security-status UNKNOWN"));
    status_missing = 0; status_bad_size = 1;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "CRITICAL security-status UNKNOWN"));
    status_bad_size = 0;
    cfg_missing = 1;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "UNKNOWN configuration=UNAVAILABLE"));
    cfg_missing = 0;
    fail_stat_slot = 1;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "UNKNOWN recovery-snapshot=I/O-ERROR"));
    fail_stat_slot = 0;

    text_out tiny; char tiny_buf[8];
    out_init(&tiny, tiny_buf, sizeof(tiny_buf));
    out_puts(&tiny, "abcdefghij");
    assert(tiny.len == 7 && !strcmp(tiny_buf, "abcdefg"));
    out_init(&tiny, 0, 0); out_puts(&tiny, "safe");
    assert(tiny.len == 0);
    assert(save_exec((void *)"status", 0, 0) == 0);

    assert(exec("snapshot create|recovery-pass", &r) == 0);
    assert(disk_a_len > 128 && disk_b_len == 0); /* sequence 1 -> A */
    uint8_t saved_user[2048], saved_first[64];
    memcpy(saved_user, disk_user, disk_user_len);
    memcpy(saved_first, disk_first, disk_first_len);

    /* Recreate with the same key advances to B and exercises reused read buffer. */
    assert(exec("snapshot create|recovery-pass", &r) == 0);
    assert(disk_b_len > 128);
    assert(exec("snapshot verify 0|recovery-pass", &r) == 0);
    assert(exec("snapshot verify 0|wrong-pass", &r) == SAVE_E09_AUTH);

    /* Wrong key cannot create a third snapshot or overwrite either slot. */
    uint8_t old_a[SEC_SNAP_MAX_SIZE], old_b[SEC_SNAP_MAX_SIZE];
    uint32_t old_a_len = disk_a_len, old_b_len = disk_b_len;
    memcpy(old_a, disk_a, old_a_len); memcpy(old_b, disk_b, old_b_len);
    assert(exec("snapshot create|wrong-pass", &r) < 0);
    assert(disk_a_len == old_a_len && disk_b_len == old_b_len);
    assert(!memcmp(disk_a, old_a, old_a_len) && !memcmp(disk_b, old_b, old_b_len));

    /* Change live files, restore A, and verify independent entry copies survive
     * the FAT32 readback alias. */
    memset(disk_user, 'X', 32); disk_user_len = 32;
    memset(disk_first, '0', 1); disk_first_len = 1;
    assert(exec("snapshot restore 0|recovery-pass", &r) == 0);
    assert(disk_user_len == strlen(uc) && !memcmp(disk_user, saved_user, disk_user_len));
    assert(disk_first_len == 3 && !memcmp(disk_first, saved_first, 3));

    /* Write failure is reported; slot data remains untouched. */
    fail_write = 1;
    assert(exec("snapshot restore 0|recovery-pass", &r) == SAVE_E12_IO);
    fail_write = 0;

    /* Unknown slot read state blocks replacement; explicit corruption is reported. */
    fail_read_slot = 1;
    assert(exec("snapshot create|recovery-pass", &r) == SAVE_E11_SLOT);
    fail_read_slot = 0;
    uint8_t corrupted[SEC_SNAP_MAX_SIZE];
    memcpy(corrupted, disk_a, disk_a_len);
    disk_a[disk_a_len - 1] ^= 1;
    assert(exec("baseline", &r) == 0 && strstr(r.text, "CRITICAL recovery-snapshot=CORRUPT"));
    memcpy(disk_a, corrupted, disk_a_len);

    /* Integrity-only initialisation works only when both slots are absent. */
    memset(disk_a, 0, sizeof(disk_a)); disk_a_len = 0;
    memset(disk_b, 0, sizeof(disk_b)); disk_b_len = 0;
    assert(exec("snapshot create", &r) == 0 && strstr(r.text, "INTEGRITY-ONLY"));
    assert(exec("snapshot verify 0", &r) == 0);
    assert(exec("snapshot verify 0|recovery-pass", &r) == SAVE_E09_AUTH);

    /* A valid authenticated slot at max sequence cannot wrap to zero. */
    memset(disk_a, 0, sizeof(disk_a)); disk_a_len = 0;
    memset(disk_b, 0, sizeof(disk_b)); disk_b_len = 0;
    assert(exec("snapshot create|recovery-pass", &r) == 0);
    uint64_t max = UINT64_MAX;
    memcpy(disk_a + 16, &max, 8);
    uint8_t tag_zero[32] = {0};
    memcpy(disk_a + 96, tag_zero, 32);
    uint8_t key[32];
    sec_pbkdf2_sha256((const uint8_t *)"recovery-pass", 13, disk_a + 48, 16, 10000, key);
    uint8_t hcopy[128]; memcpy(hcopy, disk_a, 128); memset(hcopy + 96, 0, 32);
    sec_hmac_sha256_two(key, 32, hcopy, 128, disk_a + 128, disk_a_len - 128, disk_a + 96);
    sec_bzero(key, sizeof(key));
    uint32_t before = disk_a_len;
    memcpy(old_a, disk_a, disk_a_len);
    assert(exec("snapshot create|recovery-pass", &r) == SAVE_E10_SEQUENCE);
    assert(disk_a_len == before && !memcmp(disk_a, old_a, before));

    puts("save_module host harness: all checks PASS");
    return 0;
}
