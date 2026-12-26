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
 * keep each message whole (its length is stored before it). Descriptors sent
 * with SCM_RIGHTS wait beside the pipe, each batch at the byte it came with.
 *
 * The other side of a pipe can be FarfaOS itself (linux_host_*): that is how
 * the Chromium application talks to the browser it runs.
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
#define EPOLL_ITEMS    256
#define L_EAFNOSUPPORT 97
#define L_EPROTONOSUPPORT 93

/* Descriptors on their way, with the byte of the stream they came with. */
struct fdpkt {
    struct fdpkt   *next;
    uint64_t        at;
    int             n;
    struct linux_fd fd[];
};

struct pipe {
    struct lx_obj o;
    int        readers, writers;
    int        msg;                 /* messages kept whole */
    uint8_t   *buf;
    uint32_t   head, count;
    uint64_t   rpos, wpos;          /* bytes read and written since the start */
    struct fdpkt *pkt, **pkt_end;
};

struct efd {
    struct lx_obj o;
    uint64_t   count;
    int        sem;
};

struct sock {
    struct lx_obj o;
    struct pipe *rx, *tx;
    int         rd_shut, wr_shut;
};

struct epitem { int fd; uint32_t events; uint64_t data; uint32_t seen; uint8_t used, off; void *obj; };
struct epoll {
    struct lx_obj o;
    struct epitem it[EPOLL_ITEMS];
};

void lx_io_init(struct linux_proc *lp)
{
    lp->io_lock = (spinlock_t)SPINLOCK_INIT;
    for (int i = 0; i < LINUX_THR_MAX; i++)
        event_init(&lp->thr[i].io_ev, "linux_io", EVENT_AUTO_RESET, 0);
}

/* ---- waiting -------------------------------------------------------------- */

/* Wake the threads that wait for `o` (NULL: every one). A thread that waits
 * for many things, or for one that is not an object, is woken for any. */
static void notify_locked(struct linux_proc *lp, const void *o)
{
    for (int i = 0; i < LINUX_THR_MAX; i++) {
        struct linux_thr *w = &lp->thr[i];
        int hit = !o || w->io_nobj <= 0;
        if (!w->io_wait) continue;
        for (int k = 0; !hit && k < w->io_nobj; k++) hit = w->io_obj[k] == o;
        if (!hit) continue;
        w->io_wait = 0;
        event_set(&w->io_ev);
    }
}

void lx_io_notify(struct linux_proc *lp)
{
    uint64_t f;
    if (!lp) return;
    spin_lock_irqsave(&lp->io_lock, &f);
    notify_locked(lp, NULL);
    spin_unlock_irqrestore(&lp->io_lock, f);
}

void lx_io_notify_obj(struct linux_proc *lp, const void *o)
{
    uint64_t f;
    spin_lock_irqsave(&lp->io_lock, &f);
    notify_locked(lp, o);
    spin_unlock_irqrestore(&lp->io_lock, f);
}

static void wait_on(struct linux_thr *me, const void *o)
{
    if (me->io_nobj < 0) return;
    if (!o || me->io_nobj == LX_WAIT_OBJS) { me->io_nobj = -1; return; }
    me->io_obj[me->io_nobj++] = o;
}

/* Register the calling thread as waiting for `o` and what wait_on adds
 * (io_lock held). */
