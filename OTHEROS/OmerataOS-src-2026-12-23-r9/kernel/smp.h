#ifndef SMP_H
#define SMP_H
#include "kstd.h"

void smp_init(void);
int  smp_cpu_count(void);
void smp_ipi_all(uint8_t vector);
uint32_t smp_ipi_count(void);
uint32_t smp_ap_online(void);
int  smp_is_bsp(void);
int  smp_ap_online_id(int idx);
void ipi_irq(void);
void idt_reload(void);

#endif
