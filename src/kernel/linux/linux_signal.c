/* ============================================================================
 * linux_signal.c -- signals of a Linux program
 *
 * The handlers (rt_sigaction), each thread's mask, and the signals waiting,
 * for the process (kill) or a thread (tgkill). A signal is taken on the way
 * back from a system call, as Linux does: the registers of the program go in
 * a frame on its stack (struct rt_sigframe: the restorer's address, the
 * ucontext, the siginfo), the handler runs, and its return through
 * sa_restorer calls rt_sigreturn, which puts them back. The FPU state is not
 * saved in the frame (fpstate is NULL). A signal sent to a waiting thread ends
 * its wait with EINTR.
 *
 * Without a handler a signal ends the process (status 128 + its number),
 * except those Linux ignores by default.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/klog.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

#define SIGKILL_L 9
#define SIGSTOP_L 19
#define SA_RESTORER_L  0x04000000ull
#define SA_NODEFER_L   0x40000000ull
#define SA_RESETHAND_L 0x80000000ull
#define FRAME_SIZE 440u                 /* pretcode 8 + ucontext 304 + siginfo 128 */
#define UC_OFF     8u
#define MC_OFF     (UC_OFF + 40u)
#define MASK_OFF   (UC_OFF + 296u)
#define INFO_OFF   (UC_OFF + 304u)
#define L_ESRCH    3
#define LINUX_TID_BASE 1000000

#define BIT(s) (1ull << ((s) - 1))
#define UNBLOCKABLE (BIT(SIGKILL_L) | BIT(SIGSTOP_L))

int lx_thread_index(void)
{
    struct thread *thr = thread_current();
    return thr && thr->id < LINUX_THR_MAX ? (int)thr->id : 0;
}

static int ignored_by_default(int sig)
{
    return sig == 17 || sig == 18 || sig == 23 || sig == 28 ||       /* CHLD CONT URG WINCH */
           (sig >= 19 && sig <= 22);                                 /* STOP and its kin: no stopping here */
}

int lx_signal_waiting(struct linux_proc *lp)
{
    struct linux_thr *me;
    if (!lp) return 0;
    me = &lp->thr[lx_thread_index()];
    return ((me->sigpend | lp->sigpend) & ~(me->sigmask & ~UNBLOCKABLE)) != 0;
}

int64_t lx_sigaction(struct linux_proc *lp, uint64_t sig, uint64_t act, uint64_t oact, uint64_t size)
{
    struct linux_sigact a;
    if (!lp) return -L_ENOMEM;
    if (sig < 1 || sig > 64 || size != 8) return -L_EINVAL;
    if (oact && lx_put_user(oact, &lp->sig[sig], sizeof a)) return -L_EFAULT;
    if (act) {
        if (sig == SIGKILL_L || sig == SIGSTOP_L) return -L_EINVAL;
        if (lx_get_user(&a, act, sizeof a)) return -L_EFAULT;
        a.mask &= ~UNBLOCKABLE;
        lp->sig[sig] = a;
        if (a.handler == 1) {                                      /* SIG_IGN drops what waits */
            lp->sigpend &= ~BIT(sig);
            for (int i = 0; i < LINUX_THR_MAX; i++) lp->thr[i].sigpend &= ~BIT(sig);
        }
    }
    return 0;
}

int64_t lx_sigprocmask(struct linux_proc *lp, uint64_t how, uint64_t set, uint64_t oset, uint64_t size)
{
    struct linux_thr *me;
    uint64_t v;
    if (!lp) return -L_ENOMEM;
    if (size != 8) return -L_EINVAL;
    me = &lp->thr[lx_thread_index()];
    if (oset && lx_put_user(oset, &me->sigmask, 8)) return -L_EFAULT;
    if (!set) return 0;
    if (lx_get_user(&v, set, 8)) return -L_EFAULT;
    switch (how) {
    case 0: me->sigmask |= v; break;                               /* SIG_BLOCK */
    case 1: me->sigmask &= ~v; break;                              /* SIG_UNBLOCK */
    case 2: me->sigmask = v; break;                                /* SIG_SETMASK */
    default: return -L_EINVAL;
    }
    me->sigmask &= ~UNBLOCKABLE;
    return 0;
}

int64_t lx_sigpending(struct linux_proc *lp, uint64_t set, uint64_t size)
{
    struct linux_thr *me;
    uint64_t v;
    if (!lp) return -L_ENOMEM;
    if (size != 8) return -L_EINVAL;
    me = &lp->thr[lx_thread_index()];
    v = (me->sigpend | lp->sigpend) & me->sigmask;
    return lx_put_user(set, &v, 8) ? -L_EFAULT : 0;
}

