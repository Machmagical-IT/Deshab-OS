#include "kstd.h"
#include "irq.h"
#include "cpu.h"
#include "sched.h"
#include "usermode.h"
#include "timer.h"
#include "percpu.h"
#include "smp.h"

#define QUANTUM 4          /* timer ticks per slice (10 ms tick -> 40 ms) */
#define CANARY  0xC0FFEE42u

static task_t tasks[TASK_MAX];
static task_t idle_tasks[CPU_MAX];
static spin_t sched_lock = SPIN_INIT;
static uint32_t next_pid = 1;
static volatile uint32_t switches = 0;
static volatile int started = 0;

/* the thread entry stub lives in isr.asm */
extern void thread_entry(void);
extern void thread_main(void);

task_t *sched_current_cpu(int cpu)
{
    if (cpu < 0 || cpu >= CPU_MAX) return NULL;
    return (task_t *)g_cpu[cpu].cur;
}

task_t *sched_current(void) { return sched_current_cpu(cpu_self()); }

int sched_task_count(void)
{
    int n = 0;
    for (int i = 0; i < TASK_MAX; i++) if (tasks[i].state) n++;
    return n;
}

int sched_total_switches(void) { return (int)switches; }

void sched_pin(task_t *t, int cpu)
{
    if (t) t->pinned = cpu;
}

void sched_dump(void)
{
    klog("cpu  pid  name            state  ticks  slices");
    for (int c = 0; c < CPU_MAX; c++) {
        task_t *cur = (task_t *)g_cpu[c].cur;
        if (!g_cpu[c].online || !cur) continue;
        const char *st = cur->state == 3 ? "zombie" : (cur->state == 2 ? "run" : "ready");
        klog("%3d  %3u  %-14s  %-5s  %5u  %5u",
             c, (unsigned)cur->pid, cur->name, st,
             (unsigned)cur->ticks, (unsigned)cur->slices);
    }
    for (int i = 0; i < TASK_MAX; i++) {
        task_t *t = &tasks[i];
        if (!t->state || t->owner >= 0) continue;
        klog("     %3u  %-14s  %-5s  %5u  %5u",
             (unsigned)t->pid, t->name, "ready",
             (unsigned)t->ticks, (unsigned)t->slices);
    }
    klog("sched: %d threads, %u context switches", sched_task_count(), (unsigned)switches);
}

/* Build an initial interrupt-return frame on a fresh stack so the first
   dispatch pops straight into thread_entry. */
static uint32_t build_frame(uint8_t *stack_top, void (*fn)(void))
{
    uint32_t *sp = (uint32_t *)stack_top;
    *--sp = 0x202;                       /* eflags: IF set                 */
    *--sp = 0x08;                        /* cs                              */
    *--sp = (uint32_t)thread_entry;      /* eip                             */
    *--sp = 0;                           /* err code                        */
    *--sp = 32;                          /* int_no                          */
    for (int i = 0; i < 8; i++) *--sp = 0;   /* eax ecx edx ebx esp ebp esi edi */
    (void)fn;
    return (uint32_t)sp;
}

task_t *kthread_create(const char *name, void (*fn)(void))
{
    uint32_t f = cpu_irq_save();
    spin_lock(&sched_lock);
    for (int i = 0; i < TASK_MAX; i++) {
        if (tasks[i].state) continue;
        task_t *t = &tasks[i];
        uint8_t *stk = (uint8_t *)kmalloc(KSTACK_SZ);
        if (!stk) break;
        memset(t, 0, sizeof(*t));
        t->pid = next_pid++;
        strncpy(t->name, name, 15);
        t->name[15] = 0;
        t->stack = (uint32_t)stk;
        t->fn = fn;
        t->canary = CANARY;
        t->owner = -1;
        t->pinned = -1;
        *(uint32_t *)stk = CANARY;        /* guard word at the stack bottom  */
        t->esp = build_frame(stk + KSTACK_SZ, fn);
        t->state = 1;
        t->stack_size = KSTACK_SZ;
        spin_unlock(&sched_lock);
        cpu_flags_restore(f);
        return t;
    }
    spin_unlock(&sched_lock);
    cpu_flags_restore(f);
    return NULL;
}

void thread_main(void)
{
    task_t *cur = sched_current();
    if (!cur || !cur->fn) { kthread_exit(); return; }
    cur->fn();
    kthread_exit();
}

