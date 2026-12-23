/* ============================================================================
 * user_cores.c -- programs on the other CPUs (user_cores.h)
 *
 * One struct user_core per CPU. Its state says whose it is:
 *
 *   FREE     the boot CPU's, nobody there
 *   GIVEN    a thread is ready to be taken; either side may take it (CAS)
 *   RUNNING  the CPU's own
 *   BACK     the boot CPU's again, the thread's state is saved
 *
 * The CPU touches only its entry, the thread's saved frame, FPU area and GS
 * base, and never takes a lock, so the boot CPU may wait for it holding any.
 * ============================================================================ */

#include "kernel/sched/user_cores.h"
#include "kernel/cpu_security.h"
#include "kernel/drivers/lapic.h"
#include "kernel/gdt.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/msr.h"
#include "kernel/panic.h"
#include "kernel/sched/dpc.h"
#include "kernel/sched/sched.h"
#include "kernel/sched/task.h"
#include "kernel/smp.h"
#include "kernel/timer.h"
#include "kernel/vectors.h"
#include "libc/string.h"

enum { FREE = 0, GIVEN, RUNNING, BACK };

#define STACK_PAGES   8u
#define TURN_NS       100000000ull      /* a thread's stay when others wait */
#define RFLAGS_TF     0x100ull
/* What a program can tell of CR4: TSD, PCE, OSFXSR, OSXMMEXCPT, UMIP, FSGSBASE,
 * OSXSAVE, PKE. */
#define CR0_PROGRAMS  (1u << 1 | 1u << 2 | 1u << 5 | 1u << 18)       /* MP, EM, NE, AM */
#define CR4_PROGRAMS  (1u << 2 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 11 | 1u << 16 | 1u << 18 | 1u << 22)

struct user_core {
    volatile uint32_t state, recall;
    uint32_t          needs_kernel;     /* why it came back */
    struct task      *task;
    struct thread    *thr;
    struct interrupt_frame *home;       /* where the scheduler keeps its registers */
    uintptr_t         root, last_root;
    uint64_t          idle_rsp, since;
    uint8_t          *stack;            /* NULL: this CPU is not used */
} __attribute__((aligned(64)));

static struct user_core s_core[MAX_CPUS];
static uint32_t s_on;                   /* CPUs in use, a bit each */
static uint32_t s_away;                 /* CPUs that have a thread; the boot CPU's own */
static uint32_t s_paused;
static struct user_cores_stats s_stats;

extern void user_core_enter(const struct interrupt_frame *frame, uint64_t *idle_rsp);
extern void user_core_leave(uint64_t idle_rsp) __attribute__((noreturn));

static uint32_t state_of(const struct user_core *c) { return __atomic_load_n(&c->state, __ATOMIC_ACQUIRE); }

