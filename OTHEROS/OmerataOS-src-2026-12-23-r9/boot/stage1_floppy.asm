BITS 16
ORG 0x7C00
STAGE2_SEG equ 0x0800

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    mov [boot_drive], dl
    mov si, msg1
    call print

    xor ah, ah
    mov dl, [boot_drive]
    int 0x13

    mov ax, STAGE2_SEG
    mov es, ax
    xor bx, bx
    mov ch, 0
    mov cl, 2
    mov dh, 0
    mov dl, [boot_drive]
    mov ax, 0x0211          ; read 17 sectors (track0 sectors 2..18)
    int 0x13
    jc err

    mov ax, STAGE2_SEG
    mov es, ax
    mov bx, 17*512
    mov ch, 1
    mov cl, 1
    mov dh, 0
    mov dl, [boot_drive]
    mov ax, 0x020F          ; read 15 sectors (track1 sectors 1..15)
    int 0x13
    jc err

    mov si, msg2
    call print
    mov dl, [boot_drive]
    jmp 0x0000:0x8000

err:
    mov si, msgE
    call print
.h: hlt
    jmp .h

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

boot_drive: db 0
msg1: db "OmerataOS: floppy stage1", 13, 10, 0
msg2: db "OmerataOS: stage2 -> 0000:8000", 13, 10, 0
msgE: db "OmerataOS: floppy read error!", 13, 10, 0
times 510-($-$$) db 0
dw 0xAA55
