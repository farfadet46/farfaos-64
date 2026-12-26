/* ============================================================================
 * remote_app.c -- the kernel side of the FarfaOS applications that run as
 * programs (see include/desktop/farfa_abi.h).
 *
 * A program's window is an ordinary WM window with an appwin slot whose
 * handlers do not draw: they put what happens to the window in the program's
 * queue, which it reads with FOP_EVENTS. The program draws in its own memory
 * and hands the frame over with FOP_WIN_PRESENT.
 *
 * The window manager is run by the compositor thread alone, so every window
 * operation a program asks for waits in a queue that the compositor serves
 * between two frames (remote_app_service, from appwin_render_all). A frame is
 * copied there too, from the program's pages, with the scheduler held so the
 * address space cannot go away under the copy.
 *
 * A program that ends (or is ended) loses its windows and its files at the
 * next frame: remote_app_task_dead marks it, remote_app_service tidies.
 * ============================================================================ */

#include "desktop/remote_app.h"
#include "desktop/notify.h"
#include "desktop/farfa_abi.h"
#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "desktop/clipboard.h"
#include "desktop/terminal.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/user_cores.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/user_range.h"
#include "kernel/fs/vfs.h"
#include "kernel/nt/ssdt.h"
#include "kernel/env.h"
#include "kernel/nt/pledge.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/cpu_security.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/smp.h"
#include "kernel/time.h"
#include "kernel/timer.h"
#include "kernel/klog.h"
#include "kernel/exec.h"
#include "libc/string.h"

#define RA_PROCS   TASK_MAX
#define RA_EVQ     256
#define RA_FILES   64
#define RA_REQS    64
#define RA_PATH    VFS_MAX_PATH

struct ra_proc {
    int            used;
    volatile int   dead;
    uint32_t       pid;
    uint64_t       born;               /* the task's create_time_ns: pids come back */
    uintptr_t      root;
    spinlock_t     lock;
    struct farfa_event q[RA_EVQ];
    uint32_t       qh, qt;             /* ring: qh read, qt write */
    event_t        ev;                 /* auto-reset: something is in q, or FOP_WAKE */
    struct vfs_node *files[RA_FILES];
    uint32_t       ui_gen;
    volatile int   focus_arg;          /* remote_app_focus_pid: -2 none */
};

struct ra_win {
    int             used;
    int             h;
    uint32_t        gen;
    struct ra_proc *p;
    uint32_t        w, hgt;            /* size last told to the program */
    uint64_t        close_asked_ns;
    int             kind;
};

enum { RQ_FREE = 0, RQ_WAITING, RQ_DONE };

struct ra_req {
    volatile int    state;
    struct ra_proc *p;
    uint32_t        op;
    uint64_t        a[5];
    char            text[64];
    struct farfa_win_create wc;
    int64_t       (*fn)(void *payload);   /* FOP_CALL: kernel work done here */
    uint8_t         payload[REMOTE_CALL_PAYLOAD];
    int64_t         result;
    event_t         done;
};

static struct ra_proc s_procs[RA_PROCS];
static struct ra_win  s_wins[WM_MAX_WINDOWS];
static struct ra_req  s_reqs[RA_REQS];
static DEFINE_SPINLOCK(s_lock);          /* s_procs/s_wins/s_reqs bookkeeping */
static volatile uint32_t s_pending;      /* requests waiting for the compositor */
static volatile uint32_t s_dead_seen;    /* a program ended: tidy at the next frame */
static volatile uint32_t s_ui_gen = 1;
static int s_ready;

/* ------------------------------------------------------------ user memory */

static int user_range_ok(uint64_t p, uint64_t n)
{
    return p && p < MM_USER_END && n <= MM_USER_END - p;
}

/* A NUL-terminated string from the program: 0, or -1 (bad, or too long). */
static int user_str(char *dst, uint64_t src, uint32_t cap)
{
    uint32_t i = 0;
    if (!src || !cap) return -1;
    while (i < cap) {
        uint64_t a = src + i;
        uint32_t chunk = (uint32_t)(VMM_PAGE_SIZE - (a & (VMM_PAGE_SIZE - 1)));
        if (chunk > cap - i) chunk = cap - i;
        if (!user_range_ok(a, chunk) || copy_from_user(dst + i, (const void *)a, chunk) != 0)
            return -1;
        for (uint32_t k = 0; k < chunk; k++)
            if (!dst[i + k]) return 0;
        i += chunk;
    }
    dst[cap - 1] = 0;
    return -1;
}

static int user_get(void *dst, uint64_t src, uint32_t n)
{
    if (!user_range_ok(src, n)) return -1;
    return copy_from_user(dst, (const void *)src, n) == 0 ? 0 : -1;
}

static int user_put(uint64_t dst, const void *src, uint32_t n)
{
    if (!user_range_ok(dst, n)) return -1;
    return copy_to_user((void *)dst, src, n) == 0 ? 0 : -1;
}

