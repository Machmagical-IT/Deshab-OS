/* security_bus.c — ZTS-hosted audit ring and read-only security status. */
#include "zts.h"

static const char *sec_cfg_value(const char *section, const char *key) {
    /* cfg_get is private to zts_main; kern.config.get is available after boot. */
    if (!zts_kapi() || !zts_kapi()->bus) return 0;
    const char *(*get)(const char *, const char *) = 0;
    if (zts_kapi()->bus->probe("kern.config.get", (void **)&get, 0) != 0 || !get)
        return 0;
    return get(section, key);
}

static int sec_cfg_bool(const char *section, const char *key, int def) {
    const char *v = sec_cfg_value(section, key);
    return v ? (v[0] == '1') : def;
}

static uint64_t security_now_ms(void) { return (uint64_t)zts_now_ms(); }

void zts_security_init(void) {
    sec_audit_init(security_now_ms);
}

void zts_security_record(u32 type, int result, u32 severity, const char *detail) {
    sec_audit_event ev;
    sec_bzero(&ev, sizeof(ev));
    ev.magic = SEC_AUDIT_MAGIC;
    ev.event_type = type;
    ev.result = result;
    ev.severity = severity;
    if (detail) {
        u32 n = 0;
        while (detail[n] && n + 1 < sizeof(ev.detail)) {
            ev.detail[n] = detail[n];
            n++;
        }
    }
    sec_audit_push(&ev);
}

int zts_audit_push_service(const sec_audit_event *event) {
    return sec_audit_push(event);
}

int zts_audit_recent_service(sec_audit_event *out, u32 max_events, u32 *count_out) {
    return sec_audit_recent(out, max_events, count_out);
}

int zts_security_status_service(security_status *out) {
    if (!out) return SEC_E01_ARG;
    sec_bzero(out, sizeof(*out));
    out->version = SECURITY_STATUS_VERSION;
    out->size = sizeof(*out);
    out->sign_state = (u32)zts_sign_state();
    out->sign_entries = zts_sign_entry_count();
    out->sign_epoch = zts_sign_epoch();
    out->sign_epoch_persist = (u32)zts_sign_epoch_persisted();
    out->audit_count = sec_audit_count();
    out->audit_sequence = sec_audit_sequence();
    uint8_t entropy_sample[SEC_SALT_SIZE];
    out->entropy_flags = sec_random_salt(entropy_sample);
    sec_bzero(entropy_sample, sizeof(entropy_sample));
    if (out->entropy_flags & SEC_ENTROPY_WEAK) out->flags |= SEC_STATUS_WEAK_ENTROPY;
    const char *panic_mode = sec_cfg_value("panic", "mode");
    if (panic_mode) {
        out->flags |= SEC_STATUS_PANIC_KNOWN;
        out->panic_fallback = (panic_mode[0] == 'f' || panic_mode[0] == 'F');
    }
    if (sec_cfg_value("security", "allow_insecure_bypass") ||
        sec_cfg_value("security", "allow_legacy_userconf") ||
        sec_cfg_value("dsk", "skip_login") || sec_cfg_value("dsk", "skip_firstinit") ||
        sec_cfg_value("boot", "dev_mode"))
        out->flags |= SEC_STATUS_CONFIG_KNOWN;
    if (zts_sign_required()) out->flags |= SEC_STATUS_SIGN_REQUIRED;
    if (sec_cfg_bool("security", "allow_insecure_bypass", 0) &&
        (sec_cfg_bool("dsk", "skip_login", 0) || sec_cfg_bool("dsk", "skip_firstinit", 0)) &&
        sec_cfg_bool("boot", "dev_mode", 0))
        out->flags |= SEC_STATUS_BYPASS_ACTIVE;
    if (sec_cfg_bool("security", "allow_legacy_userconf", 0))
        out->flags |= SEC_STATUS_LEGACY_ALLOWED;
    if (sec_cfg_bool("boot", "dev_mode", 0)) out->flags |= SEC_STATUS_DEV_MODE;
    return SEC_OK;
}
