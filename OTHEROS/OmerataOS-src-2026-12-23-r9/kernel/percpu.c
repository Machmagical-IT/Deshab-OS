#include "kstd.h"
#include "percpu.h"

percpu_t g_cpu[CPU_MAX];
int g_cpu_count = 1;

static uint8_t apic_slot[256];

void percpu_init_bsp(void)
{
    memset(g_cpu, 0, sizeof(g_cpu));
    memset(apic_slot, 0xFF, sizeof(apic_slot));
    g_cpu[0].index = 0;
    g_cpu[0].is_bsp = 1;
    g_cpu[0].online = 1;
    g_cpu[0].apic_id = *(volatile uint32_t *)0xFEE00020u >> 24;
    apic_slot[g_cpu[0].apic_id & 0xFF] = 0;
    g_cpu_count = 1;
}

void percpu_set_apic(uint32_t apic_id, int cpu)
{
    if (cpu < 0 || cpu >= CPU_MAX) return;
    g_cpu[cpu].apic_id = apic_id;
    g_cpu[cpu].index = cpu;
    apic_slot[apic_id & 0xFF] = (uint8_t)cpu;
    if (cpu + 1 > g_cpu_count) g_cpu_count = cpu + 1;
}

int cpu_from_apic(uint32_t apic_id)
{
    uint8_t s = apic_slot[apic_id & 0xFF];
    if (s == 0xFF) return -1;
    return (int)s;
}

/* The local APIC id register is readable even before the APIC is enabled and
   it is identity-mapped, so this is safe from the very first instruction. */
int cpu_self(void)
{
    uint8_t s = apic_slot[(*(volatile uint32_t *)0xFEE00020u >> 24) & 0xFF];
    return s == 0xFF ? 0 : (int)s;
}

int percpu_cpu_count(void) { return g_cpu_count; }
