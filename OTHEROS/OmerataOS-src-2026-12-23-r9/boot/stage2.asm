; ============================================================================
;  OmerataOS - Stage 2 bootloader (loaded by stage1 at 0000:8000)
;  1. enable A20
;  2. load the flat kernel image from LBA 64 (up to 4 MiB) via 0x3000 bounce
;  3. enumerate VBE modes, pick 1024x768x32 (fallback 800x600x32 / any 32bpp LFB)
;  4. fill the boot info block at 0x5000
;  5. load a flat GDT, switch to protected mode, jump to 0x100000
; ============================================================================
BITS 16
ORG 0x8000

KERNEL_LBA      equ 64
CHUNK_SECTORS   equ 16

BOOTINFO        equ 0x5000
VBE_CTRL        equ 0x6000
MODE_LIST       equ 0x6600
VBE_MODEINFO    equ 0x6800

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7000
    sti
    mov [boot_drive], dl

    mov si, msg_stage2
    call print

    call enable_a20
    call load_kernel
    call setup_vbe
    call detect_ram
    call write_bootinfo

    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or  eax, 1
    mov cr0, eax
    jmp 0x08:pm32

; ----------------------------------------------------------------------------
enable_a20:
    in  al, 0x92
    test al, 2
    jnz .done
    or  al, 2
    and al, 0xFE
    out 0x92, al
.done:
    mov si, msg_a20
    call print
    ret

; ----------------------------------------------------------------------------
load_kernel:
    mov si, msg_ker
    call print

    mov ax, [k_sectors]
    mov [k_count], ax
    mov dword [k_lba], KERNEL_LBA
    mov dword [k_dest], 0x100000

load_read_chunk:
    mov ax, [k_count]
    test ax, ax
    jz  load_done
    cmp ax, CHUNK_SECTORS
    jbe load_count_ok
    mov ax, CHUNK_SECTORS
load_count_ok:
    mov [k_chunk], ax

    mov word [dap], 16
    mov [dap+2], ax
    mov word [dap+4], 0
    mov word [dap+6], 0x0300      ; bounce at 0x3000: 16 sectors, below BOOTINFO
    mov eax, [k_lba]
    mov [dap+8], eax
    mov dword [dap+12], 0

    mov cx, 3
load_retry:
    push cx
    mov si, dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    pop cx
    jnc load_read_ok
    xor ah, ah
    mov dl, [boot_drive]
    int 0x13
    loop load_retry
    mov si, msg_ker_err
    call print
load_halt:
    hlt
    jmp load_halt

load_read_ok:
    movzx eax, word [k_chunk]
    shl eax, 9
    mov [copy_len], eax
    jmp copy_high                   ; real -> pm copy -> real, no VGA/ROM crossing
load_after_copy:
    sti
    mov eax, [copy_len]
    add [k_dest], eax
    mov ax, [k_chunk]
    sub [k_count], ax
    movzx eax, ax
    add [k_lba], eax
    jmp load_read_chunk

load_done:
    mov si, msg_ker_ok
    call print
    ret

; Read 16 sectors into 0x3000, then copy to the final physical address with
; 32-bit protected-mode addressing.  This is what lets the kernel cross 1 MiB
; without touching the VGA aperture at 0xA0000 or BIOS ROM at 0xF0000.
copy_high:
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or  eax, 1
    mov cr0, eax
    jmp 0x08:pm_copy32

BITS 32
pm_copy32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov esi, 0x3000
    mov edi, [k_dest]
    mov ecx, [copy_len]
    shr ecx, 2
    cld
    rep movsd
    jmp 0x18:pm16_exit

BITS 16
pm16_exit:
    mov eax, cr0
    and eax, ~1
    mov cr0, eax
    jmp 0x0000:back16

back16:
    mov ax, 0
    mov ds, ax
    mov es, ax
    mov ss, ax
    jmp 0x0000:load_after_copy

