; ---------------------------------------------------------------------------
;  OmerataOS UEFI loader (x86-64 PE32+, EFI application)
;
;  Responsibilities:
;    * find GOP and take its current mode (any width/height works; the kernel
;      scales the 1024x768 wallpaper itself)
;    * ExitBootServices with a valid memory-map key
;    * copy the BIOS-identical kernel image, embedded in this PE, to 0x100000
;    * write the same bootinfo block the BIOS stage2 writes, at 0x5000
;    * build a 4-level identity map for 0..4 GiB and a flat 32-bit GDT
;    * far-return into 32-bit compatibility mode, then the trampoline drops
;      paging/LME and jumps to the kernel
;
;  Everything is position independent: only RIP-relative references and
;  absolute physical constants (0x10000/0x5000/...) are used, so the PE needs
;  no base relocations beyond an empty .reloc block.
; ---------------------------------------------------------------------------
BITS 64
default rel
org 0x1000

%define BOOTINFO     0x5000
%define KERNEL_DEST  0x100000
%define GDT_PTR      0x6F00
%define GDT_BASE     0x6F10
%define TRAMP_DEST   0x8100
%define PML4_ADDR    0x680000
%define PDPT_ADDR    0x681000
%define PD_ADDR      0x682000

; --------------------------------------------------------------- entry point
global uefi_entry
uefi_entry:
    and rsp, -16
    mov [rel image_handle], rcx
    mov [rel sys_table], rdx
    call serial_init
    lea rsi, [rel msg_hello]
    call serial_puts

    mov rax, [rel sys_table]
    test rax, rax
    jz fatal
    mov rax, [rax + 0x60]              ; BootServices
    mov [rel bs], rax
    test rax, rax
    jz fatal

    ; LocateProtocol(&gop_guid, NULL, &gop_iface)
    sub rsp, 0x30
    lea rcx, [rel gop_guid]
    xor edx, edx
    lea r8, [rel gop_iface]
    mov r11, [rel bs]
    call qword [r11 + 0x140]
    add rsp, 0x30
    test rax, rax
    jnz .no_gop
    mov rax, [rel gop_iface]
    test rax, rax
    jz .no_gop
    lea rsi, [rel msg_gop]
    call serial_puts

    mov [rel gop_iface], rax
    mov rcx, [rax + 0x18]              ; GOP->Mode
    mov [rel mode_ptr], rcx
    mov rax, [rcx + 0x18]              ; FrameBufferBase
    mov [rel fb_base], rax
    mov rdx, [rcx + 0x08]              ; Mode->Info
    mov eax, [rdx + 0x04]
    mov [rel g_w], eax
    mov eax, [rdx + 0x08]
    mov [rel g_h], eax
    mov eax, [rdx + 0x20]              ; PixelsPerScanLine
    shl eax, 2
    mov [rel g_pitch], eax
    mov rsi, [rel fb_base]
    call serial_hex64
    lea rsi, [rel msg_sep]
    call serial_puts
    mov esi, [rel g_w]
    call serial_hex64
    lea rsi, [rel msg_x]
    call serial_puts
    mov esi, [rel g_h]
    call serial_hex64
    lea rsi, [rel msg_crlf]
    call serial_puts

    ; --------------------------------------------------------- ExitBootServices
    mov dword [rel map_tries], 4
.map_retry:
    mov dword [rel map_size], 8192
    sub rsp, 0x30
    lea rcx, [rel map_size]
    lea rdx, [rel map_buf]
    lea r8, [rel map_key]
    lea r9, [rel map_desc_size]
    lea rax, [rel map_desc_ver]
    mov [rsp + 0x20], rax
    mov r11, [rel bs]
    call qword [r11 + 0x38]            ; GetMemoryMap
    add rsp, 0x30
    sub rsp, 0x30
    mov rcx, [rel image_handle]
    mov rdx, [rel map_key]
    mov r11, [rel bs]
    call qword [r11 + 0xE8]            ; ExitBootServices
    add rsp, 0x30
    test rax, rax
    jz .exited
    dec dword [rel map_tries]
    jnz .map_retry
    jmp fatal
.exited:
    lea rsi, [rel msg_ebs]
    call serial_puts

    ; ---------------------------------------------------------- kernel + bootinfo
    lea rsi, [rel kernel_blob]
    mov rdi, KERNEL_DEST
    mov rcx, kernel_bytes
    cld
    rep movsb

    xor eax, eax
    mov rdi, BOOTINFO
    mov ecx, 8
    rep stosq
    mov dword [BOOTINFO + 0], 0x4C4E4F43      ; 'CONL'
    mov eax, [rel fb_base]
    mov [BOOTINFO + 4], eax
    mov eax, [rel g_pitch]
    mov [BOOTINFO + 8], eax
    mov eax, [rel g_w]
    mov [BOOTINFO + 12], eax
    mov eax, [rel g_h]
    mov [BOOTINFO + 16], eax
    mov dword [BOOTINFO + 20], 32
    mov dword [BOOTINFO + 24], 0x80
    mov dword [BOOTINFO + 28], 0
    mov rax, kernel_bytes
    add rax, 511
    shr rax, 9
    mov [BOOTINFO + 32], eax
    mov dword [BOOTINFO + 36], 0              ; flags: 32-bit PM, no ISO
    mov dword [BOOTINFO + 40], 0
    mov dword [BOOTINFO + 44], 0
    mov dword [BOOTINFO + 48], 0
    mov eax, kernel_bytes
    mov [BOOTINFO + 52], eax
    mov dword [BOOTINFO + 56], 0

    ; ---------------------------------------------------- identity page tables
    mov rdi, PML4_ADDR
    xor eax, eax
    mov ecx, 6 * 512
    rep stosq
    mov rax, PDPT_ADDR | 3
    mov [PML4_ADDR], rax
    mov rdi, PDPT_ADDR
    mov rax, PD_ADDR | 3
    mov ecx, 4