/* FOP_NOTIFY (apart: its structure stays off the dispatcher's stack). */
static __attribute__((noinline)) NTSTATUS do_notify(uint64_t from)
{
    static uint64_t last;
    struct farfa_notify n;
    uint64_t now = app_now_ms();
    if (user_get(&n, from, sizeof n) != 0) return -1;
    n.app[sizeof n.app - 1] = n.title[sizeof n.title - 1] = 0;
    n.text[sizeof n.text - 1] = n.open[sizeof n.open - 1] = 0;
    if (!farfa_app_trusted()) {
        struct task *t = task_current();
        if (now - last < 1000) return -1;                   /* one a second, all programs together */
        last = now;
        strlcpy(n.app, t && t->name ? t->name : "Programme", sizeof n.app);
        n.open[0] = 0;
    }
    int act = !n.open[0] ? NACT_NONE : n.folder ? NACT_FOLDER : NACT_OPEN;
    return notify_post(n.icon, n.app, n.title, n.text, act, n.open) ? 0 : -1;
}


/* ---------------------------------------------------------------- programs */

static int proc_alive(const struct ra_proc *p)
{
    struct task *t;
    if (!p->used || p->dead) return 0;
    t = task_get_by_pid(p->pid);
    return t && t->state != TASK_DEAD && t->create_time_ns == p->born;
}

/* The calling program's record, made at its first call. */
static struct ra_proc *proc_self(void)
{
    struct task *t = task_current();
    struct ra_proc *p = NULL, *free_p = NULL;
    uint64_t irq;

    if (!t || !t->peb) return NULL;            /* programs only */
    spin_lock_irqsave(&s_lock, &irq);
    for (int i = 0; i < RA_PROCS; i++) {
        struct ra_proc *q = &s_procs[i];
        if (q->used && !q->dead && q->pid == t->pid && q->born == t->create_time_ns) { p = q; break; }
        if (!q->used && !free_p) free_p = q;
    }
    if (!p && free_p) {
        p = free_p;
        memset(p->q, 0, sizeof p->q);
        p->qh = p->qt = 0;
        for (int k = 0; k < RA_FILES; k++) p->files[k] = NULL;
        p->pid = t->pid;
        p->born = t->create_time_ns;
        p->root = t->cr3;
        p->lock = (spinlock_t)SPINLOCK_INIT;
        p->ui_gen = s_ui_gen;
        p->focus_arg = -2;
        event_init(&p->ev, "farfa-app", EVENT_AUTO_RESET, 0);
        p->dead = 0;
        p->used = 1;
    }
    spin_unlock_irqrestore(&s_lock, irq);
    return p;
}

static void proc_push(struct ra_proc *p, const struct farfa_event *e)
{
    uint64_t irq;
    spin_lock_irqsave(&p->lock, &irq);
    /* A move replaces the move before it, if the program has not read it. */
    if (e->type == FEV_MOUSE && p->qt != p->qh) {
        struct farfa_event *last = &p->q[(p->qt - 1) % RA_EVQ];
        if (last->type == FEV_MOUSE && last->win == e->win && last->a == e->a) {
            *last = *e;
            spin_unlock_irqrestore(&p->lock, irq);
            event_set(&p->ev);
            return;
        }
    }
    if (p->qt - p->qh < RA_EVQ) {
        p->q[p->qt % RA_EVQ] = *e;
        p->qt++;
    }
    spin_unlock_irqrestore(&p->lock, irq);
    event_set(&p->ev);
}

void remote_app_task_dead(struct task *t)
{
    if (!t || !s_ready) return;
    for (int i = 0; i < RA_PROCS; i++) {
        struct ra_proc *p = &s_procs[i];
        if (p->used && p->pid == t->pid && p->born == t->create_time_ns) {
            __atomic_store_n(&p->dead, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s_dead_seen, 1u, __ATOMIC_RELEASE);
            wm_mark_dirty();
        }
    }
}

/* ------------------------------------------------------- window handlers */

static void win_event(struct ra_win *w, uint32_t type, int32_t x, int32_t y, int32_t a)
{
    struct farfa_event e = { .type = type, .win = w->h, .x = x, .y = y, .a = a, .gen = w->gen };
    if (w->p && !w->p->dead) proc_push(w->p, &e);
}

static void rw_paint(int h, void *ctx)
{
    struct ra_win *w = ctx;
    uint32_t cw = wm_get_client_width(h), ch = wm_get_client_height(h);
    (void)h;
    if (cw != w->w || ch != w->hgt) {
        w->w = cw; w->hgt = ch;
        win_event(w, FEV_SIZE, (int32_t)cw, (int32_t)ch, 0);
    }
}

static void rw_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    (void)h;
    win_event(ctx, FEV_MOUSE, cx, cy, buttons);
}

static int rw_raw_key(int h, void *ctx, const struct key_event *ev)
{
    (void)h;
    int32_t a = (int32_t)((uint32_t)ev->scancode | (uint32_t)(uint8_t)ev->ascii << 8 |
                          (uint32_t)(ev->modifiers & 0x3FFF) << 16 | (uint32_t)(ev->pressed ? 1 : 0) << 30 |
                          (uint32_t)(ev->extended ? 1 : 0) << 31);
    win_event(ctx, FEV_KEY, 0, 0, a);
    return 1;
}

static void rw_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    (void)h;
    win_event(ctx, FEV_WHEEL, cx, cy, notches);
}

static void rw_destroyed(int h, void *ctx)
{
    struct ra_win *w = ctx;
    uint64_t irq;
    klog(LOG_DEBUG, "apps", "window %d of pid %u is gone", (int64_t)h, (uint64_t)(w->p ? w->p->pid : 0));
    win_event(w, FEV_DESTROYED, 0, 0, 0);
    spin_lock_irqsave(&s_lock, &irq);
    w->used = 0;
    w->p = NULL;
    spin_unlock_irqrestore(&s_lock, irq);
}