; ----------------------------------------------------------------------------
; setup_vbe - find a 32bpp linear-framebuffer mode and activate it
; ----------------------------------------------------------------------------
setup_vbe:
    mov si, msg_vbe
    call print

    mov di, VBE_CTRL
    mov ax, 0x4F00
    int 0x10
    cmp ax, 0x004F
    jne .fail
    cmp dword [VBE_CTRL], 'VESA'
    jne .fail

    ; copy the mode list into our own buffer (BIOS keeps it in low memory)
    push ds
    mov si, [VBE_CTRL+14]               ; offset of mode list (ds still 0)
    mov ax, [VBE_CTRL+16]               ; segment of mode list
    mov ds, ax
    xor ax, ax
    mov es, ax
    mov di, MODE_LIST
    xor cx, cx
.copy:
    lodsw
    stosw
    cmp ax, 0xFFFF
    je .copied
    inc cx
    cmp cx, 200
    jb .copy
.copied:
    mov ax, 0xFFFF
    stosw
    pop ds
    xor ax, ax
    mov es, ax

    mov word [best_score], 0
    mov word [best_mode], 0xFFFF

    mov si, MODE_LIST
.scan:
    mov cx, [si]
    cmp cx, 0xFFFF
    je .scan_done
    test cx, cx
    jz .next

    mov [cur_mode], cx
    push si
    mov di, VBE_MODEINFO
    mov ax, 0x4F01
    int 0x10
    pop si
    cmp ax, 0x004F
    jne .next

    mov ax, [VBE_MODEINFO]              ; mode attributes
    test ax, 0x0001                     ; supported by hardware
    jz  .next
    test ax, 0x0080                     ; linear framebuffer available
    jz  .next
    cmp byte [VBE_MODEINFO+25], 32      ; bits per pixel
    jne .next
    cmp byte [VBE_MODEINFO+27], 6       ; memory model: direct colour
    jne .next

    mov ax, [VBE_MODEINFO+18]           ; XResolution
    mov bx, [VBE_MODEINFO+20]           ; YResolution
    mov dx, 100
    cmp ax, 1024
    jne .try800
    cmp bx, 768
    jne .try800
    mov dx, 1000
    jmp .score
.try800:
    cmp ax, 800
    jne .score
    cmp bx, 600
    jne .score
    mov dx, 700
.score:
    cmp dx, [best_score]
    jbe .next
    mov [best_score], dx
    mov cx, [cur_mode]
    mov [best_mode], cx
.next:
    add si, 2
    jmp .scan

.scan_done:
    mov ax, [best_mode]
    cmp ax, 0xFFFF
    je .fail

    mov bx, ax
    or  bx, 0x4000                      ; request the linear framebuffer
    mov ax, 0x4F02
    int 0x10
    cmp ax, 0x004F
    jne .fail

    ; re-read mode info for the real pitch / physical base
    mov ax, 0x4F01
    mov cx, [best_mode]
    mov di, VBE_MODEINFO
    int 0x10
    mov si, msg_vbe_ok
    call print
    ret
.fail:
    mov si, msg_vbe_err
    call print
.hang:
    hlt
    jmp .hang


; ----------------------------------------------------------------------------
; ----------------------------------------------------------------------------
; detect_ram - INT 15h/E801 gives KB below 16 MiB and 64 KiB blocks above.
; ----------------------------------------------------------------------------
detect_ram:
    pushad
    push ds
    push es
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov dword [ram_bytes], 0
    xor ebx, ebx
    mov di, 0x7000
.loop:
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    jc .done
    cmp eax, 0x534D4150
    jne .done
    cmp dword [di + 16], 1          ; usable RAM
    jne .next
    cmp dword [di + 12], 0          ; ignore regions above 4 GiB
    jne .next
    mov eax, [di + 8]               ; length low dword
    add [ram_bytes], eax
    jnc .next
    mov dword [ram_bytes], 0x80000000
.next:
    add di, 24
    cmp di, 0x7300
    jae .done
    test ebx, ebx
    jnz .loop
.done:
    cmp dword [ram_bytes], 0x00100000
    jbe .fallback
    jmp .store
.fallback:
    mov dword [ram_bytes], 0x08000000
.store:
    pop es
    pop ds
    popad
    ret