.pdp:
    mov [rdi], rax
    add rax, 0x1000
    add rdi, 8
    loop .pdp
    mov rdi, PD_ADDR
    mov r9, 0
    mov r10d, 4
.pd:
    mov ecx, 512
    mov rax, r9
.pde:
    mov rdx, rax
    or rdx, 0x83
    mov [rdi], rdx
    add rax, 0x200000
    add rdi, 8
    loop .pde
    add r9, 0x40000000
    dec r10d
    jnz .pd
    mov rax, PML4_ADDR
    mov cr3, rax

    ; ------------------------------------------------------------------- GDT
    mov rdi, GDT_BASE
    mov qword [rdi], 0                  ; null descriptor
    mov rax, 0x00CF9A000000FFFF         ; 32-bit code, base 0, 4 GiB -> 0x08
    mov [rdi + 8], rax
    mov rax, 0x00CF92000000FFFF         ; 32-bit data -> 0x10
    mov [rdi + 16], rax
    mov rdi, GDT_PTR
    mov word [rdi], 0x17
    mov qword [rdi + 2], GDT_BASE

    lea rsi, [rel tramp_blob]
    mov rdi, TRAMP_DEST
    mov rcx, tramp_bytes
    rep movsb

    lea rsi, [rel msg_pm]
    call serial_puts
    mov rax, GDT_PTR
    lgdt [rax]
    mov rsp, 0x620000
    push qword 0x08
    mov rax, TRAMP_DEST
    push rax
    retfq

.no_gop:
    lea rsi, [rel msg_nogop]
    call serial_puts
fatal:
    cli
.hang:
    hlt
    jmp .hang

; ------------------------------------------------------------------- serial
serial_init:
    mov dx, 0x3FB
    mov al, 0x80
    out dx, al
    mov dx, 0x3F8
    mov al, 1
    out dx, al
    mov dx, 0x3F9
    xor al, al
    out dx, al
    mov dx, 0x3FB
    mov al, 3
    out dx, al
    mov dx, 0x3FA
    mov al, 0xC7
    out dx, al
    mov dx, 0x3FC
    mov al, 0x0B
    out dx, al
    ret

serial_putc:
    push rax
    push rdx
    mov ah, al
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jz .wait
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop rdx
    pop rax
    ret

serial_puts:
    push rax
    push rsi
.next:
    lodsb
    test al, al
    jz .done
    call serial_putc
    jmp .next
.done:
    pop rsi
    pop rax
    ret

; print ESI as 8 hex digits
serial_hex64:
    push rax
    push rcx
    push rdx
    push rsi
    mov ecx, 8
.loop:
    rol esi, 4
    mov eax, esi
    and al, 0x0F
    cmp al, 10
    jb .dig
    add al, 'a' - 10
    jmp .out
.dig:
    add al, '0'
.out:
    mov ah, al
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jz .wait
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    loop .loop
    pop rsi
    pop rdx
    pop rcx
    pop rax
    ret

; -------------------------------------------------------------------- data
align 8
image_handle: dq 0
sys_table:    dq 0
bs:           dq 0
gop_iface:    dq 0
mode_ptr:     dq 0
fb_base:      dq 0
g_w:          dd 0
g_h:          dd 0
g_pitch:      dd 0
max_mode:     dd 0
cur_mode:     dd 0
minfo_size:   dd 0
minfo:        times 64 db 0
map_size:     dd 0
map_tries:    dd 0
map_key:      dq 0
map_desc_size: dd 0
map_desc_ver:  dd 0
align 16
map_buf:      times 8192 db 0

gop_guid:
    dd 0x9042a9de
    dw 0x23dc, 0x4a38
    db 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a

msg_hello: db "UEFI: Omerata loader", 13, 10, 0
msg_gop:   db "UEFI: gop fb=", 0
msg_sep:   db " mode=", 0
msg_x:     db "x", 0
msg_crlf:  db 13, 10, 0
msg_ebs:   db "UEFI: boot services exited", 13, 10, 0
msg_pm:    db "UEFI: entering 32-bit protected mode", 13, 10, 0
msg_nogop: db "UEFI: no GOP", 13, 10, 0

align 16
tramp_blob:
    incbin "build/uefi_tramp.bin"
tramp_blob_end:
tramp_bytes equ tramp_blob_end - tramp_blob

align 16
kernel_blob:
    incbin "build/kernel.bin"
kernel_blob_end:
kernel_bytes equ kernel_blob_end - kernel_blob
