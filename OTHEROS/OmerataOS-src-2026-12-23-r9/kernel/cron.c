#include "kstd.h"
#include "cron.h"
#include "timer.h"
#include "klog.h"
#include "ext4.h"
#include "shell.h"

#define CRONTAB_PRIMARY  "/home/user/.crontab"
#define CRONTAB_FALLBACK "/etc/crontab"

static cron_job_t jobs[CRON_JOBS];
static int      cron_on = 1;
static uint32_t last_tick_min = 0xFFFFFFFFu;
static uint32_t runs_total;
static int      last_job;
static char     last_cmd[CRON_CMD];
static char     last_time[12];
static int      bad_lines;
static char     cron_file_buf[2048];

/* ----------------------------------------------------------- field parser */
static int parse_field(const char *s, int lo, int hi, uint64_t *mask)
{
    uint64_t m = 0;
    if (!s || !*s) return -1;
    while (*s) {
        int a, b, step = 1;
        if (*s == '*') { a = lo; b = hi; s++; }
        else if (*s >= '0' && *s <= '9') {
            a = 0;
            while (*s >= '0' && *s <= '9') a = a * 10 + (*s++ - '0');
            if (*s == '-') {
                s++;
                if (!(*s >= '0' && *s <= '9')) return -1;
                b = 0;
                while (*s >= '0' && *s <= '9') b = b * 10 + (*s++ - '0');
            } else b = a;
        } else return -1;
        if (*s == '/') {
            s++;
            if (!(*s >= '0' && *s <= '9')) return -1;
            step = 0;
            while (*s >= '0' && *s <= '9') step = step * 10 + (*s++ - '0');
            if (step <= 0) return -1;
        }
        if (a < lo || b > hi || a > b) return -1;
        for (int v = a; v <= b; v += step) m |= 1ull << v;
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
int cron_line_parse(const char *line, cron_job_t *out)
{
    memset(out, 0, sizeof(*out));
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r' || *p == '#') return 1;

    char spec[5][48];
    for (int i = 0; i < 5; i++) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\n' || *p == '\r') return -1;
        int n = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            if (n >= 47) return -1;
            spec[i][n++] = *p++;
        }
        spec[i][n] = 0;
    }
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r') return -1;      /* no command */
    if (parse_field(spec[0], 0, 59, &out->m_min))  return -1;
    if (parse_field(spec[1], 0, 23, &out->m_hour)) return -1;
    if (parse_field(spec[2], 1, 31, &out->m_dom))  return -1;
    if (parse_field(spec[3], 1, 12, &out->m_mon))  return -1;
    if (parse_field(spec[4], 0, 7,  &out->m_dow))  return -1;

    int n = 0;
    while (*p && *p != '\n' && *p != '\r' && n < CRON_CMD - 1) out->cmd[n++] = *p++;
    while (n > 0 && (out->cmd[n - 1] == ' ' || out->cmd[n - 1] == '\t')) n--;
    out->cmd[n] = 0;
    if (!out->cmd[0]) return -1;
    out->used = 1;
    return 0;
}

static int job_due(const cron_job_t *j, int m, int h, int dom, int mon, int dow)
{
    if (!(j->m_min  & (1ull << m)))   return 0;
    if (!(j->m_hour & (1ull << h)))   return 0;
    if (!(j->m_mon  & (1ull << mon))) return 0;
    if (!(j->m_dow  & (1ull << dow))) return 0;
    if (!(j->m_dom  & (1ull << dom))) return 0;
    return 1;
}

/* ------------------------------------------------------------ crontab I/O */
int cron_reload(void)
{
    memset(jobs, 0, sizeof(jobs));
    bad_lines = 0;
    uint32_t n = 0;
    const char *path = CRONTAB_PRIMARY;
    int rc = fs_readfile(CRONTAB_PRIMARY, cron_file_buf, sizeof(cron_file_buf) - 1, &n);
    if (rc != 0) {
        path = CRONTAB_FALLBACK;
        rc = fs_readfile(CRONTAB_FALLBACK, cron_file_buf, sizeof(cron_file_buf) - 1, &n);
    }
    if (rc != 0) {
        klog("cron: no crontab at %s", CRONTAB_PRIMARY);
        return 0;
    }
    cron_file_buf[n] = 0;
    int idx = 0;
    char *p = cron_file_buf;
    while (*p) {
        char *nl = p;
        while (*nl && *nl != '\n') nl++;
        char save = *nl;
        *nl = 0;
        cron_job_t j;
        int r = cron_line_parse(p, &j);
        if (r == 0) {
            if (idx < CRON_JOBS) jobs[idx++] = j;
            else bad_lines++;
        } else if (r < 0) {
            bad_lines++;
        }
        if (!save) break;
        p = nl + 1;
    }
    klog("cron: loaded %d jobs from %s (%d bad lines)", idx, path, bad_lines);
    return idx;
}

void cron_init(void)
{
    cron_on = 1;
    last_tick_min = 0xFFFFFFFFu;
    runs_total = 0;
    last_job = 0;
    last_cmd[0] = 0;
    last_time[0] = 0;
    memset(jobs, 0, sizeof(jobs));
    cron_reload();
}

void cron_set_enabled(int on) { cron_on = on ? 1 : 0; }

