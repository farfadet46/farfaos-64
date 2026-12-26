/* ============================================================================
 * linux_io.c -- pipes, eventfd, socketpair, poll, select and epoll
 *
 * The objects live in kernel memory and are shared by the descriptors that
 * name them (dup takes a reference). Their state is guarded by the process's
 * io_lock; a thread that has to wait registers itself (io_wait) under that
 * lock, and every change wakes the threads registered. A wait also ends with
 * EINTR when a signal comes for the thread, and is re-checked every second
 * whatever happens.
 *
 * A socketpair is two pipes, one for each way; SOCK_SEQPACKET and SOCK_DGRAM
 * keep each message whole (its length is stored before it).
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "kernel/time.h"
#include "kernel/timer.h"
#include "libc/string.h"

#define PIPE_CAP   65536u
#define POLLIN_L   0x001
#define POLLPRI_L  0x002
#define POLLOUT_L  0x004
#define POLLERR_L  0x008
#define POLLHUP_L  0x010
#define POLLNVAL_L 0x020
#define POLLRDNORM_L 0x040
#define POLLWRNORM_L 0x100
#define POLLRDHUP_L 0x2000
#define EPOLLET_L      (1u << 31)
#define EPOLLONESHOT_L (1u << 30)
#define EPOLL_ITEMS    128
#define L_EPIPE    32
#define L_ESRCH    3
#define L_EAFNOSUPPORT 97
#define L_EPROTONOSUPPORT 93

enum { OBJ_PIPE = 1, OBJ_EFD, OBJ_SOCK, OBJ_EPOLL };

struct obj { int kind; int refs; uint32_t gen; };

struct pipe {
    struct obj o;
    int        readers, writers;
    int        msg;                 /* messages kept whole */
    uint8_t   *buf;
    uint32_t   head, count;
};

struct efd {
    struct obj o;
    uint64_t   count;
    int        sem;
};

struct sock {
    struct obj o;
    struct pipe *rx, *tx;
};

struct epitem { int fd; uint32_t events; uint64_t data; uint32_t seen; uint8_t used, off; };
struct epoll {
    struct obj o;
    struct epitem it[EPOLL_ITEMS];
};

void lx_io_init(struct linux_proc *lp)
{
    lp->io_lock = (spinlock_t)SPINLOCK_INIT;
    for (int i = 0; i < 64; i++)
        event_init(&lp->thr[i].io_ev, "linux_io", EVENT_AUTO_RESET, 0);
}

/* ---- waiting -------------------------------------------------------------- */

static void notify_locked(struct linux_proc *lp)
{
    for (int i = 0; i < 64; i++)
        if (lp->thr[i].io_wait) {
            lp->thr[i].io_wait = 0;
            event_set(&lp->thr[i].io_ev);
        }
}

void lx_io_notify(struct linux_proc *lp)
{
    uint64_t f;
    if (!lp) return;
    spin_lock_irqsave(&lp->io_lock, &f);
    notify_locked(lp);
    spin_unlock_irqrestore(&lp->io_lock, f);
}

/* Register the calling thread as waiting (io_lock held). */
static struct linux_thr *wait_prepare(struct linux_proc *lp)
{
    int i = lx_thread_index();
    struct linux_thr *me = &lp->thr[i];
    (void)event_try_consume(&me->io_ev);
    me->io_wait = 1;
    return me;
}

/* Wait after wait_prepare (io_lock released): until woken, ms, or a second. */
static int wait_block(struct linux_proc *lp, struct linux_thr *me, int64_t ms)
{
    uint64_t f;
    if (lx_signal_waiting(lp)) {
        spin_lock_irqsave(&lp->io_lock, &f);
        me->io_wait = 0;
        spin_unlock_irqrestore(&lp->io_lock, f);
        return -L_EINTR_V;
    }
    (void)event_wait_timeout(&me->io_ev, (uint32_t)(ms < 0 || ms > 1000 ? 1000 : (ms ? ms : 1)));
    spin_lock_irqsave(&lp->io_lock, &f);
    me->io_wait = 0;
    spin_unlock_irqrestore(&lp->io_lock, f);
    return lx_signal_waiting(lp) ? -L_EINTR_V : 0;
}

