/* save_module.c — security baseline, audit view and A/B recovery snapshots.
 *
 * Build as ET_REL ZTS module. Ring0 policy/auditing is not a security boundary
 * against malicious kernel modules; see docs/RE/系统安全体系设计.md.
 */
#include "../include/zts_module.h"
#include "../include/zts_save.h"
#include "../../DKM/security/sec_core.h"
#include "../../DKM/security/security_bus.h"

typedef int (*read_path_fn)(const char *, uint8_t **, uint32_t *);
typedef int (*write_root_fn)(const char *, const uint8_t *, uint32_t);
typedef int (*stat_root_fn)(const char *, uint32_t *);
typedef const char *(*cfg_get_fn)(const char *, const char *);
typedef int (*audit_recent_fn)(sec_audit_event *, uint32_t, uint32_t *);
typedef int (*status_fn)(security_status *);

static read_path_fn g_read_path;
static write_root_fn g_write_root;
static stat_root_fn g_stat_root;
static cfg_get_fn g_cfg;
static audit_recent_fn g_audit_recent;
static status_fn g_security_status;

static const char *const g_slot_names[2] = { "SAVEAP  BIN", "SAVEAN  BIN" };
static const char *const g_user_name = "USER    CON";
/* firstinit.c 的原始目录项名与发行树 LFN 都可能存在；读取时逐个探测。 */
static const char *const g_firstinit_candidates[] = {
    "firstInit.txt", "FIRSTINTXT", "system/user/use/firstInit.txt", "user/use/firstInit.txt"
};
static char g_firstinit_write_name[12] = {
    'F','I','R','S','T','I','N','T','X','T',0,0
};

static int streq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}
static int starts(const char *s, const char *prefix) {
    while (*prefix) { if (*s++ != *prefix++) return 0; }
    return 1;
}
static uint32_t cstrlen(const char *s, uint32_t cap) {
    uint32_t n = 0;
    while (n < cap && s[n]) n++;
    return n;
}

typedef struct {
    char *buf;
    uint32_t cap;
    uint32_t len;
} text_out;

static void out_init(text_out *o, char *buf, uint32_t cap) {
    o->buf = buf; o->cap = cap; o->len = 0;
    if (cap) buf[0] = 0;
}
static void out_putn(text_out *o, const char *s, uint32_t n) {
    if (!o->buf || o->cap == 0) return;
    uint32_t room = o->cap - o->len;
    if (room == 0) return;
    uint32_t take = n < room - 1 ? n : room - 1;
    for (uint32_t i = 0; i < take; i++) o->buf[o->len + i] = s[i];
    o->len += take;
    o->buf[o->len] = 0;
}
static void out_puts(text_out *o, const char *s) { out_putn(o, s, cstrlen(s, 4096)); }
static void out_char(text_out *o, char c) { out_putn(o, &c, 1); }
static void out_u64(text_out *o, uint64_t v) {
    char tmp[24]; int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 23);
    while (n--) out_char(o, tmp[n]);
}
static void out_u32(text_out *o, uint32_t v) { out_u64(o, v); }
static void emit_response(void *output, int status, const text_out *text) {
    if (!output) {
        if (text && text->buf) zts_logw(text->buf);
        return;
    }
    zts_save_response *r = (zts_save_response *)output;
    zts_memset(r, 0, sizeof(*r));
    r->magic = ZTS_SAVE_RESP_MAGIC;
    r->version = ZTS_SAVE_RESP_VERSION;
    r->status = status;
    if (text) {
        r->length = text->len;
        for (uint32_t i = 0; i < text->len && i < ZTS_SAVE_TEXT_MAX - 1; i++)
            r->text[i] = text->buf[i];
        r->text[r->length < ZTS_SAVE_TEXT_MAX ? r->length : ZTS_SAVE_TEXT_MAX - 1] = 0;
    }
}

static void *bus_fn(const char *name) {
    void *fn = 0;
    if (!zts_api || !zts_api->bus_probe || zts_api->bus_probe(name, &fn) != 0) return 0;
    return fn;
}

