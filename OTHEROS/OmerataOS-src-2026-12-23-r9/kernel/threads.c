#include "kstd.h"
#include "threads.h"
#include "sched.h"
#include "smp.h"
#include "timer.h"
#include "blk.h"
#include "cpu.h"

static volatile uint32_t clock_ticks;
static volatile uint32_t ipi_rounds;
static volatile uint32_t disk_reads;

/* a worker that wakes every 120 ms: proves preemption, keeps the desktop
   responsive because it sleeps in hlt between slices */
static void thread_clock(void)
{
    for (;;) {
        clock_ticks++;
        timer_sleep_ms(120);
        kthread_yield();
    }
}

/* every 200 ms ping the application processors through the local APICs and
   let them count the interrupts */
static void thread_ipi(void)
{
    for (;;) {
        if (smp_cpu_count() > 1) {
            smp_ipi_all(0x30);
            ipi_rounds++;
        }
        timer_sleep_ms(200);
        kthread_yield();
    }
}

/* one raw sector read from the block device, three times a second */
static void thread_disk(void)
{
    static uint8_t scratch[512] __attribute__((aligned(16)));
    for (;;) {
        if (blk_read(0, 1, scratch) == 0) disk_reads++;
        timer_sleep_ms(300);
        kthread_yield();
    }
}

void threads_start(void)
{
    sched_init();
    kthread_create("clock", thread_clock);
    kthread_create("ipiprobe", thread_ipi);
    kthread_create("diskio", thread_disk);
}

uint32_t threads_clock_ticks(void) { return clock_ticks; }
uint32_t threads_ipi_rounds(void) { return ipi_rounds; }
uint32_t threads_disk_reads(void) { return disk_reads; }