static int state_take(struct user_core *c, uint32_t from, uint32_t to)
{
    return __atomic_compare_exchange_n(&c->state, &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* ---- Boot CPU ----------------------------------------------------------- */

uint32_t user_core_for(const struct task *t, const struct thread *thr, const struct interrupt_frame *f)
{
    if (!s_on || s_paused || (s_on & ~s_away) == 0) return 0;
    if ((f->cs & 3) != 3 || (f->rflags & RFLAGS_TF) || t->pid == 0 || !t->cr3 || !thr->kernel_rsp) return 0;
    if (t->core_hold || t->exec_pending || thr->core || thr->core_wait || thr->suspend_count || thr->root_override ||
        thr->in_system_service || thr->apc_state.user_apc_pending || thr->apc_state.kernel_apc_pending ||
        t->signals.pending)
        return 0;
    return (uint32_t)__builtin_ctz(s_on & ~s_away);
}

void user_core_give(uint32_t cpu, struct task *t, struct thread *thr, struct interrupt_frame *frame)
{
    struct user_core *c = &s_core[cpu];

    c->task = t;
    c->thr = thr;
    c->home = frame;
    c->root = t->cr3;
    c->recall = 0;
    c->needs_kernel = 0;
    c->since = uptime_ns();
    thr->core = cpu;
    thr->state = THREAD_RUNNING;
    s_away |= 1u << cpu;
    s_stats.given++;
    __atomic_store_n(&c->state, GIVEN, __ATOMIC_RELEASE);
    (void)smp_wake_cpu(cpu);
}

/* The thread of a CPU in state BACK is the scheduler's again. */
static void take_back(uint32_t cpu)
{
    struct user_core *c = &s_core[cpu];
    struct thread *thr = c->thr;

    c->thr = NULL;
    c->task = NULL;
    thr->core = 0;
    thr->core_wait = c->needs_kernel;
    s_away &= ~(1u << cpu);
    s_stats.returned++;
    __atomic_store_n(&c->state, FREE, __ATOMIC_RELEASE);
    if (thr->state == THREAD_RUNNING) thr->state = THREAD_READY;
    (void)sched_enqueue_thread(thr);                       /* unless its task may not run */
}

static void take_back_all(void)
{
    for (uint32_t m = s_away; m; m &= m - 1) {
        uint32_t cpu = (uint32_t)__builtin_ctz(m);
        if (state_of(&s_core[cpu]) == BACK) take_back(cpu);
    }
}

/* Interrupts off. */
static void recall_cpu(uint32_t cpu)
{
    struct user_core *c = &s_core[cpu];
    smp_wait_t w;

    s_stats.recalled++;
    if (!state_take(c, GIVEN, BACK)) {                     /* it never left */
        __atomic_store_n(&c->recall, 1u, __ATOMIC_SEQ_CST);
        smp_wait_begin(&w, 2000000u);
        for (uint32_t spins = 0; state_of(c) != BACK; spins++) {
            if (spins % 4096u == 0) (void)smp_wake_cpu(cpu);
            if (smp_wait_over(&w)) {
                klog(LOG_FATAL, "smp", "CPU %u does not give its program back", (uint64_t)cpu);
                break;
            }
            __asm__ volatile("pause");
        }
    }
}

static void recall_where(const struct thread *thr, uintptr_t root)
{
    uint64_t flags;

    if (!s_away || smp_cpu_id() != 0) return;
    flags = local_irq_save();
    for (uint32_t m = s_away; m; m &= m - 1) {
        uint32_t cpu = (uint32_t)__builtin_ctz(m);
        const struct user_core *c = &s_core[cpu];
        if ((thr && c->thr != thr) || (root && c->root != root)) continue;
        if (state_of(c) != BACK) recall_cpu(cpu);
        take_back(cpu);
    }
    local_irq_restore(flags);
}

void user_core_recall(struct thread *thr) { if (thr && thr->core) recall_where(thr, 0); }
void user_cores_recall_root(uintptr_t root) { if (root) recall_where(NULL, root); }
void user_cores_recall_all(void) { recall_where(NULL, 0); }

static void ask_back(uint32_t cpu)
{
    __atomic_store_n(&s_core[cpu].recall, 1u, __ATOMIC_SEQ_CST);
    (void)smp_wake_cpu(cpu);
}

void user_core_poke(const struct thread *thr)
{
    uint32_t cpu = thr ? thr->core : 0;

    if (cpu && cpu < MAX_CPUS) ask_back(cpu);
}

void user_cores_pause(int paused)
{
    s_paused = paused != 0;
    if (paused) user_cores_recall_all();
}

/* The registers of a thread that is not running. */
static struct interrupt_frame *saved_frame(const struct task *t, const struct thread *thr)
{
    return (struct interrupt_frame *)(uintptr_t)(thr->id ? thr->rsp : t->rsp);
}

/* The first thread in the queue that could go, taken out of it when `take`. */
static struct thread *next_waiting(int take)
{
    run_queue_t *rq = sched_rq_dispatch_target();
    struct thread *found = NULL;
    uint64_t flags;
    uint32_t looked = 0;

    spin_lock_irqsave(&rq->lock, &flags);
    for (uint64_t bm = rq->bitmap; bm && !found; bm &= bm - 1) {
        struct thread *thr = rq->queues[__builtin_ctzll(bm)].head;
        for (; thr && looked < 64; thr = thr->rq_next, looked++) {
            struct task *t = task_get_by_pid(thr->parent_task);
            struct interrupt_frame *f = t ? saved_frame(t, thr) : NULL;
            if (!f || thr->id == SCHED_IDLE_TID || thr->state != THREAD_READY) continue;
            if (take ? user_core_for(t, thr, f) == 0 : (f->cs & 3) != 3 || t->pid == 0) continue;
            found = thr;
            break;
        }
    }
    spin_unlock_irqrestore(&rq->lock, flags);
    if (found && take && !sched_dequeue_if_queued(found)) return NULL;
    return found;
}

void user_cores_tick(void)
{
    uint32_t hz = system_get_freq();

    if (!s_on) return;
    for (uint32_t m = s_away; m; m &= m - 1) {
        uint32_t cpu = (uint32_t)__builtin_ctz(m);
        struct user_core *c = &s_core[cpu];
        uint32_t st = state_of(c);
        if (st == BACK) { take_back(cpu); continue; }
        if (st == GIVEN) (void)smp_wake_cpu(cpu);          /* the first call came too early */
        if (hz) __atomic_fetch_add(&c->task->user_time_ns, NSEC_PER_SEC / hz, __ATOMIC_RELAXED);
        if (c->task->signals.pending) ask_back(cpu);
    }
    while (s_on & ~s_away) {
        struct thread *thr = next_waiting(1);
        struct task *t = thr ? task_get_by_pid(thr->parent_task) : NULL;
        if (!thr) break;
        user_core_give((uint32_t)__builtin_ctz(s_on & ~s_away), t, thr, saved_frame(t, thr));
    }
    /* More programs than CPUs: whoever has stayed the longest makes room. */
    if (!(s_on & ~s_away) && !s_paused && next_waiting(0)) {
        uint32_t oldest = 0;
        for (uint32_t m = s_away; m; m &= m - 1) {
            uint32_t cpu = (uint32_t)__builtin_ctz(m);
            if (!oldest || s_core[cpu].since < s_core[oldest].since) oldest = cpu;
        }
        if (oldest && uptime_ns() - s_core[oldest].since > TURN_NS) ask_back(oldest);
    }
}

/* A CPU gave its program back. When this one was halting, the program can go
 * on at once instead of at the next tick. */
static uint64_t back_ipi(struct interrupt_frame *frame)
{
    lapic_eoi();
    if (smp_cpu_id() != 0) return (uint64_t)frame;
    take_back_all();
    return sched_after_wake(frame);
}

uint32_t user_cores_start(void)
{
    uint32_t n = 0;

    if (s_on || smp_cpu_count() < 2) return 0;
    idt_register_handler(VECTOR_IPI_RESCHEDULE, back_ipi);
    for (uint32_t cpu = 1; cpu < MAX_CPUS && cpu < 32; cpu++) {
        const struct per_cpu_data *me = smp_get_cpu(0), *it = smp_get_cpu(cpu);
        uint8_t *stack;
        if (!smp_cpu_is_online(cpu) || !it) continue;
        /* A program must find the same machine wherever it goes. */
        if (it->xcr0_at_boot != me->xcr0_at_boot || ((it->cr4_at_boot ^ me->cr4_at_boot) & CR4_PROGRAMS) ||
            ((it->cr0_at_boot ^ me->cr0_at_boot) & CR0_PROGRAMS) || !it->syscall_fast_ok) {
            klog(LOG_WARN, "smp", "CPU %u differs from the first one (CR0 0x%x/0x%x, CR4 0x%x/0x%x, XCR0 0x%x/0x%x): "
                 "not used", (uint64_t)cpu, it->cr0_at_boot, me->cr0_at_boot, it->cr4_at_boot, me->cr4_at_boot, it->xcr0_at_boot, me->xcr0_at_boot);
            continue;
        }
        stack = (uint8_t *)pmm_alloc_run(STACK_PAGES);
        if (!stack) break;
        __atomic_store_n(&s_core[cpu].stack, stack, __ATOMIC_RELEASE);
        s_on |= 1u << cpu;
        n++;
    }
    s_stats.cores = n;
    klog(LOG_INFO, "smp", "Programs run on %u more CPU(s)", (uint64_t)n);
    return n;
}

void user_cores_get_stats(struct user_cores_stats *out)
{
    *out = s_stats;
    out->away = (uint32_t)__builtin_popcount(s_away);
}

/* ---- The other CPUs ----------------------------------------------------- */

static void run_thread(struct user_core *c)
{
    struct per_cpu_data *me = smp_this_cpu();
    uint64_t top = (uint64_t)(uintptr_t)c->stack + STACK_PAGES * 4096u;
    struct interrupt_frame *f = (struct interrupt_frame *)(uintptr_t)(top - sizeof *f);

    /* Every entry from ring 3 starts at the top of this stack, over the frame
     * that iretq is done with by then. */
    *f = *c->home;
    tss_set_kernel_stack(top);
    me->syscall_rsp0 = top;
    if (c->root != c->last_root) cpu_issue_ibpb();         /* another program was here */
    c->last_root = c->root;
    __asm__ volatile("mov %0, %%cr3" :: "r"(c->root) : "memory");
    msr_write(MSR_IA32_KERNEL_GS_BASE, c->thr->kernel_gs_base);
    thread_fpu_load(c->thr);
    user_core_enter(f, &c->idle_rsp);
}

static void __attribute__((noreturn)) give_back(struct interrupt_frame *f, uint32_t needs_kernel)
{
    struct per_cpu_data *me = smp_this_cpu();
    struct user_core *c = &s_core[me->cpu_id];

    f->irql = PASSIVE_LEVEL;
    f->err_code = 0;
    thread_fpu_save(c->thr);
    __asm__ volatile("clts");                              /* the jobs of cores_run may use it */
    c->thr->kernel_gs_base = msr_read(MSR_IA32_KERNEL_GS_BASE);
    *c->home = *f;
    c->needs_kernel = needs_kernel;
    __asm__ volatile("mov %0, %%cr3" :: "r"(vmm_get_kernel_cr3()) : "memory");
    __atomic_store_n(&c->state, BACK, __ATOMIC_RELEASE);
    if (!c->recall) {
        const struct per_cpu_data *boot = smp_get_cpu(0);
        for (int i = 0; i < 10000 && !lapic_send_ipi_nowait((uint8_t)boot->lapic_id, VECTOR_IPI_RESCHEDULE); i++)
            __asm__ volatile("pause");                     /* the tick finds it too */
    }
    user_core_leave(c->idle_rsp);
}

void user_core_trap(struct interrupt_frame *f)
{
    switch (f->int_no & 0xFFu) {
    case VECTOR_NMI: case VECTOR_DOUBLE_FAULT: case VECTOR_MACHINE_CHECK:
        return;                                            /* the machine's, not the program's */
    case VECTOR_LINUX_SYSCALL: case VECTOR_NT_SYSCALL: case VECTOR_YIELD: case VECTOR_FASTFAIL:
        f->rip -= 2;                                       /* INT n is two bytes */
        break;
    case 3:
        f->rip -= 1;
        break;
    default:
        if ((f->int_no & 0xFFu) >= 32) return;             /* an interrupt */
        break;                                             /* a fault: RIP is on the instruction */
    }
    give_back(f, 1);
}

void user_core_after_interrupt(struct interrupt_frame *f)
{
    if (__atomic_load_n(&s_core[smp_cpu_id()].recall, __ATOMIC_ACQUIRE) || dpc_current_cpu_has_pending())
        give_back(f, 0);
}

void user_core_syscall(struct interrupt_frame *f) { give_back(f, 1); }

/* ---- Computing on every CPU --------------------------------------------- */

static struct {
    void (*fn)(void *ctx, uint32_t i);
    void *ctx;
    uint32_t n;
    volatile uint32_t next, open, inside, busy;
} s_job __attribute__((aligned(64)));

static void job_work(void)
{
    uint32_t i;

    while ((i = __atomic_fetch_add(&s_job.next, 1u, __ATOMIC_ACQ_REL)) < s_job.n) s_job.fn(s_job.ctx, i);
}

static int job_help(void)
{
    if (!__atomic_load_n(&s_job.open, __ATOMIC_ACQUIRE)) return 0;
    __atomic_fetch_add(&s_job.inside, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_job.open, __ATOMIC_SEQ_CST)) job_work();
    __atomic_fetch_sub(&s_job.inside, 1u, __ATOMIC_SEQ_CST);
    return 1;
}

uint32_t cores_count(void)
{
    return 1u + (uint32_t)__builtin_popcount(s_on & ~s_away);
}

void cores_run(void (*fn)(void *ctx, uint32_t i), void *ctx, uint32_t n)
{
    uint32_t idle = s_on & ~s_away;

    if (n < 2 || !idle || smp_cpu_id() != 0 || __atomic_exchange_n(&s_job.busy, 1u, __ATOMIC_ACQ_REL)) {
        for (uint32_t i = 0; i < n; i++) fn(ctx, i);
        return;
    }
    s_job.fn = fn;
    s_job.ctx = ctx;
    s_job.n = n;
    s_job.next = 0;
    __atomic_store_n(&s_job.open, 1u, __ATOMIC_SEQ_CST);
    for (uint32_t m = idle, k = 1; m && k < n; m &= m - 1, k++) (void)smp_wake_cpu((uint32_t)__builtin_ctz(m));
    job_work();
    __atomic_store_n(&s_job.open, 0u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_job.inside, __ATOMIC_SEQ_CST)) __asm__ volatile("pause");
    s_stats.jobs++;
    __atomic_store_n(&s_job.busy, 0u, __ATOMIC_RELEASE);
}

int user_core_serve(void)
{
    struct user_core *c = &s_core[smp_cpu_id()];

    if (!__atomic_load_n(&c->stack, __ATOMIC_ACQUIRE)) return 0;
    if (job_help()) {
        while (__atomic_load_n(&s_job.open, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
        return 1;
    }
    if (state_of(c) != GIVEN) return 0;
    __asm__ volatile("cli");
    if (state_take(c, GIVEN, RUNNING)) run_thread(c);
    __asm__ volatile("sti");
    return 1;
}