static struct linux_thr *wait_prepare(struct linux_proc *lp, const void *o)
{
    int i = lx_thread_index();
    struct linux_thr *me = &lp->thr[i];
    me->io_nobj = 0;
    wait_on(me, o);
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

int lx_wait_obj(struct linux_proc *lp, const void *o, uint32_t gen, int64_t ms)
{
    struct linux_thr *me;
    uint64_t f;
    spin_lock_irqsave(&lp->io_lock, &f);
    if (__atomic_load_n(&((const struct lx_obj *)o)->gen, __ATOMIC_ACQUIRE) != gen) {
        spin_unlock_irqrestore(&lp->io_lock, f);
        return 0;
    }
    me = wait_prepare(lp, o);
    spin_unlock_irqrestore(&lp->io_lock, f);
    return wait_block(lp, me, ms);
}

/* What changes when descriptor f does. */
static void wait_on_fd(struct linux_thr *me, const struct linux_fd *f)
{
    if (f->kind == LFD_SOCK) {
        wait_on(me, ((struct sock *)f->obj)->rx);
        wait_on(me, ((struct sock *)f->obj)->tx);
    } else if (f->kind == LFD_PIPE || f->kind == LFD_EVENTFD || f->kind == LFD_INET) {
        wait_on(me, f->obj);
    } else {
        wait_on(me, NULL);
    }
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
    p->pkt_end = &p->pkt;
    return p;
}

static void pipe_put(struct pipe *p)
{
    if (--p->o.refs > 0) return;
    /* Descriptors nobody took: their files close with the process. */
    kfree(p->buf);
    kfree(p);
}

void lx_obj_ref(struct linux_fd *f)
{
    struct lx_obj *o = (struct lx_obj *)f->obj;
    if (!o) return;
    o->refs++;
    if (o->kind == OBJ_PIPE) {
        if (f->end) ((struct pipe *)o)->writers++;
        else ((struct pipe *)o)->readers++;
    }
}

static void unref_locked(struct lx_obj *o, int end)
{
    if (o->kind == OBJ_PIPE) {
        struct pipe *p = (struct pipe *)o;
        if (end) p->writers--;
        else p->readers--;
        p->o.gen++;
        pipe_put(p);
    } else if (o->kind == OBJ_SOCK) {
        struct sock *s = (struct sock *)o;
        if (--s->o.refs == 0) {
            if (!s->rd_shut) s->rx->readers--;
            if (!s->wr_shut) s->tx->writers--;
            s->rx->o.gen++;
            s->tx->o.gen++;
            pipe_put(s->rx);
            pipe_put(s->tx);
            kfree(s);
        }
    } else if (--o->refs == 0) {
        if (o->kind == OBJ_INET) lx_inet_free(o);
        else kfree(o);
    }
}

void lx_obj_unref(struct linux_proc *lp, struct linux_fd *f)
{
    struct lx_obj *o = (struct lx_obj *)f->obj;
    uint64_t fl;
    if (!o) return;
    spin_lock_irqsave(&lp->io_lock, &fl);
    f->obj = NULL;
    unref_locked(o, f->end);
    notify_locked(lp, NULL);
    spin_unlock_irqrestore(&lp->io_lock, fl);
}

void lx_fd_set_obj(struct linux_fd *f, int kind, void *object, int end, uint64_t flags, const char *path)
{
    memset((uint8_t *)f + 1, 0, sizeof *f - 1);
    f->obj = object;
    f->end = (uint8_t)end;
    f->flags = (uint32_t)(flags & O_NONBLOCK_L) | (kind == LFD_PIPE ? (uint32_t)end : 2u);
    f->cloexec = (flags & 0x80000) != 0;
    strlcpy(f->path, path, sizeof f->path);
    __atomic_store_n(&f->kind, (uint8_t)kind, __ATOMIC_RELEASE);
}

int64_t lx_pipe2(struct linux_proc *lp, uint64_t ufds, uint64_t flags)
{
    struct pipe *p;
    int a, b;
    int32_t fds[2];
    if (!lp) return -L_ENOMEM;
    if (flags & ~0x84800ull) return -L_EINVAL;
    if ((a = lx_fd_new(lp, 0)) < 0) return a;
    if ((b = lx_fd_new(lp, 0)) < 0) { lp->fd[a].kind = LFD_NONE; return b; }
    if (!(p = pipe_new(0))) { lp->fd[a].kind = lp->fd[b].kind = LFD_NONE; return -L_ENOMEM; }
    p->o.refs = 2; p->readers = 1; p->writers = 1;
    lx_fd_set_obj(&lp->fd[a], LFD_PIPE, p, 0, flags, "pipe:");
    lx_fd_set_obj(&lp->fd[b], LFD_PIPE, p, 1, flags, "pipe:");
    fds[0] = a; fds[1] = b;
    if (lx_put_user(ufds, fds, sizeof fds)) {
        (void)lx_close(lp, (uint64_t)a);
        (void)lx_close(lp, (uint64_t)b);
        return -L_EFAULT;
    }
    return 0;
}

int64_t lx_eventfd2(struct linux_proc *lp, uint64_t init, uint64_t flags)
{
    struct efd *e;
    int a;
    if (!lp) return -L_ENOMEM;
    if (flags & ~0x80801ull) return -L_EINVAL;            /* how a program learns which exist */
    if ((a = lx_fd_new(lp, 0)) < 0) return a;
    if (!(e = (struct efd *)kmalloc_zeroed(sizeof *e))) { lp->fd[a].kind = LFD_NONE; return -L_ENOMEM; }
    e->o.kind = OBJ_EFD; e->o.refs = 1;
    e->count = (uint32_t)init;
    e->sem = (flags & 1) != 0;
    lx_fd_set_obj(&lp->fd[a], LFD_EVENTFD, e, 0, flags, "anon_inode:[eventfd]");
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
    if ((a = lx_fd_new(lp, 0)) < 0) return a;
    if ((b = lx_fd_new(lp, 0)) < 0) { lp->fd[a].kind = LFD_NONE; return b; }
    p0 = pipe_new(msg); p1 = pipe_new(msg);
    s0 = (struct sock *)kmalloc_zeroed(sizeof *s0);
    s1 = (struct sock *)kmalloc_zeroed(sizeof *s1);
    if (!p0 || !p1 || !s0 || !s1) {
        if (p0) { kfree(p0->buf); kfree(p0); }
        if (p1) { kfree(p1->buf); kfree(p1); }
        kfree(s0); kfree(s1);
        lp->fd[a].kind = lp->fd[b].kind = LFD_NONE;
        return -L_ENOMEM;
    }
    /* s0 reads p0 and writes p1; s1 the other way */
    p0->o.refs = 2; p0->readers = 1; p0->writers = 1;
    p1->o.refs = 2; p1->readers = 1; p1->writers = 1;
    s0->o.kind = s1->o.kind = OBJ_SOCK;
    s0->o.refs = s1->o.refs = 1;
    s0->rx = p0; s0->tx = p1;
    s1->rx = p1; s1->tx = p0;
    lx_fd_set_obj(&lp->fd[a], LFD_SOCK, s0, 0, type, "socket:");
    lx_fd_set_obj(&lp->fd[b], LFD_SOCK, s1, 0, type, "socket:");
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
        p->rpos += run;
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
        p->wpos += run;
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

/* Up to len bytes of p into k, with the descriptors that came with the first of
 * them. 0 at the end of the stream, -L_EAGAIN, -L_EINTR_V. */
static int64_t pipe_recv(struct linux_proc *lp, struct pipe *p, uint8_t *k, uint32_t len, int nonblock, int peek,
                         struct fdpkt **got)
{
    uint64_t fl;
    for (;;) {
        struct linux_thr *me;
        int r;
        spin_lock_irqsave(&lp->io_lock, &fl);
        if (p->count) {
            uint32_t n, head = p->head, count = p->count;
            uint64_t rpos = p->rpos;
            struct fdpkt *pk = p->pkt;
            if (pk && pk->at == p->rpos) {                 /* with this message */
                if (got && !peek) {
                    p->pkt = pk->next;
                    if (!p->pkt) p->pkt_end = &p->pkt;
                    *got = pk;
                }
                pk = pk->next;
            }
            if (p->msg) {
                uint32_t m;
                (void)ring_take(p, (uint8_t *)&m, 4);
                n = ring_take(p, k, m < len ? m : len);
                for (uint32_t left = m - n; left;) {        /* the rest of a message too long is lost */
                    uint8_t junk[64];
                    left -= ring_take(p, junk, left > sizeof junk ? (uint32_t)sizeof junk : left);
                }
            } else {
                if (pk && pk->at - p->rpos < len) len = (uint32_t)(pk->at - p->rpos);  /* not past the next ones */
                n = ring_take(p, k, len);
            }
            if (peek) {
                p->head = head; p->count = count; p->rpos = rpos;
            } else {
                p->o.gen++;
                notify_locked(lp, p);
            }
            spin_unlock_irqrestore(&lp->io_lock, fl);
            return n;
        }
        if (p->writers == 0) { spin_unlock_irqrestore(&lp->io_lock, fl); return 0; }
        if (nonblock) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EAGAIN; }
        me = wait_prepare(lp, p);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, -1)) != 0) return r;
    }
}

