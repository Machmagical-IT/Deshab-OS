#ifndef IRQ_H
#define IRQ_H
#include "kstd.h"

typedef struct {
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t int_no, err_code;
} registers_t;

void interrupts_init(void);
void timer_irq(void);
void kbd_irq(void);
void mouse_irq(void);
void panic_screen(const char *title, const char *detail);

/* per-line IRQ accounting for /proc/interrupts and ktest */
uint32_t irq_count(int n);
uint32_t irq_total(void);
void     irq_bump(int n);        /* n = 0..15 PIC line, 16 = APIC timer */

#endif