static int64_t ms_left(uint64_t deadline)
{
    uint64_t now = uptime_ns();
    if (deadline == ~0ull) return -1;
    return now >= deadline ? 0 : (int64_t)((deadline - now + 999999u) / 1000000u);
}

static uint64_t deadline_of(int64_t ms)
{
    return ms < 0 ? ~0ull : uptime_ns() + (uint64_t)ms * 1000000ull;
}

int64_t lx_time_ms(uint64_t uts, int us, int64_t *ms)
{
    uint64_t v[2];
    if (!uts) { *ms = -1; return 0; }
    if (lx_get_user(v, uts, 16) != 0) return -L_EFAULT;
    if ((int64_t)v[0] < 0) return -L_EINVAL;
    *ms = (int64_t)(v[0] * 1000u + (us ? (v[1] + 999u) / 1000u : (v[1] + 999999u) / 1000000u));
    return 0;
}

/* ---- objects -------------------------------------------------------------- */

static struct pipe *pipe_new(int msg)
{
    struct pipe *p = (struct pipe *)kmalloc_zeroed(sizeof *p);
    if (!p) return NULL;
    p->buf = (uint8_t *)kmalloc(PIPE_CAP);
    if (!p->buf) { kfree(p); return NULL; }
    p->o.kind = OBJ_PIPE;
    p->msg = msg;
    return p;
}

static void pipe_put(struct pipe *p)
{
    if (--p->o.refs > 0) return;
    kfree(p->buf);
    kfree(p);
}

void lx_obj_ref(struct linux_fd *f)
{
    struct obj *o = (struct obj *)f->obj;
    if (!o) return;
    o->refs++;
    if (o->kind == OBJ_PIPE) {
        if (f->end) ((struct pipe *)o)->writers++;
        else ((struct pipe *)o)->readers++;
    }
}

void lx_obj_unref(struct linux_proc *lp, struct linux_fd *f)
{
    struct obj *o = (struct obj *)f->obj;
    uint64_t fl;
    if (!o) return;
    spin_lock_irqsave(&lp->io_lock, &fl);
    if (o->kind == OBJ_PIPE) {
        struct pipe *p = (struct pipe *)o;
        if (f->end) p->writers--;
        else p->readers--;
        p->o.gen++;
        pipe_put(p);
    } else if (o->kind == OBJ_SOCK) {
        struct sock *s = (struct sock *)o;
        if (--s->o.refs == 0) {
            s->rx->readers--; s->rx->o.gen++;
            s->tx->writers--; s->tx->o.gen++;
            pipe_put(s->rx);
            pipe_put(s->tx);
            kfree(s);
        }
    } else if (--o->refs == 0) {
        kfree(o);
    }
    notify_locked(lp);
    spin_unlock_irqrestore(&lp->io_lock, fl);
    f->obj = NULL;
}

static int fd_slot(struct linux_proc *lp)
{
    for (int i = 0; i < LINUX_FD_MAX; i++)
        if (lp->fd[i].kind == LFD_NONE) return i;
    return -L_EMFILE;
}

static void fd_set_obj(struct linux_fd *f, int kind, void *obj, int end, uint64_t flags, const char *path)
{
    memset(f, 0, sizeof *f);
    f->kind = (uint8_t)kind;
    f->obj = obj;
    f->end = (uint8_t)end;
    f->flags = (uint32_t)(flags & O_NONBLOCK_L);
    f->cloexec = (flags & 0x80000) != 0;
    strlcpy(f->path, path, sizeof f->path);
}

int64_t lx_pipe2(struct linux_proc *lp, uint64_t ufds, uint64_t flags)
{
    struct pipe *p;
    int a, b;
    int32_t fds[2];
    if (!lp) return -L_ENOMEM;
    if ((a = fd_slot(lp)) < 0) return a;
    lp->fd[a].kind = LFD_PIPE;                          /* held while the second is found */
    b = fd_slot(lp);
    lp->fd[a].kind = LFD_NONE;
    if (b < 0) return b;
    if (!(p = pipe_new(0))) return -L_ENOMEM;
    p->o.refs = 2; p->readers = 1; p->writers = 1;
    fd_set_obj(&lp->fd[a], LFD_PIPE, p, 0, flags, "pipe:");
    fd_set_obj(&lp->fd[b], LFD_PIPE, p, 1, flags, "pipe:");
    fds[0] = a; fds[1] = b;
    if (lx_put_user(ufds, fds, sizeof fds)) {
        lx_obj_unref(lp, &lp->fd[a]); lx_obj_unref(lp, &lp->fd[b]);
        memset(&lp->fd[a], 0, sizeof lp->fd[a]); memset(&lp->fd[b], 0, sizeof lp->fd[b]);
        return -L_EFAULT;
    }
    return 0;
}