/* k[0..len) into p, with pk's descriptors at its first byte (taken when any
 * byte goes in). The bytes taken, -L_EPIPE, -L_EAGAIN or -L_EINTR_V. */
static int64_t pipe_send(struct linux_proc *lp, struct pipe *p, const uint8_t *k, uint32_t len, int nonblock,
                         struct fdpkt **pk)
{
    uint64_t fl;
    uint32_t done = 0;
    if (p->msg && len + 4 > PIPE_CAP) return -L_EINVAL;
    for (;;) {
        struct linux_thr *me;
        uint32_t room, n = len - done;
        int r;
        spin_lock_irqsave(&lp->io_lock, &fl);
        if (p->readers == 0) { spin_unlock_irqrestore(&lp->io_lock, fl); return done ? (int64_t)done : -L_EPIPE; }
        room = PIPE_CAP - p->count;
        if (p->msg ? room >= len + 4 : room > 0) {
            if (pk && *pk) {
                (*pk)->at = p->wpos;
                (*pk)->next = NULL;
                *p->pkt_end = *pk;
                p->pkt_end = &(*pk)->next;
                *pk = NULL;
            }
            if (p->msg) ring_put(p, (const uint8_t *)&len, 4);
            if (n > room) n = room;
            ring_put(p, k + done, n);
            done += n;
            p->o.gen++;
            notify_locked(lp, p);
        }
        if (done == len) { spin_unlock_irqrestore(&lp->io_lock, fl); return done; }
        if (nonblock) { spin_unlock_irqrestore(&lp->io_lock, fl); return done ? (int64_t)done : -L_EAGAIN; }
        me = wait_prepare(lp, p);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, -1)) != 0) return done ? (int64_t)done : r;
    }
}