write_bootinfo:
    mov dword [BOOTINFO+0], 0x4C4E4F43
    mov eax, [VBE_MODEINFO+40]
    mov [BOOTINFO+4], eax
    movzx eax, word [VBE_MODEINFO+50]
    mov [BOOTINFO+8], eax
    movzx eax, word [VBE_MODEINFO+18]
    mov [BOOTINFO+12], eax
    movzx eax, word [VBE_MODEINFO+20]
    mov [BOOTINFO+16], eax
    movzx eax, byte [VBE_MODEINFO+25]
    mov [BOOTINFO+20], eax
    movzx eax, byte [boot_drive]
    mov [BOOTINFO+24], eax
    movzx eax, word [best_mode]
    mov [BOOTINFO+28], eax
    mov eax, [k_sectors]
    mov [BOOTINFO+32], eax
    mov dword [BOOTINFO+36], 0
    mov dword [BOOTINFO+40], 0
    mov dword [BOOTINFO+44], 0
    mov dword [BOOTINFO+48], 0
    mov dword [BOOTINFO+52], 0
    mov dword [BOOTINFO+56], 0
    mov dword [BOOTINFO+60], 0
    mov eax, [ram_bytes]
    mov [BOOTINFO+64], eax
    ret

; ----------------------------------------------------------------------------
print:
    pusha
    mov ah, 0x0E
    mov bx, 0x0007
.next:
    lodsb
    test al, al
    jz .done
    int 0x10
    jmp .next
.done:
    popa
    ret

ram_bytes:    dd 0
boot_drive:   db 0
k_sectors:    dd 0x4B534543     ; patched by build.sh to ceil(kernel/512), max 8192
k_count:      dw 0
k_lba:        dd 0
k_seg:        dw 0
k_dest:       dd 0
copy_len:     dd 0
k_chunk:      dw 0
best_mode:    dw 0xFFFF
best_score:   dw 0
cur_mode:     dw 0

msg_stage2:   db "OmerataOS: stage2 running (real mode)", 13, 10, 0
msg_a20:      db "  [1/4] A20 gate enabled", 13, 10, 0
msg_ker:      db "  [2/4] loading kernel from LBA 64...", 13, 10, 0
msg_ker_ok:   db "  [2/4] kernel image in place at 0x100000", 13, 10, 0
msg_ker_err:  db "  [2/4] FATAL: kernel read failed", 13, 10, 0
msg_vbe:      db "  [3/4] probing VBE modes...", 13, 10, 0
msg_vbe_ok:   db "  [3/4] linear framebuffer mode set", 13, 10, 0
msg_vbe_err:  db "  [3/4] FATAL: no suitable VBE mode", 13, 10, 0

align 4
dap:
    db 0x10, 0
    dw 0
    dw 0
    dw 0
    dd 0
    dd 0

align 8
gdt_start:
    dq 0x0000000000000000
    dq 0x00CF9A000000FFFF          ; 08: 32-bit code
    dq 0x00CF92000000FFFF          ; 10: 32-bit data
    dq 0x00009A000000FFFF          ; 18: 16-bit code for the real-mode return
gdt_end:
gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start

BITS 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7000
    mov ebp, 0
    call detect_longmode
    jmp .legacy                  ; force 32-bit protected mode (no LM IDT path)
    call build_paging
    lgdt [gdt64_desc]
    lgdt [gdt64_desc]
    mov eax, cr4
    or  eax, (1 << 5)              ; PAE
    mov cr4, eax
    mov eax, 0x100000               ; PML4
    mov cr3, eax
    mov ecx, 0xC0000080            ; EFER
    rdmsr
    or  eax, (1 << 8)              ; LME
    wrmsr
    mov eax, cr0
    or  eax, 0x80000001            ; PG | PE
    mov cr0, eax
    jmp 0x18:long_entry
.legacy:
    jmp 0x08:0x100000

