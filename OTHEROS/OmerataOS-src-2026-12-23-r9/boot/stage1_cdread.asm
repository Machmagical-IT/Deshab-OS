BITS 16
ORG 0x7C00
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    mov [drv], dl
    mov si, msg1
    call put

    mov word [dap], 16
    mov word [dap+2], 12
    mov word [dap+4], 0x0000
    mov word [dap+6], 0x0800
    mov dword [dap+8], 0x11111111
    mov dword [dap+12], 0
    mov si, dap
    mov ah, 0x42
    mov dl, [drv]
    int 0x13
    jc .fail

    mov si, msg2
    call put
    jmp 0x0000:0x8000+0x1C
.fail:
    mov si, msg3
    call put
.hang:
    hlt
    jmp .hang
put:
    lodsb
    test al, al
    jz .r
    mov ah, 0x0E
    mov bx, 0x0007
    int 0x10
    jmp put
.r:
    ret
drv db 0
msg1 db 'OMERATA S1', 13, 10, 0
msg2 db 'S1: stage2 loaded, entering', 13, 10, 0
msg3 db 'S1: CD read FAILED', 13, 10, 0
dap  times 16 db 0
times 510-($-$$) db 0
dw 0xAA55