#define IO_BUF 65536u

int64_t lx_io_recv(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len, uint64_t flags)
{
    uint8_t *k;
    int64_t r;
    if (len > IO_BUF) len = IO_BUF;
    if (!(k = (uint8_t *)kmalloc((uint32_t)len + 1))) return -L_ENOMEM;
    r = pipe_recv(lp, rx_of(f), k, (uint32_t)len, (f->flags & O_NONBLOCK_L) || (flags & 0x40), (flags & 2) != 0, NULL);
    if (r > 0 && lx_put_user(buf, k, (uint64_t)r)) r = -L_EFAULT;
    kfree(k);
    return r;
}

int64_t lx_io_send(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len, uint64_t flags)
{
    uint8_t *k;
    int64_t r;
    if (len > IO_BUF && tx_of(f)->msg) return -L_EINVAL;
    if (len > IO_BUF) len = IO_BUF;
    if (!(k = (uint8_t *)kmalloc((uint32_t)len + 1))) return -L_ENOMEM;
    r = lx_get_user(k, buf, len) ? -L_EFAULT :
        pipe_send(lp, tx_of(f), k, (uint32_t)len, (f->flags & O_NONBLOCK_L) || (flags & 0x40), NULL);
    kfree(k);
    if (r == -L_EPIPE && !(flags & 0x4000)) (void)lx_kill(lp, 0, 13);
    return r;
}

uint32_t lx_io_avail(struct linux_fd *f)
{
    struct pipe *p = rx_of(f);
    return p ? p->count : 0;
}

int64_t lx_io_read(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len)
{
    uint8_t *k;
    uint64_t fl;
    int64_t r;
    int nb = (f->flags & O_NONBLOCK_L) != 0;

    if (f->kind == LFD_EVENTFD) {
        struct efd *e = (struct efd *)f->obj;
        if (len < 8) return -L_EINVAL;
        for (;;) {
            struct linux_thr *me;
            spin_lock_irqsave(&lp->io_lock, &fl);
            if (e->count) {
                uint64_t v = e->sem ? 1 : e->count;
                e->count -= v;
                e->o.gen++;
                notify_locked(lp, e);
                spin_unlock_irqrestore(&lp->io_lock, fl);
                return lx_put_user(buf, &v, 8) ? -L_EFAULT : 8;
            }
            if (nb) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EAGAIN; }
            me = wait_prepare(lp, e);
            spin_unlock_irqrestore(&lp->io_lock, fl);
            if ((r = wait_block(lp, me, -1)) != 0) return r;
        }
    }
    if (f->kind == LFD_EPOLL) return -L_EINVAL;
    if (!rx_of(f)) return -L_EBADF;
    if (!len) return 0;
    if (len > IO_BUF) len = IO_BUF;
    if (!(k = (uint8_t *)kmalloc((uint32_t)len))) return -L_ENOMEM;
    r = pipe_recv(lp, rx_of(f), k, (uint32_t)len, nb, 0, NULL);
    if (r > 0 && lx_put_user(buf, k, (uint64_t)r)) r = -L_EFAULT;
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
        notify_locked(lp, e);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        return 8;
    }
    if (!(p = tx_of(f))) return -L_EBADF;
    if (!len && !p->msg) return 0;
    if (p->msg && len + 4 > PIPE_CAP) return -L_EINVAL;
    if (!(k = (uint8_t *)kmalloc(len < IO_BUF ? (uint32_t)len + 1 : IO_BUF))) return -L_ENOMEM;
    do {
        uint32_t n = (uint32_t)(len - done > IO_BUF ? IO_BUF : len - done);
        if (lx_get_user(k, buf + done, n)) { r = -L_EFAULT; break; }
        r = pipe_send(lp, p, k, n, (f->flags & O_NONBLOCK_L) != 0, NULL);
        if (r < 0) break;
        done += (uint64_t)r;
        if ((uint32_t)r < n) break;
    } while (done < len);
    kfree(k);
    if (done) return (int64_t)done;
    if (r == -L_EPIPE) (void)lx_kill(lp, 0, 13);          /* SIGPIPE */
    return r;
}

