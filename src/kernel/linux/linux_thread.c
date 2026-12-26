/* ============================================================================
 * linux_thread.c -- threads of a Linux program: clone, futex, exit
 *
 * A thread made by clone(CLONE_VM | CLONE_THREAD ...) is a FarfaOS thread of
 * the same task, started on the stack and with the FS base the program gave,
 * with the registers of the call and RAX 0, as Linux starts it. Its Linux id
 * is the task's pid for the first thread and LINUX_TID_BASE + pid * 1024 +
 * its index for the others.
 *
 * Futexes are those of one process: the waiters are the task's threads,
 * each with its own event, queued under the process's fx_lock with the word
 * they wait on; a wake sets the events of those it takes.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/klog.h"
#include "kernel/mm/vmm.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"
#include "libc/string.h"

#define LINUX_TID_BASE 1000000

#define CLONE_VM_L             0x00000100
#define CLONE_THREAD_L         0x00010000
#define CLONE_SETTLS_L         0x00080000
#define CLONE_PARENT_SETTID_L  0x00100000
#define CLONE_CHILD_CLEARTID_L 0x00200000
#define CLONE_CHILD_SETTID_L   0x01000000

#define FUTEX_WAIT_L          0
#define FUTEX_WAKE_L          1
#define FUTEX_REQUEUE_L       3
#define FUTEX_CMP_REQUEUE_L   4
#define FUTEX_WAIT_BITSET_L   9
#define FUTEX_WAKE_BITSET_L   10
#define FUTEX_CLOCK_REALTIME_L 256
#define L_ETIMEDOUT 110
#define L_EINTR     4

static int64_t tid_of(const struct task *t, uint32_t idx)
{
    return idx == 0 ? (int64_t)t->pid : LINUX_TID_BASE + (int64_t)t->pid * 1024 + idx;
}

int64_t lx_gettid(void)
{
    struct thread *thr = thread_current();
    return tid_of(task_current(), thr ? thr->id : 0);
}

void lx_threads_init(struct linux_proc *lp)
{
    lp->fx_lock = (spinlock_t)SPINLOCK_INIT;
    for (int i = 0; i < LINUX_THR_MAX; i++)
        event_init(&lp->thr[i].fx_ev, "linux_futex", EVENT_AUTO_RESET, 0);
}

int64_t lx_set_tid_address(struct linux_proc *lp, uint64_t ctid)
{
    struct thread *thr = thread_current();
    if (lp && thr && thr->id < LINUX_THR_MAX) lp->thr[thr->id].ctid = ctid;
    return lx_gettid();
}

/* ---- futex ---------------------------------------------------------------- */

static int64_t futex_wake(struct linux_proc *lp, uint64_t uaddr, uint64_t n, uint32_t bits)
{
    struct task *t = task_current();
    uint64_t f;
    int64_t woke = 0;

    spin_lock_irqsave(&lp->fx_lock, &f);
    for (uint32_t i = 0; i < t->num_threads && i < LINUX_THR_MAX && (uint64_t)woke < n; i++) {
        struct linux_thr *w = &lp->thr[i];
        if (!w->fx_wait || w->fx_key != uaddr || !(w->fx_bits & bits)) continue;
        w->fx_wait = 0;
        event_set(&w->fx_ev);
        woke++;
    }
    spin_unlock_irqrestore(&lp->fx_lock, f);
    return woke;
}

/* Move up to n waiters of uaddr to uaddr2 (they wait there from now on). */
static int64_t futex_requeue(struct linux_proc *lp, uint64_t uaddr, uint64_t wake, uint64_t n,
                             uint64_t uaddr2, int check, uint32_t want)
{
    struct task *t = task_current();
    uint64_t f;
    int64_t woke = 0, moved = 0;
    uint32_t cur;

    if (check && lx_prefault(uaddr, 4, 0)) return -L_EFAULT;
    spin_lock_irqsave(&lp->fx_lock, &f);
    if (check) {
        if (lx_peek_user(&cur, uaddr, 4) != 0) { spin_unlock_irqrestore(&lp->fx_lock, f); return -L_EFAULT; }
        if (cur != want) { spin_unlock_irqrestore(&lp->fx_lock, f); return -L_EAGAIN; }
    }
    for (uint32_t i = 0; i < t->num_threads && i < LINUX_THR_MAX; i++) {
        struct linux_thr *w = &lp->thr[i];
        if (!w->fx_wait || w->fx_key != uaddr) continue;
        if ((uint64_t)woke < wake) {
            w->fx_wait = 0;
            event_set(&w->fx_ev);
            woke++;
        } else if ((uint64_t)moved < n) {
            w->fx_key = uaddr2;
            moved++;
        }
    }
    spin_unlock_irqrestore(&lp->fx_lock, f);
    return woke + moved;
}