int64_t lx_eventfd2(struct linux_proc *lp, uint64_t init, uint64_t flags)
{
    struct efd *e;
    int a;
    if (!lp) return -L_ENOMEM;
    if ((a = fd_slot(lp)) < 0) return a;
    if (!(e = (struct efd *)kmalloc_zeroed(sizeof *e))) return -L_ENOMEM;
    e->o.kind = OBJ_EFD; e->o.refs = 1;
    e->count = (uint32_t)init;
    e->sem = (flags & 1) != 0;
    fd_set_obj(&lp->fd[a], LFD_EVENTFD, e, 0, flags, "anon_inode:[eventfd]");
    return a;
}

int64_t lx_socketpair(struct linux_proc *lp, uint64_t domain, uint64_t type, uint64_t proto, uint64_t usv)
{
    struct sock *s0, *s1;
    struct pipe *p0, *p1;
    int a, b, msg = (type & 0xF) != 1;                  /* SOCK_STREAM 1: a byte stream */
    int32_t sv[2];

    if (!lp) return -L_ENOMEM;
    if (domain != 1) return -L_EAFNOSUPPORT;             /* AF_UNIX only */
    if (proto != 0) return -L_EPROTONOSUPPORT;
    if ((a = fd_slot(lp)) < 0) return a;
    lp->fd[a].kind = LFD_SOCK;
    b = fd_slot(lp);
    lp->fd[a].kind = LFD_NONE;
    if (b < 0) return b;
    p0 = pipe_new(msg); p1 = pipe_new(msg);
    s0 = (struct sock *)kmalloc_zeroed(sizeof *s0);
    s1 = (struct sock *)kmalloc_zeroed(sizeof *s1);
    if (!p0 || !p1 || !s0 || !s1) {
        if (p0) { kfree(p0->buf); kfree(p0); }
        if (p1) { kfree(p1->buf); kfree(p1); }
        kfree(s0); kfree(s1);
        return -L_ENOMEM;
    }
    /* s0 reads p0 and writes p1; s1 the other way */
    p0->o.refs = 2; p0->readers = 1; p0->writers = 1;
    p1->o.refs = 2; p1->readers = 1; p1->writers = 1;
    s0->o.kind = s1->o.kind = OBJ_SOCK;
    s0->o.refs = s1->o.refs = 1;
    s0->rx = p0; s0->tx = p1;
    s1->rx = p1; s1->tx = p0;
    fd_set_obj(&lp->fd[a], LFD_SOCK, s0, 0, type, "socket:");
    fd_set_obj(&lp->fd[b], LFD_SOCK, s1, 0, type, "socket:");
    sv[0] = a; sv[1] = b;
    if (lx_put_user(usv, sv, sizeof sv)) return -L_EFAULT;
    return 0;
}

/* ---- reading and writing -------------------------------------------------- */

static uint32_t ring_take(struct pipe *p, uint8_t *k, uint32_t n)
{
    uint32_t done = 0;
    while (done < n && p->count) {
        uint32_t run = PIPE_CAP - p->head;
        if (run > p->count) run = p->count;
        if (run > n - done) run = n - done;
        memcpy(k + done, p->buf + p->head, run);
        p->head = (p->head + run) % PIPE_CAP;
        p->count -= run;
        done += run;
    }
    return done;
}

static void ring_put(struct pipe *p, const uint8_t *k, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        uint32_t tail = (p->head + p->count) % PIPE_CAP;
        uint32_t run = PIPE_CAP - tail;
        if (run > n - done) run = n - done;
        memcpy(p->buf + tail, k + done, run);
        p->count += run;
        done += run;
    }
}

