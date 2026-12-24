#include "kstd.h"
#include "cpu.h"
#include "smp.h"
#include "timer.h"
#include "irq.h"
#include "percpu.h"
#include "sched.h"
#include "mm.h"
#include "layout.h"

#define LAPIC_BASE 0xFEE00000u
#define MAILBOX    0x5F00u          /* mail[0].entry must stay at 0x5F00: the */
#define AP_TARGET_ADDR 0x5E00u      /* ap trampoline does "call [0x5F00]"     */

typedef struct {
    uint32_t entry;
    uint32_t stack;
    uint32_t idx;
    uint32_t ready;
    uint32_t lapic_id;
} ap_mail_t;

#define MAIL_TARGET ((volatile uint32_t *)AP_TARGET_ADDR)

static ap_mail_t *mail = (ap_mail_t *)MAILBOX;

static volatile uint32_t lapic_base = LAPIC_BASE;
static uint32_t bsp_lapic = 0xFFFFFFFFu;
static int cpu_count = 1;
static volatile int smp_booted;

volatile uint32_t smp_ap_lapic[8];
static uint32_t smp_cpu_ids;

extern char ap_blob_start[];
extern char ap_blob_end[];

static inline uint32_t lapic_read(uint32_t off)
{
    return *(volatile uint32_t *)(lapic_base + off);
}
static inline void lapic_write(uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(lapic_base + off) = v;
}

static inline void wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static void lapic_enable(void)
{
    /* IA32_APIC_BASE: set the enable bit and pin the base at 0xFEE00000 */
    uint64_t base = rdmsr(0x1B);
    base |= 0x800;
    base = (base & ~0xFFFFF000ull) | (uint64_t)lapic_base;
    wrmsr(0x1B, base);

    lapic_write(0xF0, 0x1FF);      /* spurious vector 0xFF + software enable */
    lapic_write(0x80, 0);          /* task priority 0                        */
    lapic_write(0xE0, 0xFFFFFFFF); /* flat logical destination               */
    lapic_write(0xD0, 0x0F000000); /* all cpus accept fixed delivery         */
    if (bsp_lapic == 0xFFFFFFFFu) bsp_lapic = lapic_read(0x20) >> 24;
    klog("smp: lapic enabled, version %x id %u", lapic_read(0x30) & 0xFF,
         (unsigned)(lapic_read(0x20) >> 24));
}


/* ------------------------------------------------------------ ACPI tables */
static uint32_t find_rsdp(void)
{
    for (uint32_t p = 0xE0000; p < 0x100000; p += 16) {
        uint8_t *m = (uint8_t *)p;
        if (m[0] == 'R' && m[1] == 'S' && m[2] == 'D' && m[3] == ' ' &&
            m[4] == 'P' && m[5] == 'T' && m[6] == 'R') return p;
    }
    return 0;
}

typedef struct {
    uint8_t  type;
    uint8_t  len;
    uint8_t  proc_id;
    uint8_t  apic_id;
    uint32_t flags;
} madt_lapic_t;

static void acpi_scan(void)
{
    uint32_t rsdp = find_rsdp();
    if (!rsdp) { klog("smp: no rsdp, single cpu"); return; }

    uint32_t rsdt = *(uint32_t *)(rsdp + 16);
    if (!rsdt) { klog("smp: no rsdt"); return; }

    uint8_t *r = (uint8_t *)rsdt;
    uint32_t len = *(uint32_t *)(r + 4);
    int n = (int)((len - 36) / 4);
    uint32_t madt = 0;
    for (int i = 0; i < n; i++) {
        uint32_t t = *(uint32_t *)(r + 36 + i * 4);
        uint8_t *h = (uint8_t *)t;
        if (h[0] == 'A' && h[1] == 'P' && h[2] == 'I' && h[3] == 'C') madt = t;
    }
    if (!madt) { klog("smp: no madt"); return; }

    uint8_t *m = (uint8_t *)madt;
    uint32_t mlen = *(uint32_t *)(m + 4);
    uint32_t lapic_addr = *(uint32_t *)(m + 36);
    if (lapic_addr) lapic_base = lapic_addr;

    int apic_ids[16];
    int cnt = 0;
    uint32_t off = 44;
    while (off + 2 <= mlen) {
        uint8_t type = m[off];
        uint8_t l = m[off + 1];
        if (!l) break;
        if (type == 0) {
            madt_lapic_t *e = (madt_lapic_t *)(m + off);
            if ((e->flags & 1) && cnt < 16) apic_ids[cnt++] = e->apic_id;
        }
        off += l;
    }

    cpu_count = cnt ? cnt : 1;
    bsp_lapic = lapic_read(0x20) >> 24;
    klog("smp: madt at %x, lapic at %x, %d cpu(s)", madt, lapic_base, cpu_count);
    int slot = 1;
    for (int i = 0; i < cnt; i++) {
        smp_ap_lapic[i & 7] = (uint32_t)apic_ids[i];
        if ((uint32_t)apic_ids[i] == bsp_lapic) continue;
        if (slot < CPU_MAX) {
            percpu_set_apic((uint32_t)apic_ids[i], slot);
            g_cpu[slot].online = 1;
            klog("smp:   cpu apic id %d -> slot %d", apic_ids[i], slot);
            slot++;
        }
    }
    smp_cpu_ids = (uint32_t)slot;
}

/* ------------------------------------------------------------- AP startup */
static void delay_us(uint32_t us)
{
    uint32_t start = timer_uptime_ms();
    while ((timer_uptime_ms() - start) * 1000 < us) __asm__ volatile ("pause");
}

