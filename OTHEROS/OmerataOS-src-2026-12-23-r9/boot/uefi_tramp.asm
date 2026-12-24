; ---------------------------------------------------------------------------
;  UEFI -> 32-bit protected mode trampoline.
;  The PE loader copies these bytes to 0x8100, builds a 4-level identity map
;  (0..4 GiB) and a flat GDT, then far-returns here with CS=0x08 (D=1, L=0).
;  Paging is still on for the first instructions, so 0x8100 and 0x100000 must
;  be identity mapped; they are.
; ---------------------------------------------------------------------------
BITS 32
ORG 0x8100

tramp32:
    cli
    mov eax, cr0
    and eax, 0x7FFFFFFF          ; CR0.PG = 0
    mov cr0, eax
    mov eax, cr4
    and eax, 0xFFFFFF5F          ; PAE=0, PGE=0 (32-bit page directory mode)
    mov cr4, eax
    mov ecx, 0xC0000080          ; EFER
    rdmsr
    btr eax, 8                   ; LME = 0 -> real 32-bit protected mode
    wrmsr
    mov ax, 0x10                 ; flat 32-bit data selector
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x620000
    jmp 0x08:0x100000             ; kernel entry (bootinfo at 0x5000)
