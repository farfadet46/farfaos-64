; =============================================================================
; user_core_switch.asm -- into and out of ring 3 on a CPU other than the boot
; CPU (user_cores.c)
; =============================================================================

section .text
bits 64

%define PCPU_SYSCALL_RSP0      24       ; struct per_cpu_data, as in syscall_entry.asm
%define PCPU_USER_RSP_SCRATCH  32
%define USER_DATA_RPL3         0x1B
%define USER_CODE_RPL3         0x23

extern g_mds_verw_active
extern g_mds_verw_sel
extern user_core_syscall

; void user_core_enter(const struct interrupt_frame *frame, uint64_t *idle_rsp)
; Interrupts off. Returns when user_core_leave() is called with *idle_rsp.
global user_core_enter
user_core_enter:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rsi], rsp
    mov rsp, rdi                        ; from here on as at the end of ISR_STUB_BODY
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16
    cmp byte [rel g_mds_verw_active], 0
    jz .no_verw
    verw word [rel g_mds_verw_sel]
.no_verw:
    swapgs
    iretq

; void user_core_leave(uint64_t idle_rsp)  -- does not return to its caller
global user_core_leave
user_core_leave:
    mov rsp, rdi
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

; A SYSCALL on such a CPU, jumped to by syscall_entry after its swapgs. The
; state is that of the program, with RIP back on the SYSCALL instruction. RCX
; and R11 already hold what SYSCALL leaves there, which it may.
global user_core_syscall_entry
user_core_syscall_entry:
    mov [gs:PCPU_USER_RSP_SCRATCH], rsp
    mov rsp, [gs:PCPU_SYSCALL_RSP0]
    push qword USER_DATA_RPL3
    push qword [gs:PCPU_USER_RSP_SCRATCH]
    push r11
    push qword USER_CODE_RPL3
    push rcx
    sub qword [rsp], 2
    push qword 0                        ; err_code
    push qword 0                        ; int_no, irql: PASSIVE_LEVEL
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    cld
    mov rdi, rsp
    and rsp, ~0xF
    call user_core_syscall              ; does not return
    ud2