/* The program decides. One that does not answer within three seconds (busy,
 * or stuck) has its window closed at the next click. */
static int rw_close_request(int h, void *ctx)
{
    struct ra_win *w = ctx;
    uint64_t now = uptime_ns();
    (void)h;
    if (!w->p || w->p->dead || !proc_alive(w->p)) return 1;
    if (w->close_asked_ns && now - w->close_asked_ns > 3000000000ull) return 1;
    if (!w->close_asked_ns) w->close_asked_ns = now;
    win_event(w, FEV_CLOSE, 0, 0, 0);
    return 0;
}

static const appwin_ops_t s_remote_ops = {
    .paint = rw_paint,
    .mouse = rw_mouse,
    .wheel = rw_wheel,
    .destroyed = rw_destroyed,
    .close_request = rw_close_request,
    .raw_key = rw_raw_key,
};

static struct ra_win *win_of(struct ra_proc *p, int h)
{
    if (h < 0 || h >= WM_MAX_WINDOWS) return NULL;
    struct ra_win *w = &s_wins[h];
    if (!w->used || w->p != p || w->gen != wm_get_window_generation(h)) return NULL;
    return w;
}

/* -------------------------------------------- requests the compositor runs */

/* Copy a frame from the program's pages into the window. Scheduler held: the
 * program cannot be torn down meanwhile. */
static int64_t do_present(struct ra_proc *p, struct ra_win *w, uint64_t src, uint32_t fw, uint32_t fh)
{
    uint32_t *dst = wm_get_framebuffer(w->h);
    uint32_t cw = wm_get_client_width(w->h), ch = wm_get_client_height(w->h);
    uint64_t bytes = (uint64_t)fw * fh * 4u, done = 0;
    int64_t rc = 0;

    if (!dst || fw != cw || fh != ch) return 1;
    scheduler_disable();
    if (!proc_alive(p)) { scheduler_enable(); return -1; }
    while (done < bytes) {
        uint64_t va = src + done;
        uint64_t pte = vmm_query_pte_raw_in(p->root, va & ~(uint64_t)(VMM_PAGE_SIZE - 1));
        uint64_t n = VMM_PAGE_SIZE - (va & (VMM_PAGE_SIZE - 1));
        if (n > bytes - done) n = bytes - done;
        if (!(pte & VMM_FLAG_PRESENT) || !(pte & VMM_FLAG_USER)) { rc = -1; break; }
        const uint8_t *from = (const uint8_t *)mm_phys_to_hhdm(pte & PTE_ADDR_MASK) + (va & (VMM_PAGE_SIZE - 1));
        memcpy((uint8_t *)dst + done, from, n);
        done += n;
    }
    scheduler_enable();
    wm_mark_dirty();
    return rc;
}

static int64_t run_req(struct ra_req *r)
{
    struct ra_proc *p = r->p;
    if (r->fn) return r->fn(r->payload);
    struct ra_win *w = (r->op == FOP_WIN_CREATE) ? NULL : win_of(p, (int)r->a[0]);

    switch (r->op) {
    case FOP_WIN_CREATE: {
        const struct farfa_win_create *c = &r->wc;
        int h = wm_create_window(c->title, c->x, c->y, c->w, c->h, c->flags);
        if (h < 0) return -1;
        struct ra_win *nw = &s_wins[h];
        memset(nw, 0, sizeof *nw);
        nw->h = h;
        nw->gen = wm_get_window_generation(h);
        nw->p = p;
        nw->used = 1;
        if (appwin_attach(h, &s_remote_ops, nw) != 0) {
            nw->used = 0;
            wm_destroy_window(h);
            return -1;
        }
        klog(LOG_DEBUG, "apps", "window %d for pid %u", (int64_t)h, (uint64_t)p->pid);
        return h;
    }
    case FOP_WIN_DESTROY:
        if (!w) return -1;
        wm_destroy_window(w->h);
        return 0;
    case FOP_WIN_TITLE:
        if (!w) return -1;
        wm_set_title(w->h, r->text);
        return 0;
    case FOP_WIN_FOCUS:
        if (!w) return -1;
        wm_focus_window(w->h);
        wm_raise_window(w->h);
        return 0;
    case FOP_WIN_RESTORE:
        if (!w) return -1;
        wm_restore(w->h);
        return 0;
    case FOP_WIN_KIND:
        if (!w) return -1;
        w->kind = (int)r->a[1];
        appwin_set_kind(w->h, w->kind);
        return 0;
    case FOP_WIN_RESIZE:
        if (!w || r->a[1] < 64 || r->a[2] < 32 || r->a[1] > 8192 || r->a[2] > 8192) return -1;
        wm_resize_window(w->h, (uint32_t)r->a[1], (uint32_t)r->a[2]);
        return 0;
    case FOP_WIN_PRESENT:
        if (!w) return -1;
        w->close_asked_ns = 0;                 /* it answers */
        return do_present(p, w, r->a[1], (uint32_t)r->a[2], (uint32_t)r->a[3]);
    case FOP_WIN_CLOSE:
    case FOP_WIN_SWITCH: {
        int h = (int)r->a[0];
        uint32_t gen = (uint32_t)r->a[1];
        if (h < 0 || h >= WM_MAX_WINDOWS || wm_get_window_generation(h) != gen) return -1;
        if (r->op == FOP_WIN_CLOSE) {
            wm_close_window_if_gen(h, gen);
        } else {
            if (wm_get_window_flags(h) & WM_FLAG_MINIMIZED) wm_restore(h);
            wm_focus_window(h);
            wm_raise_window(h);
        }
        wm_mark_dirty();
        return 0;
    }
    default:
        return -1;
    }
}

