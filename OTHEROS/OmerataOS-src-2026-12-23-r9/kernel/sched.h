#ifndef SCHED_H
#define SCHED_H
#include "kstd.h"

#define TASK_MAX   24
#define KSTACK_SZ  8192

/* state: 0 free, 1 ready, 2 running, 3 zombie, 4 idle */
typedef struct task {
    uint32_t   esp;          /* saved kernel stack pointer                    */
    uint32_t   stack;        /* base of the kernel stack                     */
    uint32_t   stack_size;
    uint32_t   pid;
    char       name[16];
    int        state;
    volatile uint32_t ticks; /* timer ticks consumed                          */
    volatile uint32_t slices;/* times scheduled                               */
    uint32_t   canary;       /* stack guard value                             */
    void     (*fn)(void);
    int        owner;        /* cpu currently running this task, -1 = ready   */
    int        pinned;       /* cpu affinity, -1 = any                        */
    struct task *next;
} task_t;

void    sched_init(void);
task_t *kthread_create(const char *name, void (*fn)(void));
void    kthread_exit(void);
void    kthread_yield(void);
uint32_t sched_irq(uint32_t esp);        /* BSP PIT entry (isr32)           */
uint32_t sched_ipi_esp(uint32_t esp);    /* AP tick entry  (isr48)          */
void    sched_cpu_online(int cpu);       /* AP builds its idle context      */
void    sched_dump(void);
task_t *sched_current(void);
task_t *sched_current_cpu(int cpu);
int     sched_task_count(void);
int     sched_total_switches(void);
int     sched_task_snapshot(int i, const char **name, int *state, uint32_t *ticks, uint32_t *slices);
int     sched_task_ps(int i, int *pid, const char **name, int *state,
                     uint32_t *ticks, uint32_t *slices);
int     sched_kill(int pid);
void    sched_pin(task_t *t, int cpu);
void    sched_cpu_stats(int cpu, uint32_t *ticks, uint32_t *switches, const char **name);

#endif