static struct pipe *rx_of(struct linux_fd *f)
{
    if (f->kind == LFD_PIPE) return f->end ? NULL : (struct pipe *)f->obj;
    if (f->kind == LFD_SOCK) return ((struct sock *)f->obj)->rx;
    return NULL;
}

static struct pipe *tx_of(struct linux_fd *f)
{
    if (f->kind == LFD_PIPE) return f->end ? (struct pipe *)f->obj : NULL;
    if (f->kind == LFD_SOCK) return ((struct sock *)f->obj)->tx;
    return NULL;
}

int64_t lx_io_read(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len)
{
    uint8_t *k;
    uint64_t fl;
    int64_t r;

    if (f->kind == LFD_EPOLL) return -L_EINVAL;
    if (f->kind == LFD_EVENTFD && len < 8) return -L_EINVAL;
    if (f->kind != LFD_EVENTFD && !rx_of(f)) return -L_EBADF;
    if (!len) return 0;
    if (len > 16384) len = 16384;
    k = (uint8_t *)kmalloc(16384);
    if (!k) return -L_ENOMEM;
    for (;;) {
        struct linux_thr *me;
        spin_lock_irqsave(&lp->io_lock, &fl);
        if (f->kind == LFD_EVENTFD) {
            struct efd *e = (struct efd *)f->obj;
            if (e->count) {
                uint64_t v = e->sem ? 1 : e->count;
                e->count -= v;
                e->o.gen++;
                notify_locked(lp);
                spin_unlock_irqrestore(&lp->io_lock, fl);
                r = lx_put_user(buf, &v, 8) ? -L_EFAULT : 8;
                break;
            }
        } else {
            struct pipe *p = rx_of(f);
            if (p->count) {
                uint32_t n;
                if (p->msg) {
                    uint32_t m;
                    (void)ring_take(p, (uint8_t *)&m, 4);
                    n = ring_take(p, k, m < len ? m : (uint32_t)len);
                    if (m > n) {                         /* the rest of a message too long is lost */
                        uint8_t junk[64];
                        for (uint32_t left = m - n; left;) {
                            uint32_t c = left > sizeof junk ? sizeof junk : left;
                            left -= ring_take(p, junk, c);
                        }
                    }
                } else {
                    n = ring_take(p, k, (uint32_t)len);
                }
                p->o.gen++;
                notify_locked(lp);
                spin_unlock_irqrestore(&lp->io_lock, fl);
                r = lx_put_user(buf, k, n) ? -L_EFAULT : (int64_t)n;
                break;
            }
            if (p->writers == 0) { spin_unlock_irqrestore(&lp->io_lock, fl); r = 0; break; }
        }
        if (f->flags & O_NONBLOCK_L) { spin_unlock_irqrestore(&lp->io_lock, fl); r = -L_EAGAIN; break; }
        me = wait_prepare(lp);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, -1)) != 0) break;
    }
    kfree(k);
    return r;
}