/* Called by the compositor, between two frames. */
void remote_app_service(void)
{
    if (!s_ready) return;

    if (__atomic_exchange_n(&s_dead_seen, 0u, __ATOMIC_ACQ_REL)) {
        for (int i = 0; i < RA_PROCS; i++) {
            struct ra_proc *p = &s_procs[i];
            if (!p->used || !p->dead) continue;
            for (int h = 0; h < WM_MAX_WINDOWS; h++)
                if (s_wins[h].used && s_wins[h].p == p) {
                    s_wins[h].p = NULL;           /* no more events for it */
                    wm_destroy_window(h);
                }
            for (int k = 0; k < RA_FILES; k++)
                if (p->files[k]) { vfs_close(p->files[k]); p->files[k] = NULL; }
            for (int k = 0; k < RA_REQS; k++)
                if (s_reqs[k].state != RQ_FREE && s_reqs[k].p == p) {
                    s_reqs[k].p = NULL;
                    s_reqs[k].state = RQ_FREE;
                }
            uint64_t irq;
            spin_lock_irqsave(&s_lock, &irq);
            p->used = 0;
            spin_unlock_irqrestore(&s_lock, irq);
        }
    }

    for (int i = 0; i < RA_PROCS; i++) {
        struct ra_proc *p = &s_procs[i];
        int arg;
        if (!p->used || p->dead || (arg = __atomic_exchange_n(&p->focus_arg, -2, __ATOMIC_ACQ_REL)) == -2)
            continue;
        for (int h = 0; h < WM_MAX_WINDOWS; h++)
            if (s_wins[h].used && s_wins[h].p == p) {
                if (wm_get_window_flags(h) & WM_FLAG_MINIMIZED) wm_restore(h);
                wm_focus_window(h);
                wm_raise_window(h);
                win_event(&s_wins[h], FEV_OPEN, 0, 0, arg);
                wm_mark_dirty();
                break;
            }
    }

    if (!__atomic_exchange_n(&s_pending, 0u, __ATOMIC_ACQ_REL)) return;
    for (int k = 0; k < RA_REQS; k++) {
        struct ra_req *r = &s_reqs[k];
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != RQ_WAITING) continue;
        if (!r->p || !proc_alive(r->p)) { r->result = -1; }
        else r->result = run_req(r);
        __atomic_store_n(&r->state, RQ_DONE, __ATOMIC_RELEASE);
        event_set(&r->done);
    }
}

/* Hand a request to the compositor and wait for it. struct farfa_win_create
 * is passed by kernel address (copied by the caller). */
static int64_t ask(struct ra_proc *p, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2,
                   uint64_t a3, const char *text, const struct farfa_win_create *wc)
{
    struct ra_req *r = NULL;
    uint64_t irq;
    int64_t res;

    spin_lock_irqsave(&s_lock, &irq);
    for (int k = 0; k < RA_REQS; k++)
        if (s_reqs[k].state == RQ_FREE) { r = &s_reqs[k]; r->state = RQ_WAITING + 100; break; }
    spin_unlock_irqrestore(&s_lock, irq);
    if (!r) return -1;
    r->p = p;
    r->op = op;
    r->a[0] = a0; r->a[1] = a1; r->a[2] = a2; r->a[3] = a3;
    r->text[0] = 0;
    if (text) strlcpy(r->text, text, sizeof r->text);
    if (wc) r->wc = *wc;
    r->fn = NULL;
    r->result = -1;
    event_init(&r->done, "farfa-req", EVENT_AUTO_RESET, 0);
    __atomic_store_n(&r->state, RQ_WAITING, __ATOMIC_RELEASE);
    __atomic_store_n(&s_pending, 1u, __ATOMIC_RELEASE);
    wm_mark_dirty();
    while (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == RQ_WAITING) {
        event_wait_timeout(&r->done, 50);
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == RQ_WAITING) {
            __atomic_store_n(&s_pending, 1u, __ATOMIC_RELEASE);
            wm_mark_dirty();
        }
    }
    res = r->result;
    __atomic_store_n(&r->state, RQ_FREE, __ATOMIC_RELEASE);
    return res;
}

/* Kernel work that must not run in a program's thread (it may start kernel
 * threads, which would belong to the program): the compositor does it. The
 * payload goes there and back. */