static void services_refresh(void) {
    g_read_path = (read_path_fn)bus_fn("srv.fs.fat32.read_path");
    g_write_root = (write_root_fn)bus_fn("srv.fs.fat32.write_root_file");
    g_stat_root = (stat_root_fn)bus_fn("srv.fs.fat32.stat_root");
    g_cfg = (cfg_get_fn)bus_fn("kern.config.get");
    g_audit_recent = (audit_recent_fn)bus_fn("srv.security.audit_recent");
    g_security_status = (status_fn)bus_fn("srv.security.status");
}

static int cfg_bool(const char *section, const char *key, int def) {
    const char *v = g_cfg ? g_cfg(section, key) : 0;
    if (!v) return def;
    return v[0] == '1';
}

static int credential_is_v2(const uint8_t *data, uint32_t len) {
    return (len >= 19 && sec_consttime_eq(data, "DESHAB_USERCONF_V2\n", 19)) ||
           (len >= 20 && sec_consttime_eq(data, "DESHAB_USERCONF_V2\r\n", 20));
}

static int read_file(const char *name, uint8_t **data, uint32_t *len) {
    if (!g_read_path) return SAVE_E12_IO;
    *data = 0; *len = 0;
    return g_read_path(name, data, len);
}

static int read_firstinit(uint8_t **data, uint32_t *len) {
    /* 首版只恢复根目录状态文件。子目录 LFN 副本由安装树维护，不是运行期
     * flip 的目标；把两者混写会让恢复显示成功但下次启动仍读旧值。 */
    for (uint32_t i = 0; i < 2; i++) {
        if (read_file(g_firstinit_candidates[i], data, len) == 0 && *data && *len)
            return SEC_OK;
    }
    return SAVE_E05_PAYLOAD;
}

static void audit(uint32_t type, int result, uint32_t severity, const char *detail) {
    sec_audit_event ev;
    sec_bzero(&ev, sizeof(ev));
    ev.magic = SEC_AUDIT_MAGIC; ev.event_type = type; ev.result = result;
    ev.severity = severity;
    if (detail) for (uint32_t i = 0; detail[i] && i + 1 < sizeof(ev.detail); i++) ev.detail[i] = detail[i];
    int (*push)(const sec_audit_event *) = (int (*)(const sec_audit_event *))bus_fn("srv.security.audit");
    if (push) push(&ev);
}

static int load_slot(int slot, const char *password, uint32_t password_len,
                     uint8_t **buf, uint32_t *len, sec_snap_info *info, int *valid) {
    *valid = 0;
    if (!g_read_path) return SAVE_E12_IO;
    uint8_t *data = 0; uint32_t size = 0;
    int rr = read_file(g_slot_names[slot], &data, &size);
    if (rr != 0 || !data || size == 0) {
        /* 当前 FAT32 接口不区分 ENOENT 与目录 I/O 错误，统一标为 UNKNOWN。
         * 创建路径因此采取保守策略，不把读取失败当成可覆盖的空槽。 */
        return SAVE_E11_SLOT;
    }
    int rc = sec_snap_verify(data, size, password, password_len, info);
    if (rc != 0) return rc;
    *buf = data; *len = size; *valid = 1;
    return SEC_OK;
}

