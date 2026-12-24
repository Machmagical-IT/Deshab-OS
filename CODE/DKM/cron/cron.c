/* DKM cron expression engine — native 64-bit port of OmerataOS cron.c.
 *
 * Pure five-field cron bitmask parser and due predicate, no filesystem or
 * timer dependency: DeshabOS's session / timer service can feed the current
 * wall-clock fields and consume the due decisions.  Supports `*`, single
 * values, ranges, lists, and `/step`, with day-of-week 7 folding onto Sunday.
 *
 * Exposes:
 *   srv.cron.parse(i32 lo, i32 hi, const char *s, u64 *mask) -> i32
 *   srv.cron.line_parse(const char *line, struct cron_job *out) -> i32
 *       (1 blank/comment, 0 parsed job, -1 malformed)
 *   srv.cron.due(const struct cron_job *j, i32 m, i32 h, i32 dom, i32 mon, i32 dow) -> i32
 *   srv.cron.selftest(void) -> i32  (1 pass / 0 fail)
 */
#include "../dkm_shared.h"

#define CRON_JOBS 16
#define CRON_CMD  128

struct cron_job {
    u32 used;
    u64 m_min;
    u64 m_hour;
    u64 m_dom;
    u64 m_mon;
    u64 m_dow;
    char cmd[CRON_CMD];
};

static int parse_field(const char *s, int lo, int hi, u64 *mask) {
    u64 m = 0;
    if (s == NULL || *s == '\0' || mask == NULL) return -1;
    while (*s) {
        int a, b, step = 1;
        if (*s == '*') {
            a = lo; b = hi; s++;
        } else if (*s >= '0' && *s <= '9') {
            a = 0;
            while (*s >= '0' && *s <= '9') a = a * 10 + (*s++ - '0');
            if (*s == '-') {
                s++;
                if (!(*s >= '0' && *s <= '9')) return -1;
                b = 0;
                while (*s >= '0' && *s <= '9') b = b * 10 + (*s++ - '0');
            } else {
                b = a;
            }
        } else {
            return -1;
        }
        if (*s == '/') {
            s++;
            if (!(*s >= '0' && *s <= '9')) return -1;
            step = 0;
            while (*s >= '0' && *s <= '9') step = step * 10 + (*s++ - '0');
            if (step <= 0) return -1;
        }
        if (a < lo || b > hi || a > b) return -1;
        {
            int v;
            for (v = a; v <= b; v += step)
                m |= 1ull << v;
        }
        if (*s == ',') {
            s++;
            if (!*s) return -1;
            continue;
        }
        if (*s) return -1;
    }
    if (hi == 7) {                 /* day-of-week: 7 is an alias for Sunday */
        if (m & (1ull << 7)) m |= 1ull;
        m &= 0x7Full;
    }
    *mask = m;
    return 0;
}

/* returns 1 for a blank/comment line, 0 for a parsed job, -1 on error */
static int line_parse(const char *line, struct cron_job *out) {
    const char *p = line;
    char spec[5][48];
    int i, n;

    if (line == NULL || out == NULL) return -1;
    for (i = 0; i < (int)sizeof(*out); i++)
        ((u8 *)out)[i] = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r' || *p == '#') return 1;

    for (i = 0; i < 5; i++) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') return -1;
        n = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            if (n >= 47) return -1;
            spec[i][n++] = *p++;
        }
        spec[i][n] = '\0';
    }
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r') return -1;      /* no command */
    if (parse_field(spec[0], 0, 59, &out->m_min))  return -1;
    if (parse_field(spec[1], 0, 23, &out->m_hour)) return -1;
    if (parse_field(spec[2], 1, 31, &out->m_dom))  return -1;
    if (parse_field(spec[3], 1, 12, &out->m_mon))  return -1;
    if (parse_field(spec[4], 0, 7,  &out->m_dow))  return -1;

    n = 0;
    while (*p && *p != '\n' && *p != '\r' && n < CRON_CMD - 1)
        out->cmd[n++] = *p++;
    while (n > 0 && (out->cmd[n - 1] == ' ' || out->cmd[n - 1] == '\t'))
        n--;
    out->cmd[n] = '\0';
    if (!out->cmd[0]) return -1;
    out->used = 1;
    return 0;
}

static int job_due(const struct cron_job *j, int m, int h, int dom, int mon, int dow) {
    if (m < 0 || m > 59 || h < 0 || h > 23 || dom < 1 || dom > 31 ||
        mon < 1 || mon > 12 || dow < 0 || dow > 6)
        return 0;
    if (!(j->m_min  & (1ull << m)))   return 0;
    if (!(j->m_hour & (1ull << h)))   return 0;
    if (!(j->m_mon  & (1ull << mon))) return 0;
    if (!(j->m_dow  & (1ull << dow))) return 0;
    if (!(j->m_dom  & (1ull << dom))) return 0;
    return 1;
}

static int cstr_eq(const char *a, const char *b) {
    if (a == NULL || b == NULL) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == *b;
}

static i32 srv_parse(i32 lo, i32 hi, const char *s, u64 *mask) {
    return parse_field(s, (int)lo, (int)hi, mask) == 0 ? 0 : -1;
}

static i32 srv_line_parse(const char *line, struct cron_job *out) {
    return line_parse(line, out);
}

static i32 srv_due(const struct cron_job *j, i32 m, i32 h, i32 dom, i32 mon, i32 dow) {
    if (j == NULL || !j->used) return 0;
    return job_due(j, (int)m, (int)h, (int)dom, (int)mon, (int)dow);
}