int64_t lx_io_write(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len)
{
    uint8_t *k;
    uint64_t fl, done = 0;
    int64_t r = 0;
    struct pipe *p;

    if (f->kind == LFD_EPOLL) return -L_EINVAL;
    if (f->kind == LFD_EVENTFD) {
        uint64_t v;
        struct efd *e = (struct efd *)f->obj;
        if (len < 8) return -L_EINVAL;
        if (lx_get_user(&v, buf, 8)) return -L_EFAULT;
        if (v == ~0ull) return -L_EINVAL;
        spin_lock_irqsave(&lp->io_lock, &fl);
        e->count += v;
        e->o.gen++;
        notify_locked(lp);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        return 8;
    }
    if (!(p = tx_of(f))) return -L_EBADF;
    if (p->msg && len + 4 > PIPE_CAP) return -L_EINVAL;
    k = (uint8_t *)kmalloc(p->msg ? (len ? len : 1) : 16384);
    if (!k) return -L_ENOMEM;
    if (p->msg && lx_get_user(k, buf, len)) { kfree(k); return -L_EFAULT; }
    for (;;) {
        uint32_t n = p->msg ? (uint32_t)len : (uint32_t)(len - done > 16384 ? 16384 : len - done);
        struct linux_thr *me;
        if (!p->msg && done >= len) break;
        if (!p->msg && lx_get_user(k, buf + done, n)) { r = done ? (int64_t)done : -L_EFAULT; goto out; }
        spin_lock_irqsave(&lp->io_lock, &fl);
        if (p->readers == 0) {
            spin_unlock_irqrestore(&lp->io_lock, fl);
            (void)lx_kill(lp, 0, 13);                   /* SIGPIPE */
            r = done ? (int64_t)done : -L_EPIPE;
            goto out;
        }
        uint32_t room = PIPE_CAP - p->count;
        if (p->msg ? room >= n + 4 : room > 0) {
            if (p->msg) {                               /* one message, whole: its length, then it */
                uint32_t m = n;
                ring_put(p, (uint8_t *)&m, 4);
                ring_put(p, k, n);
                done = len;
            } else {
                if (n > room) n = room;
                ring_put(p, k, n);
                done += n;
            }
            p->o.gen++;
            notify_locked(lp);
            spin_unlock_irqrestore(&lp->io_lock, fl);
            if (p->msg) break;
            continue;
        }
        if (f->flags & O_NONBLOCK_L) {
            spin_unlock_irqrestore(&lp->io_lock, fl);
            r = done ? (int64_t)done : -L_EAGAIN;
            goto out;
        }
        me = wait_prepare(lp);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, -1)) != 0) { if (done) r = (int64_t)done; goto out; }
    }
    r = (int64_t)done;
out:
    kfree(k);
    return r;
}

/* ---- readiness ------------------------------------------------------------ */

/* What fd is ready for, POLL* bits (io_lock held), and its object's change
 * count in *gen. */
static uint32_t ready_of(struct linux_proc *lp, int fd, uint32_t *gen);

static uint32_t epoll_ready(struct linux_proc *lp, struct epoll *ep, int report, uint64_t ubuf, uint64_t max,
                            int64_t *n)
{
    uint32_t any = 0;
    for (int i = 0; i < EPOLL_ITEMS; i++) {
        struct epitem *it = &ep->it[i];
        uint32_t gen = 0, rd, ev;
        if (!it->used || it->off) continue;
        if (it->fd < 0 || it->fd >= LINUX_FD_MAX || lp->fd[it->fd].kind == LFD_NONE ||
            lp->fd[it->fd].obj == (void *)ep) {
            it->used = 0;                               /* closed: out of the set, as on Linux */
            continue;
        }
        rd = ready_of(lp, it->fd, &gen);
        ev = rd & (it->events | POLLERR_L | POLLHUP_L);
        if (!ev) continue;
        if ((it->events & EPOLLET_L) && it->seen == gen + 1) continue;   /* nothing new */
        any = 1;
        if (!report) continue;
        if ((uint64_t)*n >= max) break;
        {
            uint8_t e[12];
            memcpy(e, &ev, 4);
            memcpy(e + 4, &it->data, 8);
            if (lx_put_user(ubuf + (uint64_t)*n * 12, e, 12)) break;
        }
        (*n)++;
        if (it->events & EPOLLET_L) it->seen = gen + 1;
        if (it->events & EPOLLONESHOT_L) it->off = 1;
    }
    return any;
}

static uint32_t ready_of(struct linux_proc *lp, int fd, uint32_t *gen)
{
    struct linux_fd *f;
    *gen = 0;
    if (fd < 0 || fd >= LINUX_FD_MAX || lp->fd[fd].kind == LFD_NONE) return POLLNVAL_L;
    f = &lp->fd[fd];
    switch (f->kind) {
    case LFD_CONSOLE: return POLLOUT_L | POLLWRNORM_L;
    case LFD_EVENTFD: {
        struct efd *e = (struct efd *)f->obj;
        *gen = e->o.gen;
        return (e->count ? POLLIN_L | POLLRDNORM_L : 0) | POLLOUT_L | POLLWRNORM_L;
    }
    case LFD_EPOLL: {
        int64_t n = 0;
        *gen = ((struct obj *)f->obj)->gen;
        return epoll_ready(lp, (struct epoll *)f->obj, 0, 0, 0, &n) ? POLLIN_L | POLLRDNORM_L : 0;
    }
    case LFD_PIPE:
    case LFD_SOCK: {
        uint32_t m = 0;
        struct pipe *rx = rx_of(f), *tx = tx_of(f);
        if (rx) {
            *gen += rx->o.gen;
            if (rx->count) m |= POLLIN_L | POLLRDNORM_L;
            if (!rx->writers) m |= POLLHUP_L | (f->kind == LFD_SOCK ? POLLIN_L | POLLRDHUP_L : 0);
        }
        if (tx) {
            *gen += tx->o.gen * 7u;
            if (!tx->readers) m |= POLLERR_L | (f->kind == LFD_PIPE ? 0 : POLLHUP_L);
            else if (tx->count + (tx->msg ? 4u : 0u) < PIPE_CAP) m |= POLLOUT_L | POLLWRNORM_L;
        }
        return m;
    }
    default: return POLLIN_L | POLLOUT_L | POLLRDNORM_L | POLLWRNORM_L;   /* files are always ready */
    }
}