void kthread_exit(void)
{
    uint32_t f = cpu_irq_save();
    spin_lock(&sched_lock);
    task_t *cur = sched_current();
    if (cur && cur->state == 2) {
        cur->state = 3;
        cur->owner = -1;
        klog("sched: thread '%s' exited on cpu %d", cur->name, cpu_self());
    }
    spin_unlock(&sched_lock);
    cpu_flags_restore(f);
    kthread_yield();
    for (;;) hlt();
}

void kthread_yield(void)
{
    if (cpu_self() == 0) __asm__ volatile ("int $32");
    else                 __asm__ volatile ("int $48");
}

void sched_init(void)
{
    memset(tasks, 0, sizeof(tasks));
    memset(idle_tasks, 0, sizeof(idle_tasks));
    percpu_init_bsp();
    /* slot 0 is the boot context and stays pinned to the BSP: it owns the
       desktop, the UHCI controller and every ring-3 entry */
    tasks[0].pid = 0;
    strcpy(tasks[0].name, "main");
    tasks[0].state = 2;
    tasks[0].owner = 0;
    tasks[0].pinned = 0;
    tasks[0].canary = CANARY;
    tasks[0].next = NULL;
    g_cpu[0].cur = &tasks[0];
    g_cpu[0].online = 1;
    started = 1;
    klog("sched: preemptive round robin, quantum %d ticks", QUANTUM);
}

/* Called from the AP once its lapic, idt and stacks are usable. */
void sched_cpu_online(int cpu)
{
    if (cpu <= 0 || cpu >= CPU_MAX) return;
    task_t *idle = &idle_tasks[cpu];
    memset(idle, 0, sizeof(*idle));
    idle->pid = 0x8000u + (uint32_t)cpu;
    strncpy(idle->name, "idle", 15);
    idle->pinned = cpu;
    idle->owner = cpu;
    idle->state = 4;
    idle->stack = 0;            /* keeps using the ap trampoline stack */
    idle->stack_size = 0;
    g_cpu[cpu].cur = idle;
    g_cpu[cpu].online = 1;
    g_cpu[cpu].quantum = 0;
    klog("sched: cpu %d online, idle context installed", cpu);
}

/* Round-robin over the slot table, skipping tasks that are running on
   another cpu and respecting affinity.  Caller holds sched_lock. */
static task_t *pick_next(int cpu)
{
    percpu_t *p = &g_cpu[cpu];
    for (int step = 1; step <= TASK_MAX; step++) {
        int idx = (int)((p->last_pick + (uint32_t)step) % TASK_MAX);
        task_t *t = &tasks[idx];
        if (t->state != 1) continue;
        if (t->owner >= 0) continue;
        if (t->pinned >= 0 && t->pinned != cpu) continue;
        p->last_pick = (uint32_t)idx;
        return t;
    }
    return NULL;
}

static uint32_t switch_if_needed(uint32_t esp, int cpu, int force)
{
    percpu_t *p = &g_cpu[cpu];
    task_t *cur = (task_t *)p->cur;
    if (!cur) return esp;
    if (started && !force) {
        cur->esp = esp;
        cur->ticks++;
        if (++p->quantum < QUANTUM) return esp;
        p->quantum = 0;
    }
    if (p->in_user) return esp;        /* never migrate a ring-3 frame */

    if (cur->stack_size && *(uint32_t *)cur->stack != CANARY)
        klog("sched: stack canary smashed in '%s'", cur->name);

    uint32_t flags = cpu_irq_save();
    spin_lock(&sched_lock);
    task_t *pick = pick_next(cpu);
    if (!pick) {
        spin_unlock(&sched_lock);
        cpu_flags_restore(flags);
        if (cur->state == 4) p->idle_ticks++;
        return esp;
    }
    if (cur->state == 2) { cur->state = 1; cur->owner = -1; }
    pick->state = 2;
    pick->owner = cpu;
    pick->slices++;
    p->cur = pick;
    p->switches++;
    switches++;
    spin_unlock(&sched_lock);
    cpu_flags_restore(flags);
    return pick->esp;
}