int64_t remote_app_call(int64_t (*fn)(void *payload), void *payload, uint32_t size)
{
    struct ra_proc *p = proc_self();
    struct ra_req *r = NULL;
    uint64_t irq;
    int64_t res;

    if (!p || size > REMOTE_CALL_PAYLOAD) return -1;
    spin_lock_irqsave(&s_lock, &irq);
    for (int k = 0; k < RA_REQS; k++)
        if (s_reqs[k].state == RQ_FREE) { r = &s_reqs[k]; r->state = RQ_WAITING + 100; break; }
    spin_unlock_irqrestore(&s_lock, irq);
    if (!r) return -1;
    r->p = p;
    r->op = 0;
    r->fn = fn;
    if (size) memcpy(r->payload, payload, size);
    r->result = -1;
    event_init(&r->done, "farfa-call", EVENT_AUTO_RESET, 0);
    __atomic_store_n(&r->state, RQ_WAITING, __ATOMIC_RELEASE);
    __atomic_store_n(&s_pending, 1u, __ATOMIC_RELEASE);
    wm_mark_dirty();
    while (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == RQ_WAITING) {
        event_wait_timeout(&r->done, 50);
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == RQ_WAITING) {
            __atomic_store_n(&s_pending, 1u, __ATOMIC_RELEASE);
            wm_mark_dirty();
        }
    }
    res = r->result;
    if (size) memcpy(payload, r->payload, size);
    r->fn = NULL;
    __atomic_store_n(&r->state, RQ_FREE, __ATOMIC_RELEASE);
    return res;
}

/* ------------------------------------------------------------------ files */

static int file_slot(struct ra_proc *p, struct vfs_node *n)
{
    for (int k = 0; k < RA_FILES; k++)
        if (!p->files[k]) { p->files[k] = n; return k; }
    return -1;
}

static struct vfs_node *file_of(struct ra_proc *p, uint64_t h)
{
    return h < RA_FILES ? p->files[h] : NULL;
}

/* The path, made canonical, if the program may use it as `flags` asks. */
static int path_ok(uint64_t user, uint32_t flags, char *out)
{
    char raw[RA_PATH];
    struct task *t = task_current();
    if (user_str(raw, user, sizeof raw) != 0) return -1;
    if (pledge_check_file(t, flags) != STATUS_SUCCESS) return -1;
    if (task_resolve_path(raw, out, RA_PATH) != 0) return -1;
    if (__atomic_load_n(&t->unveil_active, __ATOMIC_ACQUIRE) &&
        unveil_check(t, out, unveil_perms_for_vfs(flags)) != STATUS_SUCCESS)
        return -1;
    return 0;
}

static int64_t fs_open(struct ra_proc *p, struct vfs_node *n, uint64_t info)
{
    struct farfa_node fn;
    int k;
    if (!n) return -1;
    k = file_slot(p, n);
    if (k < 0) { vfs_close(n); return -1; }
    memset(&fn, 0, sizeof fn);
    fn.size = n->size;
    fn.type = n->type;
    if (info && user_put(info, &fn, sizeof fn) != 0) { p->files[k] = NULL; vfs_close(n); return -1; }
    return k;
}

/* Reads and writes go through a kernel buffer, a page at a time. */
static int64_t fs_rw(struct vfs_node *n, uint32_t off, uint32_t len, uint64_t buf, int write)
{
    uint8_t *tmp = kmalloc(4096);
    int64_t total = 0;
    if (!tmp) return -1;
    if (!user_range_ok(buf, len)) { kfree(tmp); return -1; }
    while ((uint32_t)total < len) {
        uint32_t n2 = len - (uint32_t)total > 4096 ? 4096 : len - (uint32_t)total;
        int r;
        if (write) {
            if (user_get(tmp, buf + (uint64_t)total, n2) != 0) { total = total ? total : -1; break; }
            r = vfs_write(n, off + (uint32_t)total, n2, tmp);
        } else {
            r = vfs_read(n, off + (uint32_t)total, n2, tmp);
            if (r > 0 && user_put(buf + (uint64_t)total, tmp, (uint32_t)r) != 0) { total = total ? total : -1; break; }
        }
        if (r < 0) { total = total ? total : r; break; }
        total += r;
        if ((uint32_t)r < n2) break;
    }
    kfree(tmp);
    return total;
}

/* ----------------------------------------------------------- the service */

static int64_t proc_list(uint64_t out, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t pid = 0; pid < TASK_MAX && n < max; pid++) {
        struct task *t = task_get_by_pid(pid);
        struct farfa_proc fp;
        if (!t || t->state == TASK_DEAD) continue;
        memset(&fp, 0, sizeof fp);
        fp.pid = t->pid;
        fp.state = t->state;
        fp.cpu_ns = __atomic_load_n(&t->user_time_ns, __ATOMIC_RELAXED) +
                    __atomic_load_n(&t->kernel_time_ns, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < t->num_threads && i < THREAD_MAX; i++)
            if (t->threads[i].state != THREAD_DEAD && t->threads[i].state != THREAD_FREE) fp.threads++;
        fp.kernel = t->peb == NULL;
        if (t->name) strlcpy(fp.name, t->name, sizeof fp.name);
        if (user_put(out + (uint64_t)n * sizeof fp, &fp, sizeof fp) != 0) return -1;
        n++;
    }
    return n;
}

static int64_t win_list(uint64_t out, uint32_t max)
{
    extern struct wm_window windows[];
    uint32_t n = 0;
    int focused = wm_get_focused_window();
    for (int i = 0; i < WM_MAX_WINDOWS && n < max; i++) {
        struct farfa_win_entry e;
        if (!windows[i].active || !windows[i].title[0]) continue;
        memset(&e, 0, sizeof e);
        e.handle = i;
        e.gen = wm_get_window_generation(i);
        e.flags = windows[i].flags;
        e.kind = appwin_kind(i);
        e.terminal = terminal_is_open() && terminal_get_handle() == i;
        e.focused = focused == i;
        if (s_wins[i].used && s_wins[i].p) e.pid = s_wins[i].p->pid;
        memcpy(e.title, windows[i].title, sizeof e.title - 1);
        if (user_put(out + (uint64_t)n * sizeof e, &e, sizeof e) != 0) return -1;
        n++;
    }
    return n;
}

