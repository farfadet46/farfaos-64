/* ============================================================================
 * sys.c -- libfarfa: the calls into the kernel, and nothing else. Built with
 * the program headers (user/include); the rest of libfarfa sees only the
 * plain functions declared in farfa_sys.h.
 * ============================================================================ */

#include "ntsys.h"
#include "../../include/kernel/nt/service_numbers.h"
#include "include/farfa_sys.h"

long fs_call(unsigned op, unsigned long a1, unsigned long a2, unsigned long a3,
             unsigned long a4, unsigned long a5)
{
    return (int)nt_syscall(SSDT_NtFarfaUser, (unsigned long long)op, a1, a2, a3, a4, a5);
}

/* Fresh, zeroed, read-write pages anywhere in the private range; 0 on failure. */
void *fs_pages(unsigned long bytes)
{
    unsigned long long base = 0, size = (bytes + 0xFFF) & ~0xFFFULL;
    if ((int)nt_syscall(SSDT_NtAllocateVirtualMemory, -1LL, NT_ARG(&base), 0ULL, NT_ARG(&size),
                        0x3000ULL /* commit, reserve */, 0x04ULL /* read, write */) < 0)
        return 0;
    return (void *)base;
}

void fs_pages_free(void *p)
{
    unsigned long long base = (unsigned long long)p, size = 0;
    (void)nt_syscall(SSDT_NtFreeVirtualMemory, -1LL, NT_ARG(&base), NT_ARG(&size), 0x8000ULL /* release */);
}

/* Give one page of an allocation back (it stays reserved). */
void fs_page_decommit(void *p)
{
    unsigned long long base = (unsigned long long)p, size = 0x1000;
    (void)nt_syscall(SSDT_NtFreeVirtualMemory, -1LL, NT_ARG(&base), NT_ARG(&size), 0x4000ULL /* decommit */);
}

void fs_close(long h)
{
    (void)nt_syscall(SSDT_NtClose, (unsigned long long)h);
}

/* The thread runs on its own: its handle is not kept. */
long fs_thread(void (*entry)(void *), void *arg, unsigned long stack)
{
    long long h = 0;
    long st = (int)nt_syscall(SSDT_NtCreateThreadEx, NT_ARG(&h), 0x1FFFFFULL, 0ULL, -2LL /* CURRENT_PROCESS */,
                              NT_ARG(entry), NT_ARG(arg), 0ULL, 0ULL, (unsigned long long)stack,
                              (unsigned long long)stack, 0ULL);
    if (st < 0) return st;
    if (h) fs_close((long)h);
    return 0;
}

__attribute__((noreturn)) void fs_thread_exit(void)
{
    (void)nt_syscall(SSDT_NtTerminateThread, -3LL /* CURRENT_THREAD */, 0ULL);
    for (;;) __asm__ volatile("pause");
}

__attribute__((noreturn)) void fs_exit(int code)
{
    (void)nt_syscall(SSDT_NtTerminateProcess, -2LL /* CURRENT_PROCESS */, (unsigned long long)(unsigned)code);
    for (;;) __asm__ volatile("pause");
}

void fs_sleep_ms(unsigned ms)
{
    long long interval = -(long long)ms * 10000LL;        /* relative, 100 ns units */
    (void)nt_syscall(SSDT_NtDelayExecution, 0ULL, NT_ARG(&interval));
}

void fs_yield(void)
{
    (void)nt_syscall(SSDT_NtYieldExecution);
}

long fs_event_new(int manual, int initial)
{
    long long h = 0;
    long st = (int)nt_syscall(SSDT_NtCreateEvent, NT_ARG(&h), 0x1F0003ULL, 0ULL,
                              manual ? 0ULL /* notification */ : 1ULL /* synchronization */,
                              (unsigned long long)initial);
    return st < 0 ? st : h;
}

void fs_event_set(long h)
{
    (void)nt_syscall(SSDT_NtSetEvent, (unsigned long long)h, 0ULL);
}

/* 1 signalled, 0 timed out (timeout_ms ~0u: no limit). */
int fs_event_wait(long h, unsigned timeout_ms)
{
    long long t = -(long long)timeout_ms * 10000LL;
    long st = (int)nt_syscall(SSDT_NtWaitForSingleObject, (unsigned long long)h, 0ULL,
                              timeout_ms == ~0u ? 0ULL : NT_ARG(&t));
    return st == 0;
}
