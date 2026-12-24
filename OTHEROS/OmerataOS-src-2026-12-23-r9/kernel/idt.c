#include "kstd.h"
#include "irq.h"
#include "gfx.h"
#include "timer.h"
#include "drivers.h"
#include "smp.h"
#include "usermode.h"

/* 16-byte long-mode interrupt gate. The kernel runs in 32-bit
   compatibility mode, but the CPU walks the IDT with 64-bit entries. */
typedef struct {
    uint16_t base_lo;
    uint16_t sel;
    uint8_t  ist;
    uint8_t  flags;
    uint16_t base_mid;
    uint32_t base_hi;
    uint32_t zero;
} __attribute__((packed)) idt_entry_t;

typedef struct {
    uint16_t limit;
    uint32_t base;
} __attribute__((packed)) idt_ptr_t;

typedef struct {
    uint16_t base_lo;
    uint16_t sel;
    uint8_t  zero;
    uint8_t  flags;
    uint16_t base_hi;
} __attribute__((packed)) idt32_entry_t;

static idt32_entry_t idt32[256];
static idt_ptr_t idtp32;

static void idt_set_gate32(int n, uint32_t base, uint16_t sel, uint8_t flags)
{
    idt32[n].base_lo = base & 0xFFFF;
    idt32[n].sel = sel;
    idt32[n].zero = 0;
    idt32[n].flags = flags;
    idt32[n].base_hi = (base >> 16) & 0xFFFF;
}

extern uint32_t isr_stub_table[];
extern void isr_bridge(void);

static idt_entry_t idt[256];
static idt_ptr_t   idtp;

static void idt_set_gate(int n, uint32_t base, uint16_t sel, uint8_t flags)
{
    idt[n].base_lo = base & 0xFFFF;
    idt[n].sel = sel;
    idt[n].ist = 0;
    idt[n].flags = flags;
    idt[n].base_mid = (base >> 16) & 0xFFFF;
    idt[n].base_hi = 0;
    idt[n].zero = 0;
}