/* --------------------------------------------------------------- execute */
int cron_run(int i)
{
    if (i < 0 || i >= CRON_JOBS || !jobs[i].used) return -1;
    runs_total++;
    last_job = i + 1;
    strncpy(last_cmd, jobs[i].cmd, CRON_CMD - 1);
    last_cmd[CRON_CMD - 1] = 0;
    int h, m, s;
    time_now(&h, &m, &s);
    last_time[0] = (char)('0' + (h / 10) % 10);
    last_time[1] = (char)('0' + h % 10);
    last_time[2] = ':';
    last_time[3] = (char)('0' + (m / 10) % 10);
    last_time[4] = (char)('0' + m % 10);
    last_time[5] = ':';
    last_time[6] = (char)('0' + (s / 10) % 10);
    last_time[7] = (char)('0' + s % 10);
    last_time[8] = 0;
    klog("cron: run job %d at %s: %s", i + 1, last_time, jobs[i].cmd);
    char line[CRON_CMD];
    strcpy(line, jobs[i].cmd);
    shell_auto(line);
    klog("cron: job %d finished", i + 1);
    return 0;
}

void cron_tick(void)
{
    uint32_t cur = timer_epoch() / 60u;
    if (last_tick_min == 0xFFFFFFFFu) {
        last_tick_min = cur;       /* first call arms the minute edge */
        return;
    }
    if (cur == last_tick_min) return;
    last_tick_min = cur;
    if (!cron_on) return;

    int h, m, s;
    time_now(&h, &m, &s);
    int d, mo, y;
    date_now(&d, &mo, &y);
    (void)y;
    uint32_t lnow = timer_epoch() + (uint32_t)(timer_timezone() * 60);
    int dow = (int)((lnow / 86400u + 4u) % 7u);     /* 0 = Sunday */
    int mon = mo >= 1 && mo <= 12 ? mo : 1;
    int dom = d >= 1 && d <= 31 ? d : 1;

    for (int i = 0; i < CRON_JOBS; i++) {
        if (!jobs[i].used) continue;
        if (job_due(&jobs[i], m, h, dom, mon, dow)) cron_run(i);
    }
}

/* ------------------------------------------------------------ formatting */
static void fmt_field(uint64_t mask, int lo, int hi, char *out, int cap)
{
    out[0] = 0;
    int all = 1;
    for (int v = lo; v <= hi; v++) if (!(mask & (1ull << v))) all = 0;
    if (all) { strncpy(out, "*", (size_t)cap - 1); out[cap - 1] = 0; return; }
    int first = 1;
    int v = lo;
    while (v <= hi && (int)strlen(out) < cap - 12) {
        if (!(mask & (1ull << v))) { v++; continue; }
        int e = v;
        while (e + 1 <= hi && (mask & (1ull << (e + 1)))) e++;
        char tmp[16];
        if (e - v >= 2)      ksnprintf(tmp, sizeof(tmp), "%s%d-%d", first ? "" : ",", v, e);
        else if (e > v)      ksnprintf(tmp, sizeof(tmp), "%s%d,%d", first ? "" : ",", v, e);
        else                 ksnprintf(tmp, sizeof(tmp), "%s%d", first ? "" : ",", v);
        strcat(out, tmp);
        first = 0;
        v = e + 1;
    }
}

int cron_format_job(int idx, char *out, int max)
{
    if (idx < 0 || idx >= CRON_JOBS || !jobs[idx].used) return -1;
    char a[48], b[32], c[48], d[32], e[32];
    fmt_field(jobs[idx].m_min,  0, 59, a, sizeof(a));
    fmt_field(jobs[idx].m_hour, 0, 23, b, sizeof(b));
    fmt_field(jobs[idx].m_dom,  1, 31, c, sizeof(c));
    fmt_field(jobs[idx].m_mon,  1, 12, d, sizeof(d));
    fmt_field(jobs[idx].m_dow,  0, 6,  e, sizeof(e));
    ksnprintf(out, (size_t)max, "%s %s %s %s %s %s", a, b, c, d, e, jobs[idx].cmd);
    return 0;
}

void cron_stats(cron_stats_t *st)
{
    memset(st, 0, sizeof(*st));
    int n = 0;
    for (int i = 0; i < CRON_JOBS; i++) if (jobs[i].used) n++;
    st->loaded = n;
    st->enabled = cron_on;
    st->runs = runs_total;
    st->last_job = last_job;
    st->bad_lines = bad_lines;
    strncpy(st->last_cmd, last_cmd, CRON_CMD - 1);
    strncpy(st->last_time, last_time, sizeof(st->last_time) - 1);
}

/* --------------------------------------------------------------- selftest */
int cron_selftest(void)
{
    uint64_t m;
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

    cron_job_t j;
    if (cron_line_parse("# a comment", &j) != 1) return 0;
    if (cron_line_parse("   ", &j) != 1) return 0;
    if (cron_line_parse("* * * *", &j) != -1) return 0;
    if (cron_line_parse("60 * * * * echo x", &j) != -1) return 0;
    if (cron_line_parse("*/5 * * * * echo hi > /home/user/x.txt", &j) != 0) return 0;
    if (!(j.m_min & (1ull << 0)) || !(j.m_min & (1ull << 5)) || (j.m_min & (1ull << 1))) return 0;
    if (strcmp(j.cmd, "echo hi > /home/user/x.txt")) return 0;
    if (cron_line_parse("  30 8 * * 1-5   wget http://x/ /home/user/y  ", &j) != 0) return 0;
    if (!(j.m_min & (1ull << 30)) || !(j.m_hour & (1ull << 8))) return 0;
    if (j.m_dow != 0x3Eull || strcmp(j.cmd, "wget http://x/ /home/user/y")) return 0;

    /* due predicate */
    if (!job_due(&j, 30, 8, 20, 12, 3)) return 0;
    if (job_due(&j, 31, 8, 20, 12, 3)) return 0;
    if (job_due(&j, 30, 9, 20, 12, 3)) return 0;
    if (job_due(&j, 30, 8, 20, 12, 0)) return 0;
    if (!job_due(&j, 30, 8, 20, 12, 5)) return 0;
    return 1;
}