; ----------------------------------------------------------------------------
;  OmerataOS - application processor startup trampoline
;  Copied to 0x6000 by the BSP and entered in real mode through SIPI vector 6.
;  It switches the AP to protected mode and jumps into ap_entry(); the C half
;  works out which slot belongs to this AP by reading its own local APIC id.
; ----------------------------------------------------------------------------
BITS 16
ORG 0x6000

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x6F00
    lgdt [gdt_desc]
    mov eax, cr0
    or  eax, 1
    mov cr0, eax
    jmp dword 0x08:pm_entry

BITS 32
pm_entry:
    ; join the BSP address space before the first C instruction
    mov eax, [0x5F04]
    test eax, eax
    jz  .nopg
    mov cr3, eax
    mov eax, cr4
    or  eax, 0x10
    mov cr4, eax
    mov eax, cr0
    or  eax, 0x80000000
    mov cr0, eax
.nopg:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x6F00
    call dword [0x5F00]
hang:
    cli
    hlt
    jmp hang

align 8
gdt:
    dq 0
    dq 0x00CF9A000000FFFF
    dq 0x00CF92000000FFFF
gdt_end:

gdt_desc:
    dw gdt_end - gdt - 1
    dd gdt

times 0x400 - ($ - $$) db 0