static void command_status(text_out *o) {
    out_puts(o, "save=ready\nformat=DESSAV01\nwhitelist=USER.CONF,FIRSTINIT.TXT\n");
    security_status st;
    if (!g_security_status || g_security_status(&st) != 0) {
        out_puts(o, "security=UNKNOWN (srv.security.status unavailable)\n");
    } else {
        out_puts(o, "security=");
        if (st.sign_state < 0) out_puts(o, "COMPROMISED\n");
        else if (!(st.flags & SEC_STATUS_SIGN_REQUIRED) || st.sign_state == 0) out_puts(o, "DEGRADED\n");
        else out_puts(o, "ENFORCEMENT\n");
        out_puts(o, "sign_state=");
        if (st.sign_state < 0) { out_char(o, '-'); out_u32(o, (uint32_t)(-st.sign_state)); }
        else out_u32(o, (uint32_t)st.sign_state);
        out_puts(o, "\nsign_entries="); out_u32(o, st.sign_entries);
        out_puts(o, "\nsign_epoch="); out_u32(o, st.sign_epoch);
        out_puts(o, "\nepoch_persist="); out_u32(o, st.sign_epoch_persist);
        out_puts(o, "\naudit_sequence="); out_u64(o, st.audit_sequence); out_char(o, '\n');
        if (st.flags & SEC_STATUS_BYPASS_ACTIVE) out_puts(o, "bypass=INSECURE_ACTIVE\n");
        if (st.flags & SEC_STATUS_LEGACY_ALLOWED) out_puts(o, "legacy_userconf=ALLOWED\n");
        if (st.flags & SEC_STATUS_DEV_MODE) out_puts(o, "dev_mode=1\n");
    }
    uint8_t *uc = 0; uint32_t uc_len = 0;
    if (read_file(g_user_name, &uc, &uc_len) == 0 && uc) {
        out_puts(o, "credential=");
        if (credential_is_v2(uc, uc_len)) {
            out_puts(o, "V2-PBKDF2\n");
        } else if (uc_len >= 18 && sec_consttime_eq(uc, "DESHAB_USERCONF_V1", 18)) {
            out_puts(o, "V1-LEGACY");
            out_puts(o, cfg_bool("security", "allow_legacy_userconf", 0) ?
                     " (migration allowed)\n" : " (disabled)\n");
        } else {
            out_puts(o, "V1-XOR-OR-UNKNOWN\n");
        }
    } else out_puts(o, "credential=UNKNOWN (USER.CONF unreadable)\n");
}