/* ---- sendmsg, recvmsg ----------------------------------------------------- */

struct msghdr64 {
    uint64_t name;
    uint32_t namelen, pad;
    uint64_t iov, iovlen, control, controllen;
    int32_t  flags, pad2;
};
#define MSG_PEEK_L     2
#define MSG_CTRUNC_L   8
#define MSG_DONTWAIT_L 0x40
#define MSG_NOSIGNAL_L 0x4000
#define MSG_CMSG_CLOEXEC_L 0x40000000
#define PASS_MAX 64

/* The iovs of a message, in or out of k (cap bytes). The bytes, or -errno. */
static int64_t iov_copy(const struct msghdr64 *m, uint8_t *k, uint32_t cap, int out)
{
    uint64_t done = 0;
    if (m->iovlen > 1024) return -L_EINVAL;
    for (uint64_t i = 0; i < m->iovlen && done < cap; i++) {
        uint64_t v[2];
        if (lx_get_user(v, m->iov + i * 16, 16)) return -L_EFAULT;
        if (v[1] > cap - done) v[1] = cap - done;
        if (!v[1]) continue;
        if (out ? lx_put_user(v[0], k + done, v[1]) : lx_get_user(k + done, v[0], v[1])) return -L_EFAULT;
        done += v[1];
    }
    return (int64_t)done;
}

static int64_t iov_total(const struct msghdr64 *m)
{
    uint64_t t = 0;
    if (m->iovlen > 1024) return -L_EINVAL;
    for (uint64_t i = 0; i < m->iovlen; i++) {
        uint64_t v[2];
        if (lx_get_user(v, m->iov + i * 16, 16)) return -L_EFAULT;
        t += v[1];
        if (t > IO_BUF) return IO_BUF;
    }
    return (int64_t)t;
}