int64_t lx_poll(struct linux_proc *lp, uint64_t ufds, uint64_t n, int64_t ms)
{
    uint8_t *pf;
    uint64_t fl, deadline = deadline_of(ms);
    int64_t r;

    if (!lp) return -L_ENOMEM;
    if (n > 1024) return -L_EINVAL;
    pf = n ? (uint8_t *)kmalloc(n * 8) : NULL;
    if (n && !pf) return -L_ENOMEM;
    if (n && lx_get_user(pf, ufds, n * 8)) { kfree(pf); return -L_EFAULT; }
    for (;;) {
        struct linux_thr *me;
        int64_t got = 0;
        spin_lock_irqsave(&lp->io_lock, &fl);
        for (uint64_t i = 0; i < n; i++) {
            int32_t fd; int16_t ev, rev = 0;
            uint32_t gen;
            memcpy(&fd, pf + i * 8, 4);
            memcpy(&ev, pf + i * 8 + 4, 2);
            if (fd >= 0) {
                uint32_t rd = ready_of(lp, fd, &gen);
                rev = (int16_t)(rd & ((uint16_t)ev | POLLERR_L | POLLHUP_L | POLLNVAL_L));
            }
            memcpy(pf + i * 8 + 6, &rev, 2);
            if (rev) got++;
        }
        if (got || ms_left(deadline) == 0) {
            spin_unlock_irqrestore(&lp->io_lock, fl);
            r = got;
            break;
        }
        me = wait_prepare(lp);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, ms_left(deadline))) != 0) break;
    }
    if (r >= 0 && n && lx_put_user(ufds, pf, n * 8)) r = -L_EFAULT;
    kfree(pf);
    return r;
}

int64_t lx_select(struct linux_proc *lp, uint64_t n, uint64_t rd, uint64_t wr, uint64_t ex, int64_t ms)
{
    uint64_t in[3][16], out[3][16], fl, deadline = deadline_of(ms);
    uint64_t sets[3] = { rd, wr, ex };
    uint64_t bytes;
    int64_t r;

    if (!lp) return -L_ENOMEM;
    if (n > 1024) return -L_EINVAL;
    if (n > LINUX_FD_MAX) n = LINUX_FD_MAX;
    bytes = (n + 63) / 64 * 8;
    memset(in, 0, sizeof in);
    for (int s = 0; s < 3; s++)
        if (sets[s] && bytes && lx_get_user(in[s], sets[s], bytes)) return -L_EFAULT;
    for (;;) {
        struct linux_thr *me;
        int64_t got = 0;
        memset(out, 0, sizeof out);
        spin_lock_irqsave(&lp->io_lock, &fl);
        for (uint64_t fd = 0; fd < n; fd++) {
            uint64_t bit = 1ull << (fd % 64), w = fd / 64;
            uint32_t gen, m;
            if (!((in[0][w] | in[1][w] | in[2][w]) & bit)) continue;
            m = ready_of(lp, (int)fd, &gen);
            if (m & POLLNVAL_L) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EBADF; }
            if ((in[0][w] & bit) && (m & (POLLIN_L | POLLHUP_L | POLLERR_L))) { out[0][w] |= bit; got++; }
            if ((in[1][w] & bit) && (m & (POLLOUT_L | POLLERR_L))) { out[1][w] |= bit; got++; }
        }
        if (got || ms_left(deadline) == 0) { spin_unlock_irqrestore(&lp->io_lock, fl); r = got; break; }
        me = wait_prepare(lp);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, ms_left(deadline))) != 0) return r;
    }
    for (int s = 0; s < 3; s++)
        if (sets[s] && bytes && lx_put_user(sets[s], out[s], bytes)) return -L_EFAULT;
    return r;
}