/* Wake every waiting thread of the process: the one the signal is for ends
 * its wait, the others see nothing for them and wait again. */
static void wake_all(struct linux_proc *lp)
{
    uint64_t f;
    lx_io_notify(lp);
    spin_lock_irqsave(&lp->fx_lock, &f);
    for (int i = 0; i < LINUX_THR_MAX; i++)
        if (lp->thr[i].fx_wait) event_set(&lp->thr[i].fx_ev);
    spin_unlock_irqrestore(&lp->fx_lock, f);
}

static void post(struct linux_proc *lp, int idx, uint64_t sig)
{
    if (lp->sig[sig].handler == 1) return;                         /* ignored */
    if (lp->sig[sig].handler == 0 && ignored_by_default((int)sig)) return;
    if (idx < 0) lp->sigpend |= BIT(sig);
    else lp->thr[idx].sigpend |= BIT(sig);
    wake_all(lp);
}

int64_t lx_kill(struct linux_proc *lp, int64_t pid, uint64_t sig)
{
    struct task *self = task_current();
    if (sig > 64) return -L_EINVAL;
    if (pid == 0 || pid == -1 || pid == (int64_t)self->pid || pid == -(int64_t)self->pid) {
        if (sig && lp) post(lp, -1, sig);
        return 0;
    }
    if (pid < 0) pid = -pid;
    {
        struct task *t = task_get_by_pid((uint32_t)pid);
        if (!t || t->state == TASK_DEAD) return -L_ESRCH;
        if (!sig) return 0;
        if (t->linux_abi && t->linux_proc && sig != SIGKILL_L) {
            post((struct linux_proc *)t->linux_proc, -1, sig);
            return 0;
        }
        if (sig == SIGKILL_L || sig == 15 || sig == 2 || sig == 1) {
            task_terminate_remote(t, 128 + (int32_t)sig);
            return 0;
        }
        return 0;
    }
}

int64_t lx_tgkill(struct linux_proc *lp, int64_t tgid, int64_t tid, uint64_t sig)
{
    struct task *self = task_current();
    int idx;
    if (sig > 64) return -L_EINVAL;
    if (tgid != (int64_t)self->pid && tgid != -1) return lx_kill(lp, tgid, sig);
    if (tid == (int64_t)self->pid) idx = 0;
    else {
        int64_t k = tid - LINUX_TID_BASE - (int64_t)self->pid * 1024;
        if (k <= 0 || k >= LINUX_THR_MAX || (uint32_t)k >= self->num_threads) return -L_ESRCH;
        idx = (int)k;
    }
    if (sig && lp) post(lp, idx, sig);
    return 0;
}

/* ---- taking a signal ------------------------------------------------------ */

static void put64(uint8_t *f, uint32_t off, uint64_t v) { memcpy(f + off, &v, 8); }
static uint64_t get64(const uint8_t *f, uint32_t off) { uint64_t v; memcpy(&v, f + off, 8); return v; }

