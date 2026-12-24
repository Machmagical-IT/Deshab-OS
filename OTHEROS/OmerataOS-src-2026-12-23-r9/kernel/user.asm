; ----------------------------------------------------------------------------
;  OmerataOS - ring 3 entry / exit and the int 0x80 gate
;  The kernel calls user_enter(fn, nargs, a1..a4).  It builds a cdecl frame on
;  the user stack, irets to the app, and the app returns into the shared exit
;  stub which raises SYS_USER_RET.  That turns into a jump back to user_resume
;  with the kernel esp restored, so a ring-3 call looks synchronous to the
;  window manager.  A cpu fault inside ring 3 uses the same unwind path.
; ----------------------------------------------------------------------------
BITS 32

SHARED_BASE   equ 0x03000000
SH_EXIT       equ SHARED_BASE + 0x2220
USER_STK_TOP  equ 0x02F00000
USER_CS       equ 0x1B
USER_DS       equ 0x23
KERN_DS       equ 0x10
SYS_USER_RET  equ 99

section .data
global g_user_unwind_esp
global user_k_esp
global user_ret_val
g_user_unwind_esp: dd 0
user_k_esp:        dd 0
user_ret_val:      dd 0

section .bss
user_fn:  resd 1

section .text
extern syscall_dispatch

; int user_enter(uint32_t fn, int nargs, uint32_t a1, uint32_t a2,
;                uint32_t a3, uint32_t a4)
global user_enter
user_enter:
    push ebp
    push ebx
    push esi
    push edi

    mov eax, [esp+20]          ; fn
    mov edx, [esp+24]          ; nargs
    mov ebx, [esp+28]          ; a1
    mov esi, [esp+32]          ; a2
    mov edi, [esp+36]          ; a3
    mov ebp, [esp+40]          ; a4
    mov [user_fn], eax
    mov [user_ret_val], eax

    mov [user_k_esp], esp      ; where user_resume will pick the kernel up
    mov esp, USER_STK_TOP

    ; cdecl: push the arguments right to left
    cmp edx, 4
    jb .n3
    push ebp
    dec edx
.n3:
    cmp edx, 3
    jb .n2
    push edi
    dec edx
.n2:
    cmp edx, 2
    jb .n1
    push esi
    dec edx
.n1:
    cmp edx, 1
    jb .n0
    push ebx
.n0:
    push dword SH_EXIT         ; return address inside the shared page
    mov edx, esp               ; user esp after the frame is built

    push dword USER_DS         ; SS
    push edx                   ; ESP
    push dword 0x202           ; EFLAGS, IF set
    push dword USER_CS         ; CS
    push dword [user_fn]       ; EIP

    mov ax, USER_DS
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    iret

global user_resume
user_resume:
    mov ax, KERN_DS
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov eax, [user_ret_val]
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret

; int 0x80 trap gate (DPL 3).  Arguments: eax=call, ebx,ecx,edx,esi,edi,ebp.
global syscall_stub
syscall_stub:
    cld
    push ebp
    push edi
    push esi
    push edx
    push ecx
    push ebx
    push eax
    call syscall_dispatch
    add esp, 28
    mov [user_ret_val], eax
    mov eax, [g_user_unwind_esp]
    test eax, eax
    jz .back
    mov dword [g_user_unwind_esp], 0
    mov esp, eax
    jmp user_resume
.back:
    mov eax, [user_ret_val]     ; normal int 0x80 must return the syscall result
    iretd