/* ---- epoll ---------------------------------------------------------------- */

int64_t lx_epoll_create(struct linux_proc *lp, uint64_t flags)
{
    struct epoll *ep;
    int a;
    if (!lp) return -L_ENOMEM;
    if ((a = fd_slot(lp)) < 0) return a;
    if (!(ep = (struct epoll *)kmalloc_zeroed(sizeof *ep))) return -L_ENOMEM;
    ep->o.kind = OBJ_EPOLL; ep->o.refs = 1;
    fd_set_obj(&lp->fd[a], LFD_EPOLL, ep, 0, flags, "anon_inode:[eventpoll]");
    return a;
}

int64_t lx_epoll_ctl(struct linux_proc *lp, uint64_t epfd, uint64_t op, uint64_t fd, uint64_t uev)
{
    struct epoll *ep;
    uint8_t e[12];
    uint32_t events = 0;
    uint64_t data = 0, fl;
    int i, slot = -1;

    if (!lp || epfd >= LINUX_FD_MAX || lp->fd[epfd].kind != LFD_EPOLL) return -L_EBADF;
    if (fd >= LINUX_FD_MAX || lp->fd[fd].kind == LFD_NONE) return -L_EBADF;
    if (fd == epfd) return -L_EINVAL;
    if (lp->fd[fd].kind == LFD_FILE || lp->fd[fd].kind == LFD_DIR) return -L_EPERM;
    if (op != 2) {
        if (lx_get_user(e, uev, 12)) return -L_EFAULT;
        memcpy(&events, e, 4);
        memcpy(&data, e + 4, 8);
    }
    ep = (struct epoll *)lp->fd[epfd].obj;
    spin_lock_irqsave(&lp->io_lock, &fl);
    for (i = 0; i < EPOLL_ITEMS; i++) {
        if (ep->it[i].used && ep->it[i].fd == (int)fd) break;
        if (!ep->it[i].used && slot < 0) slot = i;
    }
    if (op == 1) {                                      /* ADD */
        if (i < EPOLL_ITEMS) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EEXIST; }
        if (slot < 0) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_ENOMEM; }
        ep->it[slot] = (struct epitem){ (int)fd, events, data, 0, 1, 0 };
    } else if (i >= EPOLL_ITEMS) {
        spin_unlock_irqrestore(&lp->io_lock, fl);
        return -L_ENOENT;
    } else if (op == 2) {                               /* DEL */
        ep->it[i].used = 0;
    } else if (op == 3) {                               /* MOD */
        ep->it[i].events = events;
        ep->it[i].data = data;
        ep->it[i].off = 0;
        ep->it[i].seen = 0;
    } else {
        spin_unlock_irqrestore(&lp->io_lock, fl);
        return -L_EINVAL;
    }
    ep->o.gen++;
    notify_locked(lp);
    spin_unlock_irqrestore(&lp->io_lock, fl);
    return 0;
}

int64_t lx_epoll_wait(struct linux_proc *lp, uint64_t epfd, uint64_t uevs, uint64_t max, int64_t ms)
{
    struct epoll *ep;
    uint64_t fl, deadline = deadline_of(ms);
    int64_t r;

    if (!lp || epfd >= LINUX_FD_MAX || lp->fd[epfd].kind != LFD_EPOLL) return -L_EBADF;
    if ((int64_t)max <= 0) return -L_EINVAL;
    ep = (struct epoll *)lp->fd[epfd].obj;
    for (;;) {
        struct linux_thr *me;
        int64_t n = 0;
        spin_lock_irqsave(&lp->io_lock, &fl);
        (void)epoll_ready(lp, ep, 1, uevs, max, &n);
        if (n || ms_left(deadline) == 0) { spin_unlock_irqrestore(&lp->io_lock, fl); return n; }
        me = wait_prepare(lp);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, ms_left(deadline))) != 0) return r;
    }
}