static volatile uint32_t ap_done_count;

/* the C half of the AP trampoline */
void ap_entry(void)
{
    uint32_t id = lapic_read(0x20) >> 24;
    int idx = cpu_from_apic(id);
    if (idx <= 0) {
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /*
     * We are still running on the tiny real-mode stack; switch to the stack
     * that belongs to this slot before doing anything that pushes.
     */
    __asm__ volatile ("mov %0, %%esp" : : "r"(KERNEL_AP_STACK_TOP - (uint32_t)idx * 0x2000u));
    smp_ap_lapic[idx & 7] = id;
    /* enable the local APIC so an INIT/SIPI storm cannot wedge it */
    lapic_write(0xF0, 0x1FF);
    /*
     * Interrupt firewall: priority 2 covers every legacy PIC vector
     * (0x20..0x2F: PIT, keyboard, cascade, mouse).  Raising the AP task
     * priority to 0x20 blocks all of them while still accepting the
     * scheduling IPI on vector 0x30 (priority 3).  LINT0/1 are masked too,
     * so the 8259 can never deliver an ExtINT to an AP.  Timer, PS/2 and
     * UHCI polling stay BSP-only by construction, not by luck.
     */
    lapic_write(0x80, 0x20);       /* TPR: block PIC priorities 0..2         */
    lapic_write(0x350, 0x10000);   /* LVT LINT0 masked                       */
    lapic_write(0x360, 0x10000);   /* LVT LINT1 masked                       */
    idt_reload();
    __asm__ volatile ("sti");
    klog("smp: ap %u irq firewall tpr=20 lint=masked (pic/uhci stay bsp)",
         (unsigned)idx);
    mail[idx].lapic_id = id;
    mail[idx].ready = 1;
    atomic_inc(&ap_done_count);
    klog("smp: ap %u online, lapic id %u, entering the scheduler",
         (unsigned)idx, (unsigned)id);
    sched_cpu_online(idx);
    for (;;) __asm__ volatile ("sti; hlt");
}

static void boot_aps(void)
{
    int n = 0;
    for (int i = 0; i < CPU_MAX; i++) {
        MAIL_TARGET[i] = 0;
        mail[i].ready = 0;
        if (g_cpu[i].online && !g_cpu[i].is_bsp) {
            MAIL_TARGET[i] = g_cpu[i].apic_id;
            mail[i].stack = KERNEL_AP_STACK_TOP - (uint32_t)i * 0x2000;
            n++;
        }
    }
    if (!n) { klog("smp: no ap to start"); return; }
    mail[0].entry = (uint32_t)&ap_entry;

    /* INIT all application processors, then two SIPIs, vector 6 -> 0x6000.
       Shorthand 11 means "all but me", so the BSP is never reset. */
    lapic_write(0x300, 0x000C4500u);
    for (int i = 0; i < 200; i++) { if (!(lapic_read(0x300) & 0x1000)) break; }
    delay_us(10000);
    for (int pass = 0; pass < 2; pass++) {
        lapic_write(0x300, 0x000C4606u);
        for (int i = 0; i < 200; i++) { if (!(lapic_read(0x300) & 0x1000)) break; }
        delay_us(300);
    }

    for (int i = 0; i < 400; i++) {
        if (ap_done_count >= (uint32_t)n) break;
        delay_us(1000);
    }
    if (ap_done_count < (uint32_t)n)
        klog("smp: %d of %d ap(s) responded", (int)ap_done_count, n);
}

void smp_init(void)
{
    percpu_init_bsp();
    acpi_scan();
    memcpy((void *)0x6000, ap_blob_start, (size_t)(ap_blob_end - ap_blob_start));
    lapic_enable();
    if (cpu_count <= 1) { klog("smp: running on the bsp only"); return; }

    ap_done_count = 0;
    smp_booted = 1;
    mail[0].stack = mm_page_dir();     /* ap.asm picks CR3 up from 0x5F04 */
    boot_aps();
    klog("smp: %d ap(s) started", (int)ap_done_count);
    klog("smp: bsp owns pic/timer/uhci, aps schedule on ipi 0x30");
}

int smp_cpu_count(void) { return cpu_count; }

int smp_is_bsp(void)
{
    if (!smp_booted) return 1;
    return (lapic_read(0x20) >> 24) == bsp_lapic;
}

int smp_ap_online_id(int idx)
{
    if (idx < 0 || idx >= 8) return -1;
    return (int)smp_ap_lapic[idx];
}

/* -------------------------------------------------------------- cross ipi */
volatile uint32_t smp_ipi_acks = 0;
volatile uint32_t smp_ipi_sent = 0;

void ipi_irq(void)
{
    atomic_inc((volatile uint32_t *)&smp_ipi_acks);
}

void smp_ipi_all(uint8_t vector)
{
    if (ap_done_count == 0) return;
    /* shorthand 11 = all but self: one ICR write reaches every online AP.
       The old loop sent the same broadcast once per table slot. */
    lapic_write(0x300, 0x000C0000u | (vector & 0xFF));
    smp_ipi_sent += ap_done_count;
    for (int i = 0; i < 200; i++) {
        if (!(lapic_read(0x300) & 0x1000)) break;
        __asm__ volatile ("pause");
    }
}

uint32_t smp_ipi_count(void) { return smp_ipi_acks; }

uint32_t smp_ap_online(void) { return ap_done_count; }