int64_t lx_sendmsg(struct linux_proc *lp, uint64_t fd, uint64_t umsg, uint64_t flags)
{
    struct linux_fd *f = lx_fd(lp, fd);
    struct msghdr64 m;
    struct fdpkt *pk = NULL;
    uint8_t *k;
    int64_t n, r;

    if (!f) return -L_EBADF;
    if (lx_get_user(&m, umsg, sizeof m)) return -L_EFAULT;
    if ((n = iov_total(&m)) < 0) return n;
    if (!(k = (uint8_t *)kmalloc((uint32_t)n + 1))) return -L_ENOMEM;
    if ((r = iov_copy(&m, k, (uint32_t)n, 0)) < 0) { kfree(k); return r; }
    if (f->kind == LFD_INET) {
        r = lx_inet_send_k(lp, f, k, (uint32_t)n, flags, m.name, m.namelen);
        kfree(k);
        return r;
    }
    if (f->kind != LFD_SOCK) { kfree(k); return -L_ENOTSOCK; }
    if (m.control && m.controllen >= 16) {                /* cmsghdr: len 8, level 4, type 4, then the fds */
        uint64_t clen;
        int32_t lt[2], fds[PASS_MAX];
        if (lx_get_user(&clen, m.control, 8) || lx_get_user(lt, m.control + 8, 8)) { kfree(k); return -L_EFAULT; }
        if (lt[0] == 1 && lt[1] == 1 && clen > 16 && clen <= m.controllen) {      /* SOL_SOCKET, SCM_RIGHTS */
            int c = (int)((clen - 16) / 4);
            if (c > PASS_MAX) { kfree(k); return -L_EINVAL; }
            if (lx_get_user(fds, m.control + 16, (uint64_t)c * 4)) { kfree(k); return -L_EFAULT; }
            pk = (struct fdpkt *)kmalloc_zeroed(sizeof *pk + (uint32_t)c * sizeof pk->fd[0]);
            if (!pk) { kfree(k); return -L_ENOMEM; }
            for (int i = 0; i < c; i++) {
                struct linux_fd *g = lx_fd(lp, (uint64_t)(uint32_t)fds[i]);
                if (!g) { r = -L_EBADF; goto drop; }
                pk->fd[pk->n] = *g;
                pk->fd[pk->n].text = NULL;
                if (g->kind == LFD_DIR || g->kind == LFD_TEXT) pk->fd[pk->n].kind = LFD_NULL, pk->fd[pk->n].node = NULL;
                if (g->obj) lx_obj_ref(&pk->fd[pk->n]);
                if (g->file) lx_file_get(g->file);
                pk->n++;
            }
        }
    }
    r = pipe_send(lp, tx_of(f), k, (uint32_t)n, (f->flags & O_NONBLOCK_L) || (flags & MSG_DONTWAIT_L), &pk);
    if (r == -L_EPIPE && !(flags & MSG_NOSIGNAL_L)) (void)lx_kill(lp, 0, 13);
drop:
    if (pk) {                                             /* not sent: ours to let go */
        for (int i = 0; i < pk->n; i++) {
            if (pk->fd[i].obj) lx_obj_unref(lp, &pk->fd[i]);
            if (pk->fd[i].file) lx_file_put(pk->fd[i].file);
        }
        kfree(pk);
    }
    kfree(k);
    return r;
}

int64_t lx_recvmsg(struct linux_proc *lp, uint64_t fd, uint64_t umsg, uint64_t flags)
{
    struct linux_fd *f = lx_fd(lp, fd);
    struct msghdr64 m;
    struct fdpkt *pk = NULL;
    uint8_t *k;
    uint64_t ctl = 0;
    int64_t n, r;

    if (!f) return -L_EBADF;
    if (lx_get_user(&m, umsg, sizeof m)) return -L_EFAULT;
    if ((n = iov_total(&m)) < 0) return n;
    if (!(k = (uint8_t *)kmalloc((uint32_t)n + 1))) return -L_ENOMEM;
    m.flags = 0;
    if (f->kind == LFD_INET) {
        uint8_t from[16];
        uint32_t fl = 0;
        r = lx_inet_recv_k(lp, f, k, (uint32_t)n, flags, from, &fl);
        if (r >= 0 && m.name && fl) {
            if (m.namelen > fl) m.namelen = fl;
            if (lx_put_user(m.name, from, m.namelen)) r = -L_EFAULT;
        } else {
            m.namelen = 0;
        }
    } else if (f->kind == LFD_SOCK) {
        r = pipe_recv(lp, rx_of(f), k, (uint32_t)n, (f->flags & O_NONBLOCK_L) || (flags & MSG_DONTWAIT_L),
                      (flags & MSG_PEEK_L) != 0, &pk);
        m.namelen = 0;
    } else {
        kfree(k);
        return -L_ENOTSOCK;
    }
    if (r > 0 && iov_copy(&m, k, (uint32_t)r, 1) < 0) r = -L_EFAULT;
    kfree(k);
    if (pk) {
        int32_t fds[PASS_MAX];
        int c = 0;
        for (int i = 0; i < pk->n; i++) {
            struct linux_fd in = pk->fd[i];
            int slot = m.control && 16 + ((uint64_t)c + 1) * 4 <= m.controllen ? lx_fd_new(lp, 0) : -1;
            if (slot < 0) {
                m.flags |= MSG_CTRUNC_L;
                if (in.obj) lx_obj_unref(lp, &in);
                if (in.file) lx_file_put(in.file);
                continue;
            }
            uint8_t kind = in.kind;
            in.kind = LFD_RESERVED;
            in.cloexec = (flags & MSG_CMSG_CLOEXEC_L) != 0;
            lp->fd[slot] = in;
            __atomic_store_n(&lp->fd[slot].kind, kind, __ATOMIC_RELEASE);
            fds[c++] = slot;
        }
        if (c) {
            uint64_t clen = 16 + (uint64_t)c * 4;
            int32_t lt[2] = { 1, 1 };
            (void)lx_put_user(m.control, &clen, 8);
            (void)lx_put_user(m.control + 8, lt, 8);
            (void)lx_put_user(m.control + 16, fds, (uint64_t)c * 4);
            ctl = (clen + 7) & ~7ull;
            if (ctl > m.controllen) ctl = m.controllen;
        }
        kfree(pk);
    }
    if (r >= 0) {
        m.controllen = ctl;
        if (lx_put_user(umsg, &m, sizeof m)) r = -L_EFAULT;
    }
    return r;
}