static void pic_remap(void)
{
    outb(0x20, 0x11); io_wait();
    outb(0xA0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait();
    outb(0xA1, 0x28); io_wait();
    outb(0x21, 0x04); io_wait();
    outb(0xA1, 0x02); io_wait();
    outb(0x21, 0x01); io_wait();
    outb(0xA1, 0x01); io_wait();
    outb(0x21, 0xF8);          /* timer, keyboard, cascade */
    outb(0xA1, 0xEF);          /* IRQ12 open */
    extern volatile uint32_t g_iso_installer;
    /* installer no longer masks every IRQ: it needs kbd/mouse to be usable */
}

void interrupts_init(void)
{
    extern volatile uint32_t g_lm_active;
    if (!g_lm_active) {
        memset(idt32, 0, sizeof(idt32));
        for (int i = 0; i < 49; i++)
            idt_set_gate32(i, isr_stub_table[i], 0x08, 0x8E);
        idtp32.limit = sizeof(idt32) - 1;
        idtp32.base = (uint32_t)&idt32;
        __asm__ volatile ("lidt %0" : : "m"(idtp32));
        pic_remap();
        __asm__ volatile ("sti");
        return;
    }
    memset(idt, 0, sizeof(idt));
    for (int i = 0; i < 32; i++)
        idt_set_gate(i, isr_stub_table[i], 0x08, 0x8E);
    /* Every hardware vector now lands in a kernel-side 32-bit stub, so no
       cpu needs the fixed 0x4F00 save area any more: an AP can take its own
       timer IPI without touching what the BSP is doing. */
    {
        for (int i = 32; i < 49; i++)
            idt_set_gate(i, isr_stub_table[i], 0x08, 0x8E);
    }

    *(volatile uint32_t *)0x4F04 = (uint32_t)isr_bridge;
    idtp.limit = sizeof(idt) - 1;
    idtp.base = (uint32_t)&idt;
    __asm__ volatile ("lidt %0" : : "m"(idtp));

    pic_remap();
    extern volatile uint32_t g_iso_installer;
    __asm__ volatile ("sti");
}

static const char *exception_names[] = {
    "Divide by zero", "Debug", "NMI", "Breakpoint", "Overflow", "Bound range",
    "Invalid opcode", "Device not available", "Double fault", "Coprocessor segment",
    "Invalid TSS", "Segment not present", "Stack fault", "General protection",
    "Page fault", "Reserved", "x87 floating point", "Alignment check",
    "Machine check", "SIMD floating point", "Virtualization", "Control protection"
};

void panic_screen(const char *title, const char *detail);

/* 16 legacy PIC lines are all this machine can raise; the counters are
   incremented even when the handler itself is a stub. */
static uint32_t irq_ticks[16];
static uint32_t apic_ticks;      /* local APIC timer, vector 48 */

void irq_bump(int n)
{
    if (n == 16) apic_ticks++;
    else if (n >= 0 && n < 16) irq_ticks[n]++;
}

uint32_t irq_count(int n)
{
    if (n == 16) return apic_ticks;
    return (n >= 0 && n < 16) ? irq_ticks[n] : 0;
}
uint32_t irq_total(void)
{
    uint32_t t = apic_ticks;
    for (int i = 0; i < 16; i++) t += irq_ticks[i];
    return t;
}

void irq_dispatch64(uint32_t vec)
{
    if (vec >= 32 && vec <= 47) {
        int irq = (int)vec - 32;
        irq_ticks[irq]++;
        if (irq == 0) timer_irq();
        else if (irq == 1) kbd_irq();
        else if (irq == 12) mouse_irq();
        if (irq >= 8) outb(0xA0, 0x20);
        outb(0x20, 0x20);
    } else if (vec == 48) {
        apic_ticks++;
        ipi_irq();
        *(volatile uint32_t *)0xFEE000B0 = 0;
    }
}

void interrupt_dispatch(registers_t *r)
{
    if (r->int_no < 32) {
        uint32_t eip = *(uint32_t*)((uint8_t*)r + 40);
        uint32_t cs = *(uint32_t*)((uint8_t*)r + 44);
        uint32_t eflags = *(uint32_t*)((uint8_t*)r + 48);
        if ((cs & 3) == 3) {
            uint32_t cr2 = 0;
            if (r->int_no == 14) __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
            /* the fault came from ring 3: kill the app, keep the desktop */
            klog("ring3: fault %u err=%x eip=%08x cs=%x cr2=%08x -- call unwound",
                 r->int_no, r->err_code, eip, cs, cr2);
            user_fault_unwind();
            return;
        }
        uint32_t cr0, cr2 = 0;
        __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
        if (r->int_no == 14) __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
        const char *name = r->int_no < 22 ? exception_names[r->int_no] : "CPU exception";
        klog("EXCEPTION %u (%s) err=%x eip=%08x eflags=%08x cr0=%08x cr2=%08x",
             r->int_no, name, r->err_code, eip, eflags, cr0, cr2);
        char det[120];
        ksnprintf(det, sizeof(det), "%s   出错地址 %08x   错误码 %04x   访问地址 %08x",
                  name, eip, r->err_code, cr2);
        panic_screen("内核异常", det);
        return;
    }

    if (r->int_no >= 32 && r->int_no <= 47) {
        int irq = (int)r->int_no - 32;
        irq_ticks[irq]++;
        if (irq == 0) timer_irq();
        else if (irq == 1) kbd_irq();
        else if (irq == 12) mouse_irq();

        if (irq >= 8) outb(0xA0, 0x20);
        outb(0x20, 0x20);
        return;
    }
    if (r->int_no == 48) {          /* IPI: local APIC timer/vector 0x30 */
        apic_ticks++;
        ipi_irq();
        *(volatile uint32_t *)0xFEE000B0 = 0;
    }
}

void idt_add_syscall_gate(void)
{
    extern void syscall_stub(void);
    extern volatile uint32_t g_lm_active;
    if (!g_lm_active) {
        idt_set_gate32(128, (uint32_t)syscall_stub, 0x08, 0xEF);
        __asm__ volatile ("lidt %0" : : "m"(idtp32));
    } else {
        idt_set_gate(128, (uint32_t)syscall_stub, 0x08, 0xEF);
        __asm__ volatile ("lidt %0" : : "m"(idtp));
    }
}

void idt_reload(void)
{
    extern volatile uint32_t g_lm_active;
    if (!g_lm_active) __asm__ volatile ("lidt %0" : : "m"(idtp32));
    else              __asm__ volatile ("lidt %0" : : "m"(idtp));
}

/* ---------------------------------------------------------------- panic UI */
void panic_screen(const char *title, const char *detail)
{
    if (!gfx_ready()) kpanic(title);

    gfx_reset_clip();
    gfx_fill(0, 0, gfx_width(), gfx_height(), RGB(8, 8, 10));
    gfx_rrect(64, 96, 6, 96, 3, RGB(10, 132, 255));
    gfx_text(96, 96, "OMERATA OS", RGB(10, 132, 255), 2);
    gfx_text(96, 136, "内核遇到致命错误，系统已停止", RGB(150, 154, 166), 1);
    gfx_text(96, 180, title, RGB(255, 255, 255), 1);
    gfx_text(96, 208, detail, RGB(170, 174, 186), 1);
    gfx_text(96, 246, "寄存器与出错地址已写入 dmesg（串口日志）", RGB(140, 144, 158), 1);
    gfx_text(96, 274, "请按住电源键复位，或按 Ctrl+Alt+Del 重启", RGB(110, 114, 128), 1);
    for (;;) hlt();
}