void lx_signal_deliver(struct linux_proc *lp, struct linux_regs *r)
{
    struct linux_thr *me;
    struct linux_sigact *a;
    uint64_t pend, old;
    uint8_t fr[FRAME_SIZE];
    uint64_t frame;
    int sig, thread_sig = 0;

    if (!lp) return;
    me = &lp->thr[lx_thread_index()];
    for (;;) {
        pend = (me->sigpend | lp->sigpend) & ~(me->sigmask & ~UNBLOCKABLE);
        if (!pend) return;
        sig = __builtin_ctzll(pend) + 1;
        thread_sig = (me->sigpend & BIT(sig)) != 0;
        if (thread_sig) me->sigpend &= ~BIT(sig);
        else lp->sigpend &= ~BIT(sig);
        a = &lp->sig[sig];
        if (sig == SIGKILL_L || a->handler == 0) {
            if (ignored_by_default(sig) && sig != SIGKILL_L) continue;
            klog(LOG_INFO, "linux", "PID %u : signal %u, le programme s'arr\xc3\xaate",
                 (uint64_t)task_current()->pid, (uint64_t)sig);
            task_exit(128 + sig);
        }
        if (a->handler == 1) continue;
        break;
    }

    old = me->susp ? me->susp_old : me->sigmask;          /* sigsuspend: the mask from before it */
    me->susp = 0;
    memset(fr, 0, sizeof fr);
    put64(fr, 0, (a->flags & SA_RESTORER_L) ? a->restorer : 0);
    /* uc_mcontext: r8..r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags */
    put64(fr, MC_OFF + 0,   r->r8);  put64(fr, MC_OFF + 8,   r->r9);
    put64(fr, MC_OFF + 16,  r->r10); put64(fr, MC_OFF + 24,  r->r11);
    put64(fr, MC_OFF + 32,  r->r12); put64(fr, MC_OFF + 40,  r->r13);
    put64(fr, MC_OFF + 48,  r->r14); put64(fr, MC_OFF + 56,  r->r15);
    put64(fr, MC_OFF + 64,  r->rdi); put64(fr, MC_OFF + 72,  r->rsi);
    put64(fr, MC_OFF + 80,  r->rbp); put64(fr, MC_OFF + 88,  r->rbx);
    put64(fr, MC_OFF + 96,  r->rdx); put64(fr, MC_OFF + 104, r->rax);
    put64(fr, MC_OFF + 112, r->rcx); put64(fr, MC_OFF + 120, r->rsp);
    put64(fr, MC_OFF + 128, r->rcx); put64(fr, MC_OFF + 136, r->r11);
    put64(fr, MC_OFF + 144, 0x2Bull << 48 | 0x33ull);        /* cs, gs, fs, ss */
    put64(fr, MC_OFF + 168, old);                            /* oldmask */
    put64(fr, MASK_OFF, old);
    {
        int32_t signo = sig, code = thread_sig ? -6 : 0;   /* SI_TKILL or SI_USER */
        int32_t pid = (int32_t)task_current()->pid;
        memcpy(fr + INFO_OFF, &signo, 4);
        memcpy(fr + INFO_OFF + 8, &code, 4);
        memcpy(fr + INFO_OFF + 16, &pid, 4);
    }
    frame = (((r->rsp - 128) - FRAME_SIZE) & ~15ull) - 8;   /* (frame + 8) % 16 == 0, as after a call */
    if (lx_put_user(frame, fr, sizeof fr)) {
        klog(LOG_WARN, "linux", "PID %u : pas de place pour le signal %u", (uint64_t)task_current()->pid,
             (uint64_t)sig);
        task_exit(128 + 11);
    }
    me->sigmask = (old | a->mask | ((a->flags & SA_NODEFER_L) ? 0 : BIT(sig))) & ~UNBLOCKABLE;
    if (a->flags & SA_RESETHAND_L) a->handler = 0;
    r->rdi = (uint64_t)sig;
    r->rsi = frame + INFO_OFF;
    r->rdx = frame + UC_OFF;
    r->rax = 0;
    r->rsp = frame;
    r->rcx = a->handler;                                    /* SYSRET goes there */
    r->r11 &= ~0x400ull;                                    /* DF clear, as the ABI wants */
}

int64_t lx_sigsuspend(struct linux_proc *lp, uint64_t set, uint64_t size)
{
    struct linux_thr *me;
    uint64_t v;
    if (!lp) return -L_ENOMEM;
    if (size != 8) return -L_EINVAL;
    if (set && lx_get_user(&v, set, 8)) return -L_EFAULT;
    me = &lp->thr[lx_thread_index()];
    me->susp_old = me->sigmask;
    me->susp = 1;
    if (set) me->sigmask = v & ~UNBLOCKABLE;
    while (!lx_signal_waiting(lp))
        (void)lx_poll(lp, 0, 0, 1000);                    /* a wait woken by the signal's post */
    return -L_EINTR_V;
}

int64_t lx_sigreturn(struct linux_proc *lp, struct linux_regs *r)
{
    uint8_t uc[304];
    uint64_t mask;
    if (!lp || lx_get_user(uc, r->rsp, sizeof uc)) {
        klog(LOG_WARN, "linux", "rt_sigreturn : cadre illisible");
        task_exit(128 + 11);
    }
    r->r8 = get64(uc, 40 + 0);   r->r9 = get64(uc, 40 + 8);
    r->r10 = get64(uc, 40 + 16); r->r11 = get64(uc, 40 + 136);       /* SYSRET takes the flags from r11 */
    r->r12 = get64(uc, 40 + 32); r->r13 = get64(uc, 40 + 40);
    r->r14 = get64(uc, 40 + 48); r->r15 = get64(uc, 40 + 56);
    r->rdi = get64(uc, 40 + 64); r->rsi = get64(uc, 40 + 72);
    r->rbp = get64(uc, 40 + 80); r->rbx = get64(uc, 40 + 88);
    r->rdx = get64(uc, 40 + 96); r->rax = get64(uc, 40 + 104);
    r->rsp = get64(uc, 40 + 120);
    r->rcx = get64(uc, 40 + 128);                                    /* rip: SYSRET goes there */
    mask = get64(uc, 296);
    lp->thr[lx_thread_index()].sigmask = mask & ~UNBLOCKABLE;
    return (int64_t)r->rax;
}
