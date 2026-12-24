; ============================================================================
;  OmerataOS - Stage 1 bootloader (MBR, 512 bytes at LBA 0)
;  Validates the disk, loads Stage 2 (16 KB from LBA 1) to 0000:8000,
;  passes the boot drive in DL and jumps to it.
; ============================================================================
BITS 16
ORG 0x7C00

STAGE2_LBA      equ 1
STAGE2_SECTORS  equ 32
STAGE2_SEG      equ 0x0800   ; DAP segment: 0x0800 -> physical 0x8000
STAGE2_OFF      equ 0x8000   ; jump offset into that segment

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti

    mov [boot_drive], dl

    mov si, msg_stage1
    call print

    xor ah, ah
    mov dl, [boot_drive]
    int 0x13
    jc  disk_error

    mov word [dap], 16
    mov word [dap+2], STAGE2_SECTORS
    mov word [dap+4], 0x0000
    mov word [dap+6], STAGE2_SEG
    mov dword [dap+8], STAGE2_LBA
    mov dword [dap+12], 0

    mov si, dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc  disk_error

    mov si, msg_ok
    call print

    mov dl, [boot_drive]
    jmp 0x0000:STAGE2_OFF

disk_error:
    mov si, msg_err
    call print
.hang:
    hlt
    jmp .hang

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
msg_stage1: db "OmerataOS: stage1 loaded", 13, 10, 0
msg_ok:     db "OmerataOS: stage2 -> 0000:8000", 13, 10, 0
msg_err:    db "OmerataOS: disk read error!", 13, 10, 0

align 4
dap:
    db 0x10, 0
    dw 0
    dw 0
    dw 0
    dd 0
    dd 0

; --- MBR partition table ---------------------------------------------------
; Entry 1 is the Omerata ext4 data partition, entry 2 is the EFI System
; Partition at the end of the disk.  The BIOS path never looks at this table
; (it reads kernel/ext4 by absolute LBA), but UEFI firmware uses entry 2 to
; locate \EFI\BOOT\BOOTX64.EFI on the very same image.
DATA_LBA        equ 8256
DATA_SECTORS    equ 90048
ESP_LBA         equ 98304
ESP_SECTORS     equ 32768

times 446-($-$$) db 0
    db 0x00                     ; not marked bootable: BIOS boots LBA 0 code
    db 0xFE, 0xFF, 0xFF         ; CHS start (cosmetic, LBA is authoritative)
    db 0x83                     ; Linux / Omerata data partition
    db 0xFE, 0xFF, 0xFF         ; CHS end
    dd DATA_LBA
    dd DATA_SECTORS

    db 0x00
    db 0xFE, 0xFF, 0xFF
    db 0xEF                     ; EFI System Partition
    db 0xFE, 0xFF, 0xFF
    dd ESP_LBA
    dd ESP_SECTORS
times 510-($-$$) db 0
dw 0xAA55
