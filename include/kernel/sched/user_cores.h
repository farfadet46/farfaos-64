/* ============================================================================
 * user_cores.h -- programs on the other CPUs
 *
 * The kernel runs on the boot CPU alone, and all its code may count on that.
 * The other CPUs run what needs no kernel: the user-mode code of programs, and
 * jobs that only compute (cores_run).
 *
 * A thread interrupted in ring 3 can be given to an idle CPU. It runs there
 * until it needs the kernel: a system call, a page fault, any trap. Its state
 * is then put back where the scheduler keeps it, with the instruction still to
 * be executed, and it returns to the boot CPU's run queue, where executing it
 * again enters the kernel the usual way. Nothing else of the kernel ever sees
 * a trap from another CPU.
 *
 * While away, thread->core is the CPU's number, its state is THREAD_RUNNING
 * and it is in no run queue. Only the boot CPU changes any of that.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/idt.h"

struct task;
struct thread;

/* ---- Boot CPU ---- */

/* Allocate the stacks and start giving threads away. Returns the CPUs. */
uint32_t user_cores_start(void);
void user_cores_pause(int paused);      /* no new thread leaves */

/* An idle CPU for this thread, whose saved state is `frame`; 0 for none. */
uint32_t user_core_for(const struct task *t, const struct thread *thr, const struct interrupt_frame *frame);
/* The thread's registers, FPU state and GS base are saved, and it is in no run
 * queue: let the CPU have it. */
void user_core_give(uint32_t cpu, struct task *t, struct thread *thr, struct interrupt_frame *frame);
/* From every tick: take back who returned, give away who waits. */
void user_cores_tick(void);

/* Bring a thread, every thread of an address space, or everyone back; when it
 * returns they are in the run queue (or nowhere, if they may not run). Not to
 * be called with a run queue's lock held. */
void user_core_recall(struct thread *thr);
void user_cores_recall_root(uintptr_t root);
void user_cores_recall_all(void);
/* The same, without waiting: something is pending for this thread. */
void user_core_poke(const struct thread *thr);

/* ---- The other CPUs ---- */

/* From the idle loop. 1 when it did something. */
int  user_core_serve(void);
/* From the interrupt path, for ring 3 only. The first gives the thread back
 * when the vector is the kernel's business, and then does not return; the
 * second when the boot CPU asked for it. */
void user_core_trap(struct interrupt_frame *frame);
void user_core_after_interrupt(struct interrupt_frame *frame);

/* ---- Computing on every CPU ---- */

/* fn(ctx, i) for every i in [0, n), on the caller's CPU and the idle ones, in
 * any order; returns when all are done. fn may touch memory and nothing else:
 * no lock, no allocation, no log, no wait. */
void cores_run(void (*fn)(void *ctx, uint32_t i), void *ctx, uint32_t n);
/* How many CPUs cores_run() may use, this one included. */
uint32_t cores_count(void);

struct user_cores_stats { uint32_t cores, away; uint64_t given, returned, recalled, jobs; };
void user_cores_get_stats(struct user_cores_stats *out);
