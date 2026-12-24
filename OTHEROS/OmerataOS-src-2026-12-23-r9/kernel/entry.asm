BITS 32
section .entry
global _start
extern kmain
extern __bss_start
extern __bss_end

_start:
    cld
    mov esp, 0x00620000        ; BSP stack, below virtio arenas and the 0x700000 heap
    mov ebp, 0
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb
    push dword 0x5000
    call kmain
.hang:
    cli
    hlt
    jmp .hang