static void command_baseline(text_out *o) {
    uint32_t critical = 0, warnings = 0, unknown = 0;
    out_puts(o, "baseline_begin\n");
    if (!g_cfg) {
        out_puts(o, "UNKNOWN configuration=UNAVAILABLE\n"); unknown++;
    }
    security_status st;
    int have_st = g_security_status && g_security_status(&st) == 0 &&
                  st.version == SECURITY_STATUS_VERSION && st.size >= sizeof(st);
    if (!have_st) {
        out_puts(o, "CRITICAL security-status UNKNOWN\n");
        critical++;
    } else {
        if (!(st.flags & SEC_STATUS_SIGN_REQUIRED)) {
            out_puts(o, "WARNING zts-signature=disabled (development only)\n"); warnings++;
        } else if (st.sign_state < 0 || st.sign_state != 1) {
            out_puts(o, "CRITICAL zts-signature=enforcement-failed\n"); critical++;
        } else out_puts(o, "OK zts-signature=verified\n");
        if (st.flags & SEC_STATUS_BYPASS_ACTIVE) {
            out_puts(o, "CRITICAL auth-bypass=ACTIVE\n"); critical++;
        } else if (st.flags & SEC_STATUS_CONFIG_KNOWN) {
            out_puts(o, "OK auth-bypass=inactive\n");
        } else {
            out_puts(o, "UNKNOWN auth-bypass=config-unreadable\n"); unknown++;
        }
        if (st.flags & SEC_STATUS_LEGACY_ALLOWED) {
            out_puts(o, "WARNING legacy-credential-migration=allowed\n"); warnings++;
        }
        if (!st.sign_epoch_persist && (st.flags & SEC_STATUS_SIGN_REQUIRED)) {
            out_puts(o, "CRITICAL anti-rollback-epoch=not-persisted\n"); critical++;
        }
        if (!(st.flags & SEC_STATUS_PANIC_KNOWN)) {
            out_puts(o, "UNKNOWN panic-mode=config-unreadable\n"); unknown++;
        } else if (st.panic_fallback) {
            out_puts(o, "WARNING panic-mode=FALLBACK (errors may continue)\n"); warnings++;
        } else out_puts(o, "OK panic-mode=strict\n");
        if (st.flags & SEC_STATUS_WEAK_ENTROPY) {
            out_puts(o, "WARNING entropy=TSC-WEAK (no RDRAND; offline attackers still cannot be blocked)\n");
            warnings++;
        } else if (st.entropy_flags & SEC_ENTROPY_RDRAND) {
            out_puts(o, "OK entropy=RDRAND\n");
        } else {
            out_puts(o, "UNKNOWN entropy=unprobed\n"); unknown++;
        }
    }

    uint8_t *uc = 0; uint32_t uc_len = 0;
    if (read_file(g_user_name, &uc, &uc_len) == 0 && uc) {
        if (credential_is_v2(uc, uc_len))
            out_puts(o, "OK credential-format=V2-PBKDF2\n");
        else {
            out_puts(o, "WARNING credential-format=V1-or-UNKNOWN\n"); warnings++;
        }
        if (sec_conf_present(uc, uc_len, "network.password")) {
            out_puts(o, "WARNING network-secret=PLAINTEXT (not protected by V2 verifier)\n");
            warnings++;
        }
    } else {
        out_puts(o, "WARNING credential-format=UNKNOWN (first boot or FS unavailable)\n");
        warnings++;
    }
    if (!g_stat_root) {
        out_puts(o, "UNKNOWN recovery-slot-state=stat-service-missing\n"); unknown++;
    } else {
        int present = 0, valid_plain = 0, auth_locked = 0, corrupt = 0, io_unknown = 0;
        for (int slot = 0; slot < 2; slot++) {
            uint32_t size = 0;
            int sr = g_stat_root(g_slot_names[slot], &size);
            if (sr == -4) continue;
            if (sr != 0) { io_unknown = 1; continue; }
            present++;
            uint8_t *buf = 0; uint32_t len = 0; sec_snap_info info; int valid = 0;
            int rc = load_slot(slot, 0, 0, &buf, &len, &info, &valid);
            if (valid) valid_plain++;
            else if (rc == SAVE_E09_AUTH) auth_locked++;
            else if (rc == SAVE_E12_IO || rc == SAVE_E11_SLOT) io_unknown = 1;
            else corrupt++;
        }
        if (corrupt) {
            out_puts(o, "CRITICAL recovery-snapshot=CORRUPT\n"); critical++;
        } else if (io_unknown) {
            out_puts(o, "UNKNOWN recovery-snapshot=I/O-ERROR\n"); unknown++;
        } else if (valid_plain) {
            out_puts(o, "OK recovery-snapshot=readable-integrity-only\n");
        } else if (auth_locked) {
            out_puts(o, "UNKNOWN recovery-snapshot=auth-locked (key not supplied)\n"); unknown++;
        } else if (!present) {
            out_puts(o, "WARNING recovery-snapshot=none\n"); warnings++;
        } else {
            out_puts(o, "UNKNOWN recovery-snapshot=unverified\n"); unknown++;
        }
    }
    out_puts(o, "baseline_end critical="); out_u32(o, critical);
    out_puts(o, " warnings="); out_u32(o, warnings);
    out_puts(o, " unknown="); out_u32(o, unknown); out_char(o, '\n');
    if (critical) audit(SEC_AUDIT_EVENT_BASELINE, (int)critical, 2, "critical findings");
}

static void command_audit(text_out *o) {
    if (!g_audit_recent) { out_puts(o, "audit=UNAVAILABLE\n"); return; }
    sec_audit_event events[16];
    uint32_t count = 0;
    if (g_audit_recent(events, 16, &count) != 0) { out_puts(o, "audit=ERROR\n"); return; }
    out_puts(o, "audit_recent count="); out_u32(o, count); out_char(o, '\n');
    for (uint32_t i = 0; i < count; i++) {
        out_u64(o, events[i].sequence); out_char(o, ' ');
        out_u32(o, events[i].event_type); out_char(o, ' ');
        out_puts(o, events[i].severity == 2 ? "CRIT " : events[i].severity ? "WARN " : "INFO ");
        out_puts(o, events[i].detail); out_char(o, '\n');
    }
}

