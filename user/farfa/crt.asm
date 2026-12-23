; crt.asm -- libfarfa: where a FarfaOS application starts, and where each of
; its threads starts (16-byte aligned, as the C code built with SSE expects).

section .text
global _start
global farfa_thread_tramp
extern farfa_crt_main
extern farfa_thread_body

_start:
    xor rbp, rbp
    mov rdi, [rsp]          ; argc
    lea rsi, [rsp + 8]      ; argv
    and rsp, -16
    call farfa_crt_main     ; does not return
.hang:
    pause
    jmp .hang

; rdi = the thread's start block (farfa_thread_body frees it)
farfa_thread_tramp:
    xor rbp, rbp
    and rsp, -16
    call farfa_thread_body  ; does not return
.hang2:
    pause
    jmp .hang2