/* BSP PIT tick (isr32). */
/* A ring-3 app that spins never returns through the syscall gate, and the
   desktop would freeze behind it. The tick keeps arriving (the gate does not
   mask IF), so after three seconds of containment we unwind the app exactly
   like a fault: the proxy sees UM_FAULT, marks it dead and the desktop lives. */
#define WATCHDOG_TICKS 600u
static uint32_t user_watch;

uint32_t sched_irq(uint32_t esp)
{
    int cpu = cpu_self();
    irq_bump(0);
    timer_irq();                    /* ticks, rtc, uhci poll, ap ipi fan-out */
    outb(0x20, 0x20);

    if (!started) return esp;
    g_cpu[cpu].ticks++;
    if (g_cpu[cpu].in_user) {
        extern volatile uint32_t g_in_syscall;
        if (g_in_syscall) { user_watch = 0; return esp; }
        if (!user_watch) user_watch = g_cpu[cpu].ticks;
        else if (g_cpu[cpu].ticks - user_watch > WATCHDOG_TICKS) {
            user_watch = 0;
            klog("watchdog: ring3 app exceeded %u ticks, unwinding", WATCHDOG_TICKS);
            user_fault_unwind();
        }
        return esp;
    }
    user_watch = 0;
    return switch_if_needed(esp, cpu, 0);
}

/* AP tick (isr48): BSP fans the PIT out as an IPI so every core schedules
   on the same 10 ms grid without calibrating the per-core lapic timer. */
uint32_t sched_ipi_esp(uint32_t esp)
{
    int cpu = cpu_self();
    irq_bump(16);
    ipi_irq();                     /* keeps the IPI counter in the UI alive */
    g_cpu[cpu].ticks++;
    if (!started) return esp;
    if (!g_cpu[cpu].online) return esp;
    return switch_if_needed(esp, cpu, 0);
}

/* read-only view of the task table for the Activity Monitor app */
int sched_task_snapshot(int i, const char **name, int *state, uint32_t *ticks, uint32_t *slices)
{
    if (i < 0) return 0;
    int seen = 0;
    for (int k = 0; k < TASK_MAX; k++) {
        if (!tasks[k].state) continue;
        if (seen++ != i) continue;
        *name = tasks[k].name;
        *state = tasks[k].state;
        *ticks = tasks[k].ticks;
        *slices = tasks[k].slices;
        return 1;
    }
    return 0;
}

/* richer snapshot for the ps command: pid, name, state, ticks, slices */
int sched_task_ps(int i, int *pid, const char **name, int *state,
                  uint32_t *ticks, uint32_t *slices)
{
    if (i < 0) return 0;
    int seen = 0;
    for (int k = 0; k < TASK_MAX; k++) {
        if (!tasks[k].state) continue;
        if (seen++ != i) continue;
        if (pid) *pid = (int)tasks[k].pid;
        if (name) *name = tasks[k].name;
        if (state) *state = tasks[k].state;
        if (ticks) *ticks = tasks[k].ticks;
        if (slices) *slices = tasks[k].slices;
        return 1;
    }
    return 0;
}

/* stop a kernel worker by pid. The running task and the per-CPU idle
   contexts refuse: one must exit itself, the other must never die. */
int sched_kill(int pid)
{
    uint32_t f = cpu_irq_save();
    spin_lock(&sched_lock);
    int rc = -1;
    void *stk = 0;
    task_t *cur = sched_current();
    for (int i = 0; i < TASK_MAX; i++) {
        task_t *t = &tasks[i];
        if (!t->state || (int)t->pid != pid) continue;
        if (t->state == 4) { rc = -2; break; }
        if (t == cur) { rc = -3; break; }
        t->state = 0;
        t->owner = -1;
        t->canary = 0;
        stk = (void *)t->stack;
        t->stack = 0;
        rc = 0;
        break;
    }
    spin_unlock(&sched_lock);
    cpu_flags_restore(f);
    if (stk) kfree(stk);
    return rc;
}

void sched_cpu_stats(int cpu, uint32_t *ticks, uint32_t *sw, const char **name)
{
    if (cpu < 0 || cpu >= CPU_MAX) return;
    if (ticks) *ticks = g_cpu[cpu].ticks;
    if (sw) *sw = g_cpu[cpu].switches;
    if (name) {
        task_t *cur = (task_t *)g_cpu[cpu].cur;
        *name = cur ? cur->name : "?";
    }
}