/* How long to wait, in ms (0xFFFFFFFF: for ever). abs: the time is a date on
 * CLOCK_MONOTONIC, or CLOCK_REALTIME with `realtime`. */
static int64_t wait_ms(uint64_t uts, int abs, int realtime, uint32_t *ms)
{
    uint64_t v[2], ns;
    if (!uts) { *ms = 0xFFFFFFFFu; return 0; }
    if (lx_get_user(v, uts, 16) != 0) return -L_EFAULT;
    if (v[1] >= NSEC_PER_SEC) return -L_EINVAL;
    ns = v[0] * NSEC_PER_SEC + v[1];
    if (abs) {
        uint64_t now = realtime ? lx_realtime_ns() : uptime_ns();
        ns = ns > now ? ns - now : 0;
    }
    ns = (ns + 999999u) / 1000000u;
    *ms = ns >= 0xFFFFFFFEu ? 0xFFFFFFFEu : (uint32_t)ns;
    return 0;
}

static int64_t futex_wait(struct linux_proc *lp, uint64_t uaddr, uint32_t val, uint32_t ms, uint32_t bits)
{
    struct thread *thr = thread_current();
    struct linux_thr *me;
    uint64_t f;
    uint32_t cur;
    int timed_out;

    if (!thr || thr->id > LINUX_THR_MAX - 1) return -L_EINVAL;
    me = &lp->thr[thr->id];
    if (lx_prefault(uaddr, 4, 0)) return -L_EFAULT;      /* not under the spinlock */
    spin_lock_irqsave(&lp->fx_lock, &f);
    if (lx_peek_user(&cur, uaddr, 4) != 0) { spin_unlock_irqrestore(&lp->fx_lock, f); return -L_EFAULT; }
    if (cur != val) { spin_unlock_irqrestore(&lp->fx_lock, f); return -L_EAGAIN; }
    (void)event_try_consume(&me->fx_ev);              /* a wake for an earlier wait that timed out */
    me->fx_key = uaddr;
    me->fx_bits = bits;
    me->fx_wait = 1;
    spin_unlock_irqrestore(&lp->fx_lock, f);

    {
        uint64_t end = ms == 0xFFFFFFFFu ? ~0ull : uptime_ns() + (uint64_t)ms * 1000000ull;
        if (!lx_signal_waiting(lp)) {
            if (ms == 0xFFFFFFFFu) event_wait(&me->fx_ev);
            else if (ms) (void)event_wait_timeout(&me->fx_ev, ms);
        }
        spin_lock_irqsave(&lp->fx_lock, &f);
        timed_out = me->fx_wait && uptime_ns() >= end;
        int woken = !me->fx_wait;
        me->fx_wait = 0;
        spin_unlock_irqrestore(&lp->fx_lock, f);
        if (!woken && lx_signal_waiting(lp)) return -L_EINTR;
        /* woken by a signal for another thread: a spurious wake-up, which
         * futex allows (the caller looks at the word again) */
        return timed_out ? -L_ETIMEDOUT : 0;
    }
}

