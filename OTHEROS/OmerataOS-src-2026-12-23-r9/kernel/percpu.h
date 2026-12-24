#ifndef PERCPU_H
#define PERCPU_H
#include "kstd.h"

#define CPU_MAX 8

/* One of these per physical core.  Everything a cpu needs to schedule and to
   take interrupts while a ring-3 task is running lives here, so two cores can
   be inside the kernel at the same time without sharing a single save area. */
typedef struct {
    uint32_t apic_id;
    int      index;
    int      online;
    int      is_bsp;
    volatile uint32_t ticks;      /* timer/IPI ticks seen by this cpu        */
    volatile uint32_t switches;   /* context switches performed here         */
    volatile uint32_t idle_ticks; /* ticks with nothing runnable             */
    void    *cur;                 /* task_t * currently on this cpu          */
    uint32_t quantum;
    int      in_user;             /* ring-3 running: never preempt this cpu   */
    uint32_t last_pick;           /* round-robin cursor over the task table   */
    uint32_t esp0;                /* TSS ss0:esp0 for ring-3 entries          */
    uint32_t sys_stack;           /* ring-0 stack used while in ring 3        */
} percpu_t;

extern percpu_t g_cpu[CPU_MAX];
extern int g_cpu_count;

void percpu_init_bsp(void);
void percpu_set_apic(uint32_t apic_id, int cpu);
int  cpu_from_apic(uint32_t apic_id);
int  cpu_self(void);              /* current cpu index (0 when unknown)      */
int  percpu_cpu_count(void);

#endif
