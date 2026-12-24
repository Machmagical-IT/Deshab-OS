#ifndef CRON_H
#define CRON_H
#include "kstd.h"

/* Periodic command scheduler (r6).  The crontab lives on ext4 as
   /home/user/.crontab; each non-comment line is
       minute hour day-of-month month day-of-week command...
   Fields accept *, single values, ranges a-b, lists a,b,c and /step.
   cron_tick() is called from the desktop loop and fires once per minute. */
#define CRON_JOBS   8
#define CRON_CMD    96

typedef struct {
    uint8_t  used;
    uint64_t m_min, m_hour, m_dom, m_mon, m_dow;   /* bit masks (minute needs 60 bits) */
    char     cmd[CRON_CMD];
} cron_job_t;

typedef struct {
    int      loaded;        /* jobs parsed from the crontab          */
    int      enabled;       /* 1 while the scheduler fires           */
    uint32_t runs;          /* commands executed since boot          */
    int      last_job;      /* 1-based index of last job, 0 = none   */
    int      bad_lines;     /* lines rejected by the parser          */
    char     last_cmd[CRON_CMD];
    char     last_time[12]; /* "HH:MM:SS" local                     */
} cron_stats_t;

void cron_init(void);
void cron_tick(void);
int  cron_reload(void);
int  cron_run(int idx);                 /* 0-based slot; returns 0 on success */
int  cron_format_job(int idx, char *out, int max);
void cron_stats(cron_stats_t *st);
void cron_set_enabled(int on);
int  cron_line_parse(const char *line, cron_job_t *out);
int  cron_selftest(void);

#endif