int64_t lx_futex(struct linux_proc *lp, uint64_t uaddr, uint64_t op, uint64_t val, uint64_t timeout,
                 uint64_t uaddr2, uint64_t val3)
{
    uint32_t cmd = (uint32_t)op & 0x7F, ms;
    int64_t r;

    if (!lp) return -L_ENOSYS;
    if (uaddr & 3) return -L_EINVAL;
    switch (cmd) {
    case FUTEX_WAIT_L:
        if ((r = wait_ms(timeout, 0, 0, &ms)) != 0) return r;
        return futex_wait(lp, uaddr, (uint32_t)val, ms, 0xFFFFFFFFu);
    case FUTEX_WAIT_BITSET_L:
        if (!(uint32_t)val3) return -L_EINVAL;
        if ((r = wait_ms(timeout, 1, (op & FUTEX_CLOCK_REALTIME_L) != 0, &ms)) != 0) return r;
        return futex_wait(lp, uaddr, (uint32_t)val, ms, (uint32_t)val3);
    case FUTEX_WAKE_L:
        return futex_wake(lp, uaddr, val, 0xFFFFFFFFu);
    case FUTEX_WAKE_BITSET_L:
        if (!(uint32_t)val3) return -L_EINVAL;
        return futex_wake(lp, uaddr, val, (uint32_t)val3);
    case FUTEX_REQUEUE_L:
        return futex_requeue(lp, uaddr, val, timeout, uaddr2, 0, 0);
    case FUTEX_CMP_REQUEUE_L:
        return futex_requeue(lp, uaddr, val, timeout, uaddr2, 1, (uint32_t)val3);
    default:
        klog(LOG_WARN, "linux", "futex : op\xc3\xa9ration %u non prise en charge", (uint64_t)cmd);
        return -L_ENOSYS;
    }
}

/* ---- clone and exit ------------------------------------------------------- */

int64_t lx_clone(struct linux_regs *r)
{
    struct linux_proc *lp = linux_proc_current();
    struct task *t = task_current();
    uint64_t flags = r->rdi, sp = r->rsi, ptid = r->rdx, ctid = r->r10, tls = r->r8;
    uint64_t frame[22];
    int tid;

    if (!lp) return -L_ENOMEM;
    if ((flags & (CLONE_VM_L | CLONE_THREAD_L)) != (CLONE_VM_L | CLONE_THREAD_L)) {
        klog(LOG_WARN, "linux", "clone 0x%x : seuls les threads sont pris en charge pour l'instant", flags);
        return -L_ENOSYS;
    }
    if (!sp || (flags & CLONE_SETTLS_L && tls >= L_USER_TOP)) return -L_EINVAL;

    memset(frame, 0, sizeof frame);
    frame[0] = r->r15; frame[1] = r->r14; frame[2] = r->r13; frame[3] = r->r12;
    frame[4] = r->r11; frame[5] = r->r10; frame[6] = r->r9;  frame[7] = r->r8;
    frame[8] = r->rbp; frame[9] = r->rdi; frame[10] = r->rsi; frame[11] = r->rdx;
    frame[12] = r->rcx; frame[13] = r->rbx; frame[14] = 0;      /* the child sees 0 */
    frame[17] = r->rcx;                                         /* after the SYSCALL */
    frame[19] = r->r11;
    frame[20] = sp;

    tid = uthread_create_linux(frame, (flags & CLONE_SETTLS_L) ? tls : thread_current()->fs_base);
    if (tid <= 0) return -L_EAGAIN;
    if (tid < LINUX_THR_MAX) {
        lp->thr[tid].ctid = (flags & CLONE_CHILD_CLEARTID_L) ? ctid : 0;
        lp->thr[tid].fx_wait = 0;
    }
    {
        int32_t lt = (int32_t)tid_of(t, (uint32_t)tid);
        if (flags & CLONE_PARENT_SETTID_L) (void)lx_put_user(ptid, &lt, 4);
        if (flags & CLONE_CHILD_SETTID_L) (void)lx_put_user(ctid, &lt, 4);
        uthread_start_linux((uint32_t)tid);
        return lt;
    }
}

void lx_exit_thread(struct linux_proc *lp, int32_t code)
{
    struct thread *thr = thread_current();
    if (!thr || thr->id == 0) task_exit(code);
    if (lp && thr->id < LINUX_THR_MAX && lp->thr[thr->id].ctid) {
        uint32_t z = 0;
        uint64_t a = lp->thr[thr->id].ctid;
        lp->thr[thr->id].ctid = 0;
        if (lx_put_user(a, &z, 4) == 0) (void)futex_wake(lp, a, 1, 0xFFFFFFFFu);
    }
    thread_exit(code);
}
