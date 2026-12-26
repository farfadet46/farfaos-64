/* ============================================================================
 * linux.h -- programs built for Linux (src/kernel/linux)
 *
 * A Linux x86-64 program makes its system calls with the Linux numbers and
 * registers: RAX the number, RDI RSI RDX R10 R8 R9 the arguments, RAX the
 * result (-errno on failure), and every register but RCX and R11 kept. Such a
 * task is marked at exec; while it runs, SYSCALL goes to linux_syscall()
 * instead of the native dispatcher. Its threads also own the FS base, which
 * glibc points at its thread block (arch_prctl).
 *
 * System calls run on the boot CPU only (user_cores.h), so the flag that
 * steers SYSCALL is one byte, set at each switch on that CPU.
 * ============================================================================ */

#ifndef KERNEL_LINUX_LINUX_H
#define KERNEL_LINUX_LINUX_H

#include "kernel/types.h"

struct task;
struct thread;

/* The registers of the calling program, as linux_entry.asm pushes them. */
struct linux_regs {
    uint64_t rax, r15, r14, r13, r12, r9, r8, r10, rdx, rsi, rdi, rbx, rbp, r11, rcx, rsp;
};

/* 1 while the boot CPU runs a Linux task (read by syscall_entry.asm). */
extern uint8_t g_linux_abi_active;

/* Whether an ELF image is a Linux program: GNU/Linux OS ABI, an interpreter,
 * or the GNU ABI note glibc puts in every program. */
int linux_elf_is_linux(const uint8_t *data, uint64_t size);

/* Exec has loaded `data` into the task: mark it, and set its break after the
 * image. Called for every exec, so a native image clears the mark. */
void linux_exec_prepare(struct task *t, struct thread *thr0, const uint8_t *data, uint64_t size);

/* The scheduler switches from (pt, pthr) to (nt, nthr): keep the FS base of
 * the one, load the other's, and steer SYSCALL. Either may be NULL. */
void linux_abi_switch(struct task *pt, struct thread *pthr, struct task *nt, struct thread *nthr);

/* A Linux image the native ELF loader does not take: PIE, or with an
 * interpreter. exec's ELF format hands those to linux_elf_load (linux_elf.c). */
int      linux_elf_wants(const uint8_t *data, uint64_t size);
int      linux_elf_admit(const uint8_t *data, uint64_t size);
uint64_t linux_elf_load(const uint8_t *data, uint64_t size);

/* Free what a Linux task holds (its descriptors, its state): at reap. */
void linux_task_free(struct task *t);

/* The system call itself: returns the new RAX. */
int64_t linux_syscall(struct linux_regs *r);

#endif /* KERNEL_LINUX_LINUX_H */