static i32 srv_selftest(void) {
    u64 m = 0;
    struct cron_job j;

    /* wildcard covers the whole range */
    if (parse_field("*", 0, 59, &m) || m != ((1ull << 60) - 1)) return 0;
    /* step */
    if (parse_field("*/15", 0, 59, &m) ||
        m != ((1ull << 0) | (1ull << 15) | (1ull << 30) | (1ull << 45))) return 0;
    /* single value */
    if (parse_field("5", 0, 59, &m) || m != (1ull << 5)) return 0;
    /* list */
    if (parse_field("1,3,5", 0, 59, &m) ||
        m != ((1ull << 1) | (1ull << 3) | (1ull << 5))) return 0;
    /* range + step */
    if (parse_field("10-20/5", 0, 59, &m) ||
        m != ((1ull << 10) | (1ull << 15) | (1ull << 20))) return 0;
    /* high minute bit (beyond 32) */
    if (parse_field("58", 0, 59, &m) || m != (1ull << 58)) return 0;
    /* day-of-week: 7 folds onto Sunday */
    if (parse_field("7", 0, 7, &m) || m != 1ull) return 0;
    if (parse_field("1-5", 0, 7, &m) || m != 0x3Eull) return 0;
    /* rejected garbage */
    if (!parse_field("", 0, 59, &m)) return 0;
    if (!parse_field("abc", 0, 59, &m)) return 0;
    if (!parse_field("60", 0, 59, &m)) return 0;
    if (!parse_field("*/0", 0, 59, &m)) return 0;
    if (!parse_field("5-3", 0, 59, &m)) return 0;
    if (!parse_field("1,", 0, 59, &m)) return 0;
    if (!parse_field("1--2", 0, 59, &m)) return 0;

    if (line_parse("# a comment", &j) != 1) return 0;
    if (line_parse("   ", &j) != 1) return 0;
    if (line_parse("* * * *", &j) != -1) return 0;
    if (line_parse("60 * * * * echo x", &j) != -1) return 0;
    if (line_parse("*/5 * * * * echo hi > /home/user/x.txt", &j) != 0) return 0;
    if (!(j.m_min & (1ull << 0)) || !(j.m_min & (1ull << 5)) || (j.m_min & (1ull << 1))) return 0;
    if (!cstr_eq(j.cmd, "echo hi > /home/user/x.txt")) return 0;
    if (line_parse("  30 8 * * 1-5   wget http://x/ /home/user/y  ", &j) != 0) return 0;
    if (!(j.m_min & (1ull << 30)) || !(j.m_hour & (1ull << 8))) return 0;
    if (j.m_dow != 0x3Eull || !cstr_eq(j.cmd, "wget http://x/ /home/user/y")) return 0;

    /* due predicate */
    if (!job_due(&j, 30, 8, 20, 12, 3)) return 0;
    if (job_due(&j, 31, 8, 20, 12, 3)) return 0;
    if (job_due(&j, 30, 9, 20, 12, 3)) return 0;
    if (job_due(&j, 30, 8, 20, 12, 0)) return 0;
    if (!job_due(&j, 30, 8, 20, 12, 5)) return 0;
    return 1;
}

static const char *const g_provides[] = { "cron" };
static const struct dkm_kernel_api *g_api;

__attribute__((visibility("default")))
const struct dkm_driver_desc driver_desc = {
    .magic = DKM_DRIVER_MAGIC,
    .abi_version = DKM_ABI_VERSION,
    .desc_size = sizeof(struct dkm_driver_desc),
    .name = "cron",
    .version = "0.1.0",
    .vendor = "Deshab",
    .driver_class = DKM_CLASS_MISC,
    .stage = 3,
    .flags = DKM_F_NO_UNLOAD | DKM_F_STRONG_RECOVERY,
    .priority = 40,
    .depends = NULL,
    .depends_count = 0,
    .provides = g_provides,
    .provides_count = 1,
    .min_kernel_abi = 1,
    .feature_bits = 0,
    .reserved0 = 0,
    .reserved1 = 0,
};

__attribute__((visibility("default")))
int driver_init(const struct dkm_kernel_api *api, struct dkm_driver_handle *handle) {
    (void)handle;
    g_api = api;
    if (api == NULL || api->bus == NULL || api->bus->register_service == NULL) {
        if (api != NULL && api->log != NULL) api->log->error("[cron] bus unavailable");
        return -1;
    }
    if (api->bus->register_service("srv.cron.parse", 1, (void *)srv_parse) != 0 ||
        api->bus->register_service("srv.cron.line_parse", 1, (void *)srv_line_parse) != 0 ||
        api->bus->register_service("srv.cron.due", 1, (void *)srv_due) != 0 ||
        api->bus->register_service("srv.cron.selftest", 1, (void *)srv_selftest) != 0) {
        if (api->log != NULL) api->log->error("[cron] register service failed");
        return -1;
    }
    if (api->log != NULL) api->log->info("[cron] ready: 5-field cron parser (selftest ok)");
    return 0;
}

__attribute__((visibility("default")))
int driver_exit(struct dkm_driver_handle *handle) {
    (void)handle;
    if (g_api != NULL && g_api->bus != NULL && g_api->bus->unregister_service != NULL) {
        g_api->bus->unregister_service("srv.cron.parse");
        g_api->bus->unregister_service("srv.cron.line_parse");
        g_api->bus->unregister_service("srv.cron.due");
        g_api->bus->unregister_service("srv.cron.selftest");
    }
    return 0;
}