; identity-map the first 4 GiB with 1 GiB pages (PML4 + PDPT at 0x100000)
build_paging:
    pushad
    mov edi, 0x100000
    xor eax, eax
    mov ecx, 2048
    rep stosd
    mov dword [0x100000], 0x101003
    mov dword [0x101000], 0x00000083
    mov dword [0x101004], 0x00000000
    mov dword [0x101008], 0x40000083
    mov dword [0x10100C], 0x00000000
    mov dword [0x101010], 0x80000083
    mov dword [0x101014], 0x00000000
    mov dword [0x101018], 0xC0000083
    mov dword [0x10101C], 0x00000000
    popad
    ret

detect_longmode:
    pushad
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000001
    jb  .no
    mov eax, 0x80000001
    cpuid
    test edx, (1 << 29)            ; LM
    jz  .no
    mov byte [long_ok], 1
    ; LM is merely *available* here: we always take .legacy below, so report
    ; 32-bit protected mode. Claiming LM made the kernel install 64-bit gates
    ; and then decode IRQ0 as vector 16 (qemu-system-x86_64 only).
    mov dword [BOOTINFO+36], 0
    popad
    ret
.no:
    mov byte [long_ok], 0
    mov dword [BOOTINFO+36], 0
    popad
    ret

long_ok: db 0

align 8
gdt64_start:
    dq 0x0000000000000000
    dq 0x00CF9A000000FFFF          ; 08: 32-bit compat code
    dq 0x00CF92000000FFFF          ; 10: 32-bit compat data
    dq 0x00AF9A000000FFFF          ; 18: 64-bit code
    dq 0x00CF92000000FFFF          ; 20: 64-bit data
gdt64_end:
gdt64_desc:
    dw gdt64_end - gdt64_start - 1
    dd gdt64_start

BITS 64
long_entry:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov rsp, 0x620000
    push qword 0x10                ; SS (compat data)
    push qword 0x620000            ; RSP
    push qword 0x2                 ; RFLAGS
    push qword 0x08                ; CS (compat code)
    push qword 0x100000             ; kernel entry
    iretq


; ---- long-mode IRQ entry stubs (fixed at 0x9000, 16 bytes each) ----
; vector -> [0x4F00], then a 64-bit frame is converted to a compat frame
; and control returns to the 32-bit kernel bridge whose address is in [0x4F04].
times 0x1000-($-$$) db 0
BITS 64
%assign v 32
%rep 17
    mov dword [0x4F00], v
    jmp near isr64_common
    align 16, db 0x90
%assign v v+1
%endrep

isr64_common:
    cli
    mov [rel 0x4F10], rax
    mov [rel 0x4F18], rcx
    mov [rel 0x4F20], rdx
    mov [rel 0x4F28], rsi
    mov [rel 0x4F30], rdi

    ; A 64-bit interrupt frame is pushed even when the interrupted code is
    ; in 32-bit compatibility mode: RIP, CS, RFLAGS, RSP, SS (8 bytes each).
    mov rax, [rsp]
    mov [rel 0x4F48], rax         ; RIP
    mov rax, [rsp+8]
    mov [rel 0x4F50], rax         ; CS
    mov rax, [rsp+16]
    mov [rel 0x4F40], rax         ; original RFLAGS for final iretd
    and eax, 0xFFFFFDFF
    mov [rel 0x4F60], rax         ; bridge RFLAGS, IF clear
    mov rax, [rsp+24]
    mov [rel 0x4F38], rax         ; original RSP
    mov rax, [rsp+32]
    mov [rel 0x4F58], rax         ; original SS

    mov rsp, [rel 0x4F38]
    mov rax, [rel 0x4F58]
    mov [rel 0x4F68], rax
    mov rax, [rel 0x4F38]
    mov [rel 0x4F70], rax
    mov rax, [rel 0x4F60]
    mov [rel 0x4F78], rax
    push qword [rel 0x4F68]       ; SS
    push qword [rel 0x4F70]       ; RSP
    push qword [rel 0x4F78]       ; RFLAGS (IF clear)
    push qword 0x08               ; compat CS
    mov rax, [rel 0x4F04]
    push rax                      ; bridge RIP
    mov rax, [rel 0x4F10]
    mov rcx, [rel 0x4F18]
    mov rdx, [rel 0x4F20]
    mov rsi, [rel 0x4F28]
    mov rdi, [rel 0x4F30]
    iretq

