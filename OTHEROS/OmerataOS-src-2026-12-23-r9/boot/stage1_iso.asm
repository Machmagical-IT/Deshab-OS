BITS 16
ORG 0x7C00
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    ; copy stage2 (0x7E00, up to 6 KiB) to its canonical 0x8000 home
    mov si, 0x7E00 + 0x17FF
    mov di, 0x8000 + 0x17FF
    mov cx, 0x1800
    std
    rep movsb
    cld
    jmp 0x0000:0x8000+0x1C
times 510-($-$$) db 0
dw 0xAA55