static int64_t proc_kill(uint32_t pid)
{
    struct task *t = task_get_by_pid(pid);
    if (!t || t->state == TASK_DEAD || t == task_current() || !t->peb) return -1;
    task_terminate_remote(t, -1);
    return 0;
}

int remote_app_dispatch(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    struct ra_proc *p = proc_self();
    char path[RA_PATH], path2[RA_PATH];
    (void)a5;

    if (!p) return -1;
    switch ((uint32_t)op) {
    case FOP_VERSION:
        return FARFA_ABI_VERSION;

    case FOP_WIN_CREATE: {
        struct farfa_win_create c;
        if (user_get(&c, a1, sizeof c) != 0) return -1;
        c.title[sizeof c.title - 1] = 0;
        if (c.w < 64 || c.h < 32 || c.w > 8192 || c.h > 8192) return -1;
        return (NTSTATUS)ask(p, FOP_WIN_CREATE, 0, 0, 0, 0, NULL, &c);
    }
    case FOP_WIN_TITLE: {
        char t[64];
        t[0] = 0;
        if (user_str(t, a2, sizeof t) != 0 && !t[0]) return -1;
        return (NTSTATUS)ask(p, FOP_WIN_TITLE, a1, 0, 0, 0, t, NULL);
    }
    case FOP_WIN_DESTROY: case FOP_WIN_FOCUS: case FOP_WIN_RESTORE:
    case FOP_WIN_KIND: case FOP_WIN_RESIZE:
        return (NTSTATUS)ask(p, (uint32_t)op, a1, a2, a3, 0, NULL, NULL);
    case FOP_WIN_PRESENT:
        if (!a3 || !a4 || a3 * a4 > FARFA_PRESENT_MAX_PIXELS || !user_range_ok(a2, a3 * a4 * 4u)) return -1;
        return (NTSTATUS)ask(p, FOP_WIN_PRESENT, a1, a2, a3, a4, NULL, NULL);
    case FOP_WIN_CLOSE: case FOP_WIN_SWITCH:
        return (NTSTATUS)ask(p, (uint32_t)op, a1, a2, 0, 0, NULL, NULL);
    case FOP_WIN_INFO: {
        struct farfa_win_info wi;
        struct ra_win *w = win_of(p, (int)a1);
        int32_t x, y;
        uint32_t ow, oh;
        if (!w || wm_get_window_rect(w->h, &x, &y, &ow, &oh) != 0) return -1;
        memset(&wi, 0, sizeof wi);
        wi.x = x; wi.y = y; wi.outer_w = ow; wi.outer_h = oh;
        wi.client_w = wm_get_client_width(w->h);
        wi.client_h = wm_get_client_height(w->h);
        wi.flags = wm_get_window_flags(w->h);
        wi.gen = w->gen;
        return user_put(a2, &wi, sizeof wi) == 0 ? 0 : -1;
    }
    case FOP_WIN_FOCUSED:
        return wm_get_focused_window();
    case FOP_WIN_LIST:
        return (NTSTATUS)win_list(a1, (uint32_t)a2);
    case FOP_EVENTS: {
        uint32_t max = (uint32_t)a2, n = 0;
        uint32_t timeout = (uint32_t)a3;
        uint64_t start = uptime_ns();
        if (!max || !user_range_ok(a1, (uint64_t)max * sizeof(struct farfa_event))) return -1;
        for (;;) {
            struct farfa_event e;
            uint64_t irq;
            if (p->ui_gen != s_ui_gen) {
                p->ui_gen = s_ui_gen;
                memset(&e, 0, sizeof e);
                e.type = FEV_UI;
                e.win = -1;
                if (user_put(a1, &e, sizeof e) != 0) return -1;
                n = 1;
            }
            while (n < max) {
                spin_lock_irqsave(&p->lock, &irq);
                if (p->qh == p->qt) { spin_unlock_irqrestore(&p->lock, irq); break; }
                e = p->q[p->qh % RA_EVQ];
                p->qh++;
                spin_unlock_irqrestore(&p->lock, irq);
                if (user_put(a1 + (uint64_t)n * sizeof e, &e, sizeof e) != 0) return -1;
                n++;
            }
            if (n || !timeout) return (NTSTATUS)n;
            uint64_t spent = (uptime_ns() - start) / 1000000ull;
            if (spent >= timeout) return 0;
            uint32_t slice = timeout - (uint32_t)spent;
            if (slice > 100) slice = 100;
            if (event_wait_timeout(&p->ev, slice) == 1 && p->qh == p->qt && p->ui_gen == s_ui_gen)
                return 0;                              /* FOP_WAKE */
        }
    }
    case FOP_WAKE:
        event_set(&p->ev);
        return 0;

    case FOP_CLIP_SET: {
        uint32_t len = (uint32_t)a2;
        char *buf;
        if (len > 1024 * 1024 || !user_range_ok(a1, len ? len : 1)) return -1;
        buf = kmalloc(len + 1);
        if (!buf) return -1;
        if (len && user_get(buf, a1, len) != 0) { kfree(buf); return -1; }
        buf[len] = 0;
        int r = clipboard_set_text(buf, len);
        kfree(buf);
        return r;
    }
    case FOP_CLIP_GET: {
        uint32_t cap = (uint32_t)a2, full = clipboard_text_len();
        char *buf;
        if (!cap) return (NTSTATUS)full;
        if (cap > 1024 * 1024 + 1) cap = 1024 * 1024 + 1;
        if (!user_range_ok(a1, cap)) return -1;
        buf = kmalloc(cap);
        if (!buf) return -1;
        uint32_t got = clipboard_get_text(buf, cap);
        if (got >= cap) got = cap - 1;
        buf[got] = 0;
        int ok = user_put(a1, buf, got + 1);
        kfree(buf);
        return ok == 0 ? (NTSTATUS)full : -1;
    }
    case FOP_OPEN: {
        if (a2) {
            if (user_str(path, a2, sizeof path) != 0) return -1;
        }
        if (a1 == FAPP_RUN && !farfa_app_trusted()) return -1;   /* a program: system apps only */
        return farfa_app_launch((int)a1, a2 ? path : NULL);
    }
    case FOP_UI: {
        struct farfa_ui ui;
        memset(&ui, 0, sizeof ui);
        ui.accent = aw_accent;
        ui.text_scale = app_text_scale();
        ui.screen_w = fb_get_width();
        ui.screen_h = fb_get_height();
        ui.generation = s_ui_gen;
        ui.dblclick_ms = aw_prefs.dblclick_ms;
        ui.contrast = aw_prefs.contrast;
        ui.clock_24h = aw_prefs.clock_24h;
        ui.date_fmt = aw_prefs.date_fmt;
        return user_put(a1, &ui, sizeof ui) == 0 ? 0 : -1;
    }
    case FOP_UI_SET:
        if (!farfa_app_trusted()) return -1;
        aw_accent = (uint32_t)a1 | 0xFF000000u;
        app_set_text_scale((int)a2);
        remote_app_ui_changed();
        return 0;
    case FOP_NOTIFY: return do_notify(a1);
    case FOP_LOG: {
        char tag[16], msg[200];
        tag[0] = msg[0] = 0;
        if (user_str(tag, a2, sizeof tag) != 0 && !tag[0]) return -1;
        if (user_str(msg, a3, sizeof msg) != 0 && !msg[0]) return -1;
        klog(a1 >= LOG_ERROR ? LOG_ERROR : (log_level_t)a1, tag, "%s", msg);
        return 0;
    }
    case FOP_TIME: {
        struct farfa_time ft;
        memset(&ft, 0, sizeof ft);
        ft.uptime_ns = uptime_ns();
        ft.unix_utc = time_now();
        ft.unix_local = time_now_local();
        ft.tz_offset_min = (int32_t)((ft.unix_local - ft.unix_utc) / 60);
        return user_put(a1, &ft, sizeof ft) == 0 ? 0 : -1;
    }
    case FOP_RECENT_ADD:
        if (user_str(path, a1, sizeof path) != 0) return -1;
        app_recent_add(path);
        return 0;
    case FOP_RECENT_GET: {
        uint64_t when = 0;
        uint32_t cap = (uint32_t)a3 < sizeof path ? (uint32_t)a3 : sizeof path;
        if (!cap || !app_recent_get((int)a1, path, cap, &when)) return 0;
        if (user_put(a2, path, (uint32_t)strlen(path) + 1) != 0 || user_put(a4, &when, sizeof when) != 0) return -1;
        return 1;
    }
    case FOP_PROC_LIST:
        return (NTSTATUS)proc_list(a1, (uint32_t)a2);
    case FOP_PROC_KILL:
        return (NTSTATUS)proc_kill((uint32_t)a1);
    case FOP_SYS_STATS: {
        struct farfa_sys s;
        struct user_cores_stats cs;
        memset(&s, 0, sizeof s);
        user_cores_get_stats(&cs);
        s.busy_ns = __atomic_load_n(&g_cpu_busy_ns, __ATOMIC_RELAXED);
        s.cores = cs.cores;
        s.cpus = smp_cpu_count();
        s.total_frames = pmm_get_total_frames();
        s.used_frames = pmm_get_used_frames();
        return user_put(a1, &s, sizeof s) == 0 ? 0 : -1;
    }

    case FOP_FS_OPEN:
        if (path_ok(a1, (uint32_t)a2, path) != 0) return -1;
        return (NTSTATUS)fs_open(p, vfs_open(path, (uint32_t)a2), a3);
    case FOP_FS_OPEN_LISTED:
        if (path_ok(a1, VFS_O_READ, path) != 0) return -1;
        return (NTSTATUS)fs_open(p, vfs_open_listed(path), a2);
    case FOP_FS_CLOSE: {
        struct vfs_node *n = file_of(p, a1);
        if (!n) return -1;
        p->files[a1] = NULL;
        return vfs_close(n);
    }
    case FOP_FS_READ: case FOP_FS_WRITE: {
        struct vfs_node *n = file_of(p, a1);
        if (!n || a2 > 0xFFFFFFFFu || a3 > 0x7FFFFFFFu) return -1;
        return (NTSTATUS)fs_rw(n, (uint32_t)a2, (uint32_t)a3, a4, op == FOP_FS_WRITE);
    }
    case FOP_FS_FLUSH: {
        struct vfs_node *n = file_of(p, a1);
        return n ? vfs_flush(n) : -1;
    }
    case FOP_FS_SIZE: {
        struct vfs_node *n = file_of(p, a1);
        uint64_t sz;
        if (!n) return -1;
        sz = n->size;
        if (a2 && user_put(a2, &sz, sizeof sz) != 0) return -1;
        return (NTSTATUS)(sz & 0x7FFFFFFF);
    }
    case FOP_FS_READDIR: {
        struct vfs_node *n = file_of(p, a1);
        struct vfs_dirent *de;
        int r;
        if (!n) return VFS_DIR_ERROR;
        de = kmalloc(sizeof *de);
        if (!de) return VFS_DIR_ERROR;
        r = vfs_readdir_entry(n, (uint32_t)a2, de);
        if (r == VFS_DIR_ENTRY && user_put(a3, de, sizeof *de) != 0) r = VFS_DIR_ERROR;
        kfree(de);
        return r;
    }
    case FOP_FS_STAT: {
        struct vfs_stat st;
        int r;
        if (path_ok(a1, VFS_O_READ, path) != 0) return -1;
        r = vfs_stat(path, &st);
        if (r == 0 && user_put(a2, &st, sizeof st) != 0) return -1;
        return r;
    }
    case FOP_FS_CREATE:
        if (path_ok(a1, VFS_O_WRITE | VFS_O_CREATE, path) != 0) return -1;
        return vfs_create(path, (uint8_t)a2);
    case FOP_FS_MKDIR_LISTED:
        if (path_ok(a1, VFS_O_WRITE | VFS_O_CREATE, path) != 0) return -1;
        return vfs_mkdir_listed(path);
    case FOP_FS_UNLINK:
        if (path_ok(a1, VFS_O_WRITE | VFS_O_DELETE, path) != 0) return -1;
        return vfs_unlink(path);
    case FOP_FS_RENAME:
        if (path_ok(a1, VFS_O_WRITE | VFS_O_DELETE, path) != 0 ||
            path_ok(a2, VFS_O_WRITE | VFS_O_CREATE, path2) != 0) return -1;
        return vfs_rename(path, path2);
    case FOP_FS_MOUNTED:
        return vfs_is_mounted((char)a1);
    case FOP_FS_MOUNT_GEN:
        return (NTSTATUS)(vfs_mount_generation() & 0x7FFFFFFF);
    case FOP_FS_VOLUME_INFO: {
        struct vfs_volume_info vi;
        struct vfs_node *root = vfs_get_drive_root((char)a1);
        int r;
        if (!root) return -1;
        memset(&vi, 0, sizeof vi);
        r = vfs_volume_info(root, &vi, (uint32_t)a3);
        if (r == 0 && user_put(a2, &vi, sizeof vi) != 0) return -1;
        return r;
    }
    case FOP_FS_VOLUME_LABEL: {
        char label[64];
        struct vfs_node *root = vfs_get_drive_root((char)a1);
        uint32_t cap = (uint32_t)a3 < sizeof label ? (uint32_t)a3 : sizeof label;
        int r;
        if (!root || !cap) return -1;
        r = vfs_volume_label(root, label, cap);
        label[cap - 1] = 0;
        if (r >= 0 && user_put(a2, label, cap) != 0) return -1;
        return r;
    }
    case FOP_FS_APPEND_RECORD: {
        struct farfa_append ap;
        uint8_t *rec;
        int r;
        if (user_get(&ap, a1, sizeof ap) != 0 || ap.len > 65536) return -1;
        if (path_ok((uint64_t)(uintptr_t)ap.path, VFS_O_WRITE | VFS_O_CREATE, path) != 0) return -1;
        if (ap.rotated && path_ok((uint64_t)(uintptr_t)ap.rotated, VFS_O_WRITE | VFS_O_CREATE, path2) != 0) return -1;
        rec = kmalloc(ap.len ? ap.len : 1);
        if (!rec) return -1;
        if (ap.len && user_get(rec, (uint64_t)(uintptr_t)ap.data, ap.len) != 0) { kfree(rec); return -1; }
        r = vfs_append_record(path, ap.rotated ? path2 : NULL, ap.rotate_bytes, rec, ap.len);
        kfree(rec);
        return r;
    }
    default:
        return remote_app_more(p, (uint32_t)op, a1, a2, a3, a4, a5);
    }
}

int remote_app_pid_has_window(uint32_t pid)
{
    for (int h = 0; h < WM_MAX_WINDOWS; h++)
        if (s_wins[h].used && s_wins[h].p && s_wins[h].p->pid == pid && !s_wins[h].p->dead) return 1;
    return 0;
}

int remote_app_focus_pid(uint32_t pid, int arg)
{
    for (int i = 0; i < RA_PROCS; i++) {
        struct ra_proc *p = &s_procs[i];
        if (!p->used || p->dead || p->pid != pid) continue;
        for (int h = 0; h < WM_MAX_WINDOWS; h++)
            if (s_wins[h].used && s_wins[h].p == p) {
                __atomic_store_n(&p->focus_arg, arg < 0 ? -1 : arg, __ATOMIC_RELEASE);
                wm_mark_dirty();
                return 0;
            }
    }
    return -1;
}

void remote_app_ui_changed(void)
{
    __atomic_add_fetch(&s_ui_gen, 1u, __ATOMIC_ACQ_REL);
    for (int i = 0; i < RA_PROCS; i++)
        if (s_procs[i].used && !s_procs[i].dead) event_set(&s_procs[i].ev);
}

void remote_app_init(void)
{
    s_ready = 1;
}