/* shutdown(2) of a socketpair's end. */
int64_t lx_sock_shutdown(struct linux_proc *lp, struct linux_fd *f, uint64_t how)
{
    struct sock *s = (struct sock *)f->obj;
    uint64_t fl;
    spin_lock_irqsave(&lp->io_lock, &fl);
    if ((how == 0 || how == 2) && !s->rd_shut) { s->rd_shut = 1; s->rx->readers--; s->rx->o.gen++; }
    if ((how == 1 || how == 2) && !s->wr_shut) { s->wr_shut = 1; s->tx->writers--; s->tx->o.gen++; }
    notify_locked(lp, NULL);
    spin_unlock_irqrestore(&lp->io_lock, fl);
    return 0;
}

/* ---- FarfaOS at the other end --------------------------------------------- */

/* Two pipes on the program's descriptors 3 (it reads) and 4 (it writes), the
 * other ends FarfaOS's. */
int lx_host_open(struct linux_proc *lp)
{
    struct pipe *in = pipe_new(0), *out = pipe_new(0);
    if (!in || !out) return -L_ENOMEM;                    /* the program does not start */
    in->o.refs = 2; in->readers = 1; in->writers = 1;
    out->o.refs = 2; out->readers = 1; out->writers = 1;
    lx_fd_set_obj(&lp->fd[3], LFD_PIPE, in, 0, 0, "pipe:");
    lx_fd_set_obj(&lp->fd[4], LFD_PIPE, out, 1, 0, "pipe:");
    lp->host_in = in;
    lp->host_out = out;
    return 0;
}

void lx_host_close(struct linux_proc *lp)
{
    uint64_t fl;
    struct pipe *in = (struct pipe *)lp->host_in, *out = (struct pipe *)lp->host_out;
    if (!in) return;
    spin_lock_irqsave(&lp->io_lock, &fl);
    lp->host_in = lp->host_out = NULL;
    unref_locked(&in->o, 1);
    unref_locked(&out->o, 0);
    spin_unlock_irqrestore(&lp->io_lock, fl);
}

int lx_host_send(struct linux_proc *lp, const uint8_t *k, uint32_t n)
{
    struct pipe *p = (struct pipe *)lp->host_in;
    uint64_t fl;
    uint32_t room;
    if (!p) return -L_EPIPE;
    spin_lock_irqsave(&lp->io_lock, &fl);
    room = p->readers ? PIPE_CAP - p->count : 0;
    if (!p->readers) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EPIPE; }
    if (n > room) n = room;
    ring_put(p, k, n);
    if (n) { p->o.gen++; notify_locked(lp, p); }
    spin_unlock_irqrestore(&lp->io_lock, fl);
    return (int)n;
}

int lx_host_recv(struct linux_proc *lp, uint8_t *k, uint32_t n)
{
    struct pipe *p = (struct pipe *)lp->host_out;
    uint64_t fl;
    if (!p) return -L_EPIPE;
    spin_lock_irqsave(&lp->io_lock, &fl);
    if (!p->count && !p->writers) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EPIPE; }
    n = ring_take(p, k, n);
    if (n) { p->o.gen++; notify_locked(lp, p); }
    spin_unlock_irqrestore(&lp->io_lock, fl);
    return (int)n;
}

/* ---- readiness ------------------------------------------------------------ */

/* What fd is ready for, POLL* bits (io_lock held), and its object's change
 * count in *gen. */
static uint32_t ready_of(struct linux_proc *lp, int fd, uint32_t *gen);

