; ----------------------------------------------------------------------------
;  OmerataOS - interrupt stubs
; ----------------------------------------------------------------------------
BITS 32

extern sched_irq
extern sched_ipi_esp
extern irq_dispatch64
extern thread_main
extern g_user_unwind_esp
extern user_resume

; IRQ0 gets its own stub: it swaps stacks, so it cannot use isr_common.
global isr32
isr32:
    push dword 0
    push dword 32
    pushad
    mov eax, esp
    push eax
    call sched_irq
    add esp, 4
    mov edx, eax
    mov eax, [g_user_unwind_esp]
    test eax, eax
    jz .isr32_plain
    mov dword [g_user_unwind_esp], 0
    mov esp, eax
    jmp user_resume
.isr32_plain:
    mov esp, edx
    popad
    add esp, 8
    iretd

; IPI 0x30: the AP tick.  Same stack swap as IRQ0 so a parked AP can be
; switched onto a runnable thread without any shared save area.
global isr48
isr48:
    push dword 0
    push dword 48
    pushad
    mov eax, esp
    push eax
    call sched_ipi_esp
    add esp, 4
    mov esp, eax
    popad
    add esp, 8
    iretd

global thread_entry
thread_entry:
    sti
    call thread_main
    hlt
    jmp $ - 2

%macro ISR_NOERR 1
global isr%1
isr%1:
    push dword 0
    push dword %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
global isr%1
isr%1:
    push dword %1
    jmp isr_common
%endmacro

section .text
extern interrupt_dispatch

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

%assign i 33
%rep 15
ISR_NOERR i
%assign i i+1
%endrep

isr_common:
    cld
    pushad
    mov eax, esp
    push eax
    call interrupt_dispatch
    add esp, 4
    ; a fault taken while the cpu was in ring 3 unwinds straight back to the
    ; kernel-side user_call that started the app instead of panicking
    mov eax, [g_user_unwind_esp]
    test eax, eax
    jz .plain
    mov dword [g_user_unwind_esp], 0
    mov esp, eax
    jmp user_resume
.plain:
    popad
    add esp, 8
    iretd

global isr_bridge
isr_bridge:
    cli
    mov esp, 0x1D0000
    pushad
    push dword [0x4F00]
    call irq_dispatch64
    add esp, 4
    popad
    mov esp, dword [0x4F38]
    push dword [0x4F40]
    push dword [0x4F50]
    push dword [0x4F48]
    iretd

section .data
global isr_stub_table
isr_stub_table:
    dd isr0, isr1, isr2, isr3, isr4, isr5, isr6, isr7, isr8, isr9, isr10, isr11
    dd isr12, isr13, isr14, isr15, isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23
    dd isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31
    dd isr32
%assign n 33
%rep 15
    dd isr %+ n
%assign n n+1
%endrep
    dd isr48