static void command_selftest(text_out *o) {
    static const uint8_t vector[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t hash[32];
    sec_sha256("abc", 3, hash);
    int sha_ok = sec_consttime_eq(hash, vector, 32);
    int eq_ok = sec_consttime_eq(hash, hash, 32) && !sec_consttime_eq(hash, vector, 31);
    out_puts(o, "selftest sha256="); out_puts(o, sha_ok ? "PASS" : "FAIL");
    out_puts(o, "\nconstant_time="); out_puts(o, eq_ok ? "PASS" : "FAIL");
    out_puts(o, "\nbypass_truth=");
    int bp = sec_bypass_allowed(1, 1, 1) && !sec_bypass_allowed(0, 1, 1) &&
             !sec_bypass_allowed(1, 0, 1) && !sec_bypass_allowed(1, 1, 0);
    out_puts(o, bp ? "PASS" : "FAIL"); out_char(o, '\n');
}

/* Parse decimal slot id 0/1. */
static int parse_slot(const char *s) {
    if (!s || s[0] < '0' || s[0] > '1' || (s[1] && s[1] != '|')) return -1;
    return s[0] - '0';
}

static void command_snapshot_create(const char *args, text_out *o, int *status) {
    /* 可选密钥："|<password>"；空密钥 = integrity-only。 */
    const char *password = 0;
    uint32_t password_len = 0;
    if (args && args[0] == '|') { password = args + 1; password_len = cstrlen(password, 129); }
    if (password_len > 128) { *status = SAVE_E09_AUTH; out_puts(o, "SAVE-E09 password too long\n"); return; }
    if (!g_read_path || !g_write_root || !g_stat_root) {
        *status = SAVE_E12_IO; out_puts(o, "SAVE-E12 FAT32 stat/read/write unavailable\n"); return;
    }

    uint8_t *uc_raw = 0, *fi_raw = 0; uint32_t uc_raw_len = 0, fi_raw_len = 0;
    if (read_file(g_user_name, &uc_raw, &uc_raw_len) != 0 || !uc_raw ||
        uc_raw_len == 0 || uc_raw_len > SEC_USERCONF_CAP) {
        *status = SAVE_E05_PAYLOAD; out_puts(o, "SAVE-E05 USER.CONF unreadable/too large\n"); return;
    }
    uint8_t *uc = (uint8_t *)zts_malloc(uc_raw_len);
    if (!uc) { *status = SEC_E02_BOUNDS; out_puts(o, "SEC-E02 USER.CONF copy failed\n"); return; }
    zts_memcpy(uc, uc_raw, uc_raw_len);
    uint32_t uc_len = uc_raw_len;
    if (read_firstinit(&fi_raw, &fi_raw_len) != 0 || !fi_raw ||
        fi_raw_len == 0 || fi_raw_len > SEC_USERCONF_CAP) {
        *status = SAVE_E05_PAYLOAD; out_puts(o, "SAVE-E05 FIRSTINIT.TXT unreadable/too large\n");
        zts_free(uc); return;
    }
    uint8_t *fi = (uint8_t *)zts_malloc(fi_raw_len);
    if (!fi) { *status = SEC_E02_BOUNDS; out_puts(o, "SEC-E02 FIRSTINIT copy failed\n"); zts_free(uc); return; }
    zts_memcpy(fi, fi_raw, fi_raw_len);
    uint32_t fi_len = fi_raw_len;

    uint64_t sequence = 0;
    for (int slot = 0; slot < 2; slot++) {
        uint32_t existing_size = 0;
        int sr = g_stat_root(g_slot_names[slot], &existing_size);
        if (sr == -4) continue; /* 明确不存在：空槽 */
        if (sr != 0) {
            *status = SAVE_E12_IO;
            out_puts(o, "SAVE-E12 cannot determine snapshot slot state; refusing overwrite\n");
            zts_free(uc); zts_free(fi); return;
        }
        sec_snap_info info; int valid = 0; uint8_t *buf = 0; uint32_t len = 0;
        int lrc = load_slot(slot, password, password_len, &buf, &len, &info, &valid);
        if (!valid) {
            /* 文件存在但无法用当前密钥验证：不得在序号不明时覆盖另一槽。 */
            *status = lrc;
            out_puts(o, sec_error_code(lrc));
            out_puts(o, " existing slot unauthenticated/corrupt; refusing to advance/replace\n");
            zts_free(uc); zts_free(fi); return;
        }
        if (info.sequence >= sequence) {
            if (info.sequence == UINT64_MAX) {
                *status = SAVE_E10_SEQUENCE;
                out_puts(o, "SAVE-E10 sequence exhausted; no slot written\n");
                zts_free(uc); zts_free(fi); return;
            }
            sequence = info.sequence + 1;
        }
    }
    if (sequence == 0) sequence = 1;
    if (sequence == UINT64_MAX) {
        *status = SAVE_E10_SEQUENCE;
        out_puts(o, "SAVE-E10 sequence exhausted; no slot written\n");
        zts_free(uc); zts_free(fi); return;
    }

    uint8_t *snap = (uint8_t *)zts_malloc(SEC_SNAP_MAX_SIZE);
    if (!snap) { *status = SEC_E02_BOUNDS; out_puts(o, "SEC-E02 snapshot allocation failed\n"); zts_free(uc); zts_free(fi); return; }
    sec_snap_builder b;
    uint8_t salt[SEC_SALT_SIZE];
    uint32_t entropy = sec_random_salt(salt);
    int rc = sec_snap_build_init(&b, snap, SEC_SNAP_MAX_SIZE, sequence, zts_now_ms(),
                                 salt, SEC_PBKDF2_ITER_DEFAULT, password_len != 0);
    if (rc == 0) rc = sec_snap_add(&b, SEC_SNAP_FILE_USERCONF, uc, uc_len);
    if (rc == 0) rc = sec_snap_add(&b, SEC_SNAP_FILE_FIRSTINIT, fi, fi_len);
    size_t total = 0;
    if (rc == 0) rc = sec_snap_finish(&b, password, password_len, &total);
    sec_bzero(salt, sizeof(salt));
    if (rc != 0) {
        *status = rc; out_puts(o, sec_error_code(rc)); out_char(o, '\n');
        zts_free(uc); zts_free(fi); zts_free(snap); return;
    }
    int target = sequence & 1 ? 0 : 1;
    int wr = g_write_root(g_slot_names[target], snap, (uint32_t)total);
    if (wr != 0) {
        *status = SAVE_E12_IO; out_puts(o, "SAVE-E12 slot write failed; previous slot retained\n");
        audit(SEC_AUDIT_EVENT_SNAP_CREATE, SAVE_E12_IO, 2, "write failed");
        zts_free(uc); zts_free(fi); zts_free(snap); return;
    }
    uint8_t *rb = 0; uint32_t rb_len = 0;
    sec_snap_info verify;
    if (read_file(g_slot_names[target], &rb, &rb_len) != 0 || !rb || rb_len != total ||
        sec_snap_verify(rb, rb_len, password, password_len, &verify) != 0 ||
        verify.sequence != sequence) {
        *status = SAVE_E12_IO; out_puts(o, "SAVE-E12 readback verification failed; previous slot retained\n");
        audit(SEC_AUDIT_EVENT_SNAP_CREATE, SAVE_E12_IO, 2, "readback failed");
        zts_free(uc); zts_free(fi); zts_free(snap); return;
    }
    out_puts(o, "snapshot=created slot="); out_u32(o, (uint32_t)target);
    out_puts(o, " sequence="); out_u64(o, sequence);
    out_puts(o, password_len ? " authentication=HMAC-SHA256" : " mode=INTEGRITY-ONLY");
    if (entropy & SEC_ENTROPY_WEAK) out_puts(o, " entropy=TSC-WEAK");
    out_char(o, '\n');
    audit(SEC_AUDIT_EVENT_SNAP_CREATE, 0, 0, password_len ? "authenticated" : "integrity-only");
    zts_free(uc); zts_free(fi);
    zts_free(snap);
}

static void command_snapshot_verify(const char *args, text_out *o, int *status) {
    int slot = parse_slot(args);
    if (slot < 0) { *status = SAVE_E11_SLOT; out_puts(o, "usage: snapshot verify <0|1>[|password]\n"); return; }
    const char *password = 0; uint32_t password_len = 0;
    if (args[1] == '|') { password = args + 2; password_len = cstrlen(password, 129); }
    uint8_t *buf = 0; uint32_t len = 0; sec_snap_info info; int valid = 0;
    int rc = load_slot(slot, password, password_len, &buf, &len, &info, &valid);
    if (rc != 0 || !valid) {
        *status = rc ? rc : SAVE_E09_AUTH;
        out_puts(o, sec_error_code(*status));
        out_puts(o, " (auth-locked snapshots require the recovery password)\n");
        audit(SEC_AUDIT_EVENT_SNAP_VERIFY, *status, 1, "slot verify failed");
        return;
    }
    out_puts(o, "snapshot=valid slot="); out_u32(o, (uint32_t)slot);
    out_puts(o, " sequence="); out_u64(o, info.sequence);
    out_puts(o, " entries="); out_u32(o, info.entry_count);
    out_puts(o, (info.flags & SEC_SNAP_FLAG_AUTH) ? " authentication=HMAC\n" : " mode=INTEGRITY-ONLY\n");
    audit(SEC_AUDIT_EVENT_SNAP_VERIFY, 0, 0, "slot valid");
}

static void command_snapshot_restore(const char *args, text_out *o, int *status) {
    int slot = parse_slot(args);
    if (slot < 0) { *status = SAVE_E11_SLOT; out_puts(o, "usage: snapshot restore <0|1>[|password]\n"); return; }
    const char *password = 0; uint32_t password_len = 0;
    if (args[1] == '|') { password = args + 2; password_len = cstrlen(password, 129); }
    if (!g_write_root) { *status = SAVE_E12_IO; out_puts(o, "SAVE-E12 FAT32 write unavailable\n"); return; }
    uint8_t *buf = 0; uint32_t len = 0; sec_snap_info info; int valid = 0;
    int rc = load_slot(slot, password, password_len, &buf, &len, &info, &valid);
    if (rc != 0 || !valid) {
        *status = rc ? rc : SAVE_E09_AUTH;
        out_puts(o, sec_error_code(*status)); out_char(o, '\n'); return;
    }
    /* 先验证并独立复制两个条目：后续 FAT32 读会复用 g_rbuf，覆盖快照指针。 */
    uint8_t *entries[2] = {0, 0}; uint32_t entry_lens[2] = {0, 0};
    for (uint32_t id = SEC_SNAP_FILE_USERCONF; id <= SEC_SNAP_FILE_FIRSTINIT; id++) {
        const uint8_t *src = 0;
        rc = sec_snap_entry(&info, id, &src, &entry_lens[id-1]);
        if (rc != 0 || !src || !entry_lens[id-1]) {
            *status = rc ? rc : SAVE_E06_ENTRY;
            out_puts(o, "SAVE-E06 required entry missing/empty; no files written\n");
            zts_free(entries[0]); return;
        }
        entries[id-1] = (uint8_t *)zts_malloc(entry_lens[id-1]);
        if (!entries[id-1]) {
            *status = SEC_E02_BOUNDS;
            zts_free(entries[0]); zts_free(entries[1]); return;
        }
        zts_memcpy(entries[id-1], src, entry_lens[id-1]);
    }
    static const char *names[2] = { g_user_name, g_firstinit_write_name };
    for (int i = 0; i < 2; i++) {
        if (g_write_root(names[i], entries[i], entry_lens[i]) != 0) {
            *status = SAVE_E12_IO;
            out_puts(o, "SAVE-E12 restore write failed; other file may already be updated\n");
            audit(SEC_AUDIT_EVENT_SNAP_RESTORE, *status, 2, "write failed");
            goto restore_done;
        }
        uint8_t *rb = 0; uint32_t rb_len = 0;
        if (read_file(names[i], &rb, &rb_len) != 0 || !rb || rb_len != entry_lens[i] ||
            !sec_consttime_eq(rb, entries[i], entry_lens[i])) {
            *status = SAVE_E12_IO;
            out_puts(o, "SAVE-E12 restore readback mismatch; do not reboot\n");
            audit(SEC_AUDIT_EVENT_SNAP_RESTORE, *status, 2, "readback failed");
            goto restore_done;
        }
    }
    out_puts(o, "snapshot=restored slot="); out_u32(o, (uint32_t)slot);
    out_puts(o, " sequence="); out_u64(o, info.sequence); out_char(o, '\n');
    audit(SEC_AUDIT_EVENT_SNAP_RESTORE, 0, 1, "whitelist files restored");
restore_done:
    zts_free(entries[0]); zts_free(entries[1]);
}

ZTS_MODULE_INIT(save_init) {
    (void)api;
    services_refresh();
    zts_logi("[save] security baseline/audit/recovery module ready");
    return 0;
}

ZTS_MODULE_CLEANUP(save_cleanup) {
    g_read_path = 0; g_write_root = 0; g_cfg = 0;
}

ZTS_MODULE_EXEC(save_exec) {
    (void)ctx;
    services_refresh();
    char local[ZTS_SAVE_INPUT_MAX];
    uint32_t input_len = 0;
    if (input) {
        /* 现有 ZTS exec ABI 无输入长度：只接受前 255 字节内 NUL 终止的
         * 文本命令。达到上限仍无 NUL 时拒绝，不截断后猜测命令。 */
        const char *s = (const char *)input;
        while (input_len < ZTS_SAVE_INPUT_MAX && s[input_len]) input_len++;
        if (input_len == ZTS_SAVE_INPUT_MAX) {
            emit_response(output, SEC_E02_BOUNDS, 0);
            return SEC_E02_BOUNDS;
        }
        for (uint32_t i = 0; i < input_len; i++) local[i] = s[i];
    }
    local[input_len] = 0;
    char text[ZTS_SAVE_TEXT_MAX];
    text_out o;
    out_init(&o, text, sizeof(text));
    int status = SEC_OK;
    const char *cmd = local;
    if (streq(cmd, "ping")) out_puts(&o, "pong save=1\n");
    else if (!cmd[0] || streq(cmd, "status")) command_status(&o);
    else if (streq(cmd, "baseline")) command_baseline(&o);
    else if (streq(cmd, "audit")) command_audit(&o);
    else if (streq(cmd, "selftest")) command_selftest(&o);
    else if (starts(cmd, "snapshot create")) {
        const char *args = cmd + 15;
        if (*args == '|' || *args == 0) command_snapshot_create(args, &o, &status);
        else { status = SEC_E03_FORMAT; out_puts(&o, "usage: snapshot create[|password]\n"); }
    } else if (starts(cmd, "snapshot verify")) {
        const char *args = cmd + 15;
        while (*args == ' ') args++;
        command_snapshot_verify(args, &o, &status);
    } else if (starts(cmd, "snapshot restore")) {
        const char *args = cmd + 16;
        while (*args == ' ') args++;
        command_snapshot_restore(args, &o, &status);
    } else {
        status = SEC_E03_FORMAT;
        out_puts(&o, "SEC-E03 unknown command; use status|baseline|audit|selftest|snapshot create|verify|restore\n");
    }
    emit_response(output, status, &o);
    sec_bzero(local, sizeof(local));
    sec_bzero(text, sizeof(text));
    if (output) {
        /* 保持保留字段为确定的零值，便于未来版本比较。 */
        zts_save_response *r = (zts_save_response *)output;
        sec_bzero(r->reserved, sizeof(r->reserved));
    }
    return status;
}