static uint32_t epoll_ready(struct linux_proc *lp, struct epoll *ep, int report, uint8_t *out, uint64_t max,
                            int64_t *n)
{
    uint32_t any = 0;
    for (int i = 0; i < EPOLL_ITEMS; i++) {
        struct epitem *it = &ep->it[i];
        uint32_t gen = 0, rd, ev;
        if (!it->used || it->off) continue;
        if (!lx_fd(lp, (uint64_t)it->fd) || lp->fd[it->fd].obj != it->obj) {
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
        memcpy(out + (uint64_t)*n * 12, &ev, 4);
        memcpy(out + (uint64_t)*n * 12 + 4, &it->data, 8);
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
    if (!(f = lx_fd(lp, (uint64_t)(int64_t)fd))) return POLLNVAL_L;
    switch (f->kind) {
    case LFD_CONSOLE: return POLLOUT_L | POLLWRNORM_L;
    case LFD_EVENTFD: {
        struct efd *e = (struct efd *)f->obj;
        *gen = e->o.gen;
        return (e->count ? POLLIN_L | POLLRDNORM_L : 0) | POLLOUT_L | POLLWRNORM_L;
    }
    case LFD_INET: return lx_inet_ready(f->obj, gen);
    case LFD_EPOLL: {
        int64_t n = 0;
        *gen = ((struct lx_obj *)f->obj)->gen;
        return epoll_ready(lp, (struct epoll *)f->obj, 0, NULL, 0, &n) ? POLLIN_L | POLLRDNORM_L : 0;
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
        me = wait_prepare(lp, NULL);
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
        me = wait_prepare(lp, NULL);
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
    if ((a = lx_fd_new(lp, 0)) < 0) return a;
    if (!(ep = (struct epoll *)kmalloc_zeroed(sizeof *ep))) { lp->fd[a].kind = LFD_NONE; return -L_ENOMEM; }
    ep->o.kind = OBJ_EPOLL; ep->o.refs = 1;
    lx_fd_set_obj(&lp->fd[a], LFD_EPOLL, ep, 0, flags, "anon_inode:[eventpoll]");
    return a;
}

int64_t lx_epoll_ctl(struct linux_proc *lp, uint64_t epfd, uint64_t op, uint64_t fd, uint64_t uev)
{
    struct epoll *ep;
    uint8_t e[12];
    uint32_t events = 0;
    uint64_t data = 0, fl;
    int i, slot = -1;

    if (!lx_fd(lp, epfd) || lp->fd[epfd].kind != LFD_EPOLL || !lx_fd(lp, fd)) return -L_EBADF;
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
        if (ep->it[i].used && ep->it[i].fd == (int)fd && ep->it[i].obj == lp->fd[fd].obj) break;
        if (!ep->it[i].used && slot < 0) slot = i;
    }
    if (op == 1) {                                      /* ADD */
        if (i < EPOLL_ITEMS) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_EEXIST; }
        if (slot < 0) { spin_unlock_irqrestore(&lp->io_lock, fl); return -L_ENOMEM; }
        ep->it[slot] = (struct epitem){ (int)fd, events, data, 0, 1, 0, lp->fd[fd].obj };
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
    notify_locked(lp, ep);
    spin_unlock_irqrestore(&lp->io_lock, fl);
    return 0;
}

int64_t lx_epoll_wait(struct linux_proc *lp, uint64_t epfd, uint64_t uevs, uint64_t max, int64_t ms)
{
    struct epoll *ep;
    struct linux_fd *f = lx_fd(lp, epfd);
    uint8_t ev[32 * 12];
    uint64_t fl, deadline = deadline_of(ms);
    int64_t r;

    if (!f || f->kind != LFD_EPOLL) return -L_EBADF;
    if ((int64_t)max <= 0) return -L_EINVAL;
    if (max > 32) max = 32;
    ep = (struct epoll *)f->obj;
    for (;;) {
        struct linux_thr *me;
        int64_t n = 0;
        spin_lock_irqsave(&lp->io_lock, &fl);
        (void)epoll_ready(lp, ep, 1, ev, max, &n);
        if (n || ms_left(deadline) == 0) {
            spin_unlock_irqrestore(&lp->io_lock, fl);
            return n && lx_put_user(uevs, ev, (uint64_t)n * 12) ? -L_EFAULT : n;
        }
        me = wait_prepare(lp, ep);
        for (int i = 0; i < EPOLL_ITEMS; i++) if (ep->it[i].used) wait_on_fd(me, &lp->fd[ep->it[i].fd]);
        spin_unlock_irqrestore(&lp->io_lock, fl);
        if ((r = wait_block(lp, me, ms_left(deadline))) != 0) return r;
    }
}
