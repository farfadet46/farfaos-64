; ============================================================================
; linux_entry.asm -- SYSCALL from a Linux program (include/kernel/linux/linux.h)
;
; Jumped to by syscall_entry, after its swapgs and on the boot CPU, while
; g_linux_abi_active is set. Linux keeps every register but RCX and R11, so
; all of them are saved in a struct linux_regs and given back from it; RAX
; receives what linux_syscall() returns.
; ============================================================================

section .text
bits 64

%define PCPU_SYSCALL_RSP0      24
%define PCPU_USER_RSP_SCRATCH  32

global linux_syscall_entry
extern linux_syscall
extern syscall_bad_return_rip
extern g_mds_verw_active
extern g_mds_verw_sel

linux_syscall_entry:
    mov [gs:PCPU_USER_RSP_SCRATCH], rsp
    mov rsp, [gs:PCPU_SYSCALL_RSP0]
    ; struct linux_regs, last field first: 16 pushes keep RSP 16-aligned.
    push qword [gs:PCPU_USER_RSP_SCRATCH]
    push rcx
    push r11
    push rbp
    push rbx
    push rdi
    push rsi
    push rdx
    push r10
    push r8
    push r9
    push r12
    push r13
    push r14
    push r15
    push rax
    cld
    sti
    mov rdi, rsp
    call linux_syscall
    cli

    mov rdi, [rsp+0x70]                 ; user RIP must be a lower-half address
    mov rsi, rdi
    shr rsi, 47
    jnz .bad_rip

    add rsp, 8                          ; RAX is the result
    pop r15
    pop r14
    pop r13
    pop r12
    pop r9
    pop r8
    pop r10
    pop rdx
    pop rsi
    pop rdi
    pop rbx
    pop rbp
    pop r11
    and r11, ~0x27000                   ; no VM/NT/IOPL
    or  r11, 0x202
    pop rcx
    pop rsp

    cmp byte [rel g_mds_verw_active], 0
    jz .no_verw
    verw word [rel g_mds_verw_sel]
.no_verw:
    swapgs
    o64 sysret

.bad_rip:
    call syscall_bad_return_rip
.halt:
    cli
    hlt
    jmp .halt
