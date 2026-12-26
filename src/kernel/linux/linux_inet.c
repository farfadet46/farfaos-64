/* ============================================================================
 * linux_inet.c -- TCP and UDP sockets of a Linux program
 *
 * AF_INET clients over the kernel's stack: a TCP socket is one of tcp.c's
 * connections, driven without waiting; a UDP one is a local port and a ring of
 * the datagrams it got. Nothing listens. IPv6, netlink and Unix addresses
 * answer EAFNOSUPPORT, which programs take as "not on this machine".
 *
 * Locks: s_lock guards the list of sockets, against the receive path; a
 * process's io_lock is taken inside it. A freed socket leaves the list later
 * (reap), because the last close happens with io_lock held.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/csprng.h"
#include "kernel/errno.h"
#include "kernel/mm/heap.h"
#include "kernel/net/net.h"
#include "kernel/net/tcp.h"
#include "libc/string.h"

#define L_EAFNOSUPPORT 97
#define L_EPROTONOSUPPORT 93
#define L_EOPNOTSUPP   95
#define L_EISCONN     106
#define L_EALREADY    114
#define L_EINPROGRESS 115
#define L_EDESTADDRREQ 89
#define L_EMSGSIZE     90

#define UDP_RING  65536u
#define UDP_MAX   1472u
#define PEEK_MAX  2048u

struct lx_sock {
    struct lx_obj      o;
    struct lx_sock    *next;
    struct linux_proc *lp;
    int                udp;
    int                dead;
    int                tcp;          /* tcp.c's handle, -1 before connect */
    int                err;          /* what SO_ERROR says once */
    uint32_t           rip;          /* network order; 0: not connected */
    uint16_t           rport, lport;
    uint8_t           *peek;         /* TCP: read ahead by MSG_PEEK */
    uint32_t           npeek;
    spinlock_t         q_lock;       /* UDP: the ring */
    uint8_t           *ring;
    uint32_t           head, count;
};

struct dgram { uint32_t len, ip; uint16_t port, pad; };

static DEFINE_SPINLOCK(s_lock);
static struct lx_sock *s_socks;

/* ---- the receive path ----------------------------------------------------- */

static void changed(struct lx_sock *s)
{
    __atomic_add_fetch(&s->o.gen, 1, __ATOMIC_ACQ_REL);
    lx_io_notify_obj(s->lp, s);
}

static void on_tcp(int h)
{
    uint64_t f;
    spin_lock_irqsave(&s_lock, &f);
    for (struct lx_sock *s = s_socks; s; s = s->next)
        if (!s->dead && !s->udp && s->tcp == h) { changed(s); break; }
    spin_unlock_irqrestore(&s_lock, f);
}

static void ring_in(struct lx_sock *s, const void *p, uint32_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) s->ring[(s->head + s->count + i) % UDP_RING] = b[i];
    s->count += n;
}

static void ring_out(struct lx_sock *s, void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (uint32_t i = 0; b && i < n; i++) b[i] = s->ring[(s->head + i) % UDP_RING];
    s->head = (s->head + n) % UDP_RING;
    s->count -= n;
}

static void on_udp(uint32_t ip, uint16_t sport, uint16_t dport, const void *data, uint32_t len)
{
    uint64_t f, q;
    struct dgram d = { len, ip, sport, 0 };
    spin_lock_irqsave(&s_lock, &f);
    for (struct lx_sock *s = s_socks; s; s = s->next) {
        if (s->dead || !s->udp || s->lport != dport) continue;
        if (s->rip && (s->rip != ip || s->rport != sport)) continue;
        spin_lock_irqsave(&s->q_lock, &q);
        if (s->count + sizeof d + len <= UDP_RING) {
            ring_in(s, &d, sizeof d);
            ring_in(s, data, len);
        }
        spin_unlock_irqrestore(&s->q_lock, q);
        changed(s);
        break;
    }
    spin_unlock_irqrestore(&s_lock, f);
}

/* ---- life ----------------------------------------------------------------- */

void lx_inet_free(void *obj) { __atomic_store_n(&((struct lx_sock *)obj)->dead, 1, __ATOMIC_RELEASE); }

void lx_inet_reap(void)
{
    for (;;) {
        struct lx_sock *s, **p;
        uint64_t f;
        spin_lock_irqsave(&s_lock, &f);
        for (p = &s_socks; (s = *p) != NULL && !__atomic_load_n(&s->dead, __ATOMIC_ACQUIRE); p = &s->next) { }
        if (s) *p = s->next;
        spin_unlock_irqrestore(&s_lock, f);
        if (!s) return;
        if (s->tcp >= 0) tcp_close_later(s->tcp);
        kfree(s->ring);
        kfree(s->peek);
        kfree(s);
    }
}

int64_t lx_socket(struct linux_proc *lp, uint64_t domain, uint64_t type, uint64_t proto)
{
    struct lx_sock *s;
    uint64_t f;
    int fd, udp = (type & 0xF) == 2;

    if (!lp) return -L_ENOMEM;
    lx_inet_reap();
    if (domain != 2) return -L_EAFNOSUPPORT;
    if ((type & 0xF) != 1 && !udp) return -L_EPROTONOSUPPORT;
    if (proto && proto != (udp ? 17u : 6u)) return -L_EPROTONOSUPPORT;
    if ((fd = lx_fd_new(lp, 0)) < 0) return fd;
    s = (struct lx_sock *)kmalloc_zeroed(sizeof *s);
    if (s && udp) s->ring = (uint8_t *)kmalloc(UDP_RING);
    if (!s || (udp && !s->ring)) { kfree(s); lp->fd[fd].kind = LFD_NONE; return -L_ENOMEM; }
    s->o.kind = OBJ_INET;
    s->o.refs = 1;
    s->lp = lp;
    s->udp = udp;
    s->tcp = -1;
    s->q_lock = (spinlock_t)SPINLOCK_INIT;
    spin_lock_irqsave(&s_lock, &f);
    s->next = s_socks;
    s_socks = s;
    spin_unlock_irqrestore(&s_lock, f);
    tcp_activity = on_tcp;
    udp_listener = on_udp;
    lx_fd_set_obj(&lp->fd[fd], LFD_INET, s, 0, type & (O_NONBLOCK_L | 0x80000), "socket:");
    return fd;
}

static struct lx_sock *sock_of(struct linux_proc *lp, uint64_t fd, int64_t *err)
{
    struct linux_fd *f = lx_fd(lp, fd);
    *err = !f ? -L_EBADF : f->kind != LFD_INET ? -L_ENOTSOCK : 0;
    return *err ? NULL : (struct lx_sock *)f->obj;
}

/* A sockaddr_in from the program. AF_UNSPEC gives family 0. */
static int get_addr(uint64_t uaddr, uint64_t len, uint16_t *fam, uint32_t *ip, uint16_t *port)
{
    uint8_t a[16];
    memset(a, 0, sizeof a);
    if (len < 2) return -L_EINVAL;
    if (lx_get_user(a, uaddr, len > 16 ? 16 : len)) return -L_EFAULT;
    *fam = (uint16_t)(a[0] | a[1] << 8);
    *port = (uint16_t)(a[2] << 8 | a[3]);
    memcpy(ip, a + 4, 4);
    if (*fam == 2 && len < 16) return -L_EINVAL;
    return 0;
}

static void make_addr(uint8_t a[16], uint32_t ip, uint16_t port)
{
    memset(a, 0, 16);
    a[0] = 2;
    a[2] = (uint8_t)(port >> 8);
    a[3] = (uint8_t)port;
    memcpy(a + 4, &ip, 4);
}

/* A local UDP port nobody of ours has. */
static void take_port(struct lx_sock *s, uint16_t want)
{
    uint64_t f;
    uint16_t p = want;
    if (s->lport) return;
    spin_lock_irqsave(&s_lock, &f);
    for (int tries = 0; tries < 200; tries++) {
        int used = 0;
        if (!p) { csprng_fill(&p, 2); p = (uint16_t)(33000u + p % 16000u); }
        for (struct lx_sock *o = s_socks; o && !used; o = o->next) used = !o->dead && o->udp && o->lport == p;
        if (!used) break;
        p = 0;
    }
    s->lport = p;
    spin_unlock_irqrestore(&s_lock, f);
}

int64_t lx_bind(struct linux_proc *lp, uint64_t fd, uint64_t uaddr, uint64_t len)
{
    int64_t e;
    uint16_t fam, port;
    uint32_t ip;
    struct lx_sock *s = sock_of(lp, fd, &e);
    if (!s) return e;
    if ((e = get_addr(uaddr, len, &fam, &ip, &port)) != 0) return e;
    if (fam != 2) return -L_EAFNOSUPPORT;
    if (s->udp) take_port(s, port);
    return 0;
}

int64_t lx_connect(struct linux_proc *lp, uint64_t fd, uint64_t uaddr, uint64_t len)
{
    int64_t e;
    uint16_t fam, port;
    uint32_t ip;
    struct lx_sock *s = sock_of(lp, fd, &e);
    int h;
    if (!s) return e;
    if ((e = get_addr(uaddr, len, &fam, &ip, &port)) != 0) return e;
    if (s->udp) {
        if (fam == 0) { s->rip = 0; s->rport = 0; return 0; }
        if (fam != 2) return -L_EAFNOSUPPORT;
        if (!net_cfg.configured) return -ENETUNREACH;
        take_port(s, 0);
        s->rport = port;
        s->rip = ip;
        return 0;
    }
    if (fam != 2) return -L_EAFNOSUPPORT;
    if (s->tcp >= 0) {
        uint32_t st = tcp_status(s->tcp, &h);
        return st & TCP_RDY_WAIT ? -L_EALREADY : st & TCP_RDY_ERR ? h : -L_EISCONN;
    }
    if ((ip & 0xFF) == 127) return -ECONNREFUSED;         /* nothing listens here */
    h = tcp_connect_start(ip, port);
    if (h < 0) return h == -ENETDOWN ? -ENETUNREACH : h;
    s->rip = ip;
    s->rport = port;
    __atomic_store_n(&s->tcp, h, __ATOMIC_RELEASE);
    if (lx_fd(lp, fd)->flags & O_NONBLOCK_L) return -L_EINPROGRESS;
    for (;;) {
        uint32_t gen = __atomic_load_n(&s->o.gen, __ATOMIC_ACQUIRE);
        int err;
        uint32_t st = tcp_status(h, &err);
        if (st & TCP_RDY_ERR) return err;
        if (!(st & TCP_RDY_WAIT)) return 0;
        if ((err = lx_wait_obj(lp, s, gen, -1)) != 0) return err;
    }
}

int64_t lx_getname(struct linux_proc *lp, uint64_t fd, uint64_t uaddr, uint64_t ulen, int peer)
{
    uint8_t a[16];
    uint32_t n;
    int64_t e;
    struct linux_fd *f = lx_fd(lp, fd);
    struct lx_sock *s;
    if (f && f->kind == LFD_SOCK) {                        /* a socketpair: AF_UNIX, no name */
        n = 2;
        a[0] = 1; a[1] = 0;
        return lx_put_user(uaddr, a, 2) || lx_put_user(ulen, &n, 4) ? -L_EFAULT : 0;
    }
    if (!(s = sock_of(lp, fd, &e))) return e;
    if (peer && !s->rip) return -ENOTCONN;
    if (peer) make_addr(a, s->rip, s->rport);
    else make_addr(a, s->rip || s->lport ? net_cfg.ip : 0,
                   s->udp ? s->lport : s->tcp >= 0 ? tcp_local_port(s->tcp) : 0);
    if (lx_get_user(&n, ulen, 4)) return -L_EFAULT;
    if (n > 16) n = 16;
    if (lx_put_user(uaddr, a, n)) return -L_EFAULT;
    n = 16;
    return lx_put_user(ulen, &n, 4) ? -L_EFAULT : 0;
}

int64_t lx_getsockopt(struct linux_proc *lp, uint64_t fd, uint64_t level, uint64_t opt, uint64_t val, uint64_t ulen)
{
    struct linux_fd *f = lx_fd(lp, fd);
    int32_t v = 0;
    uint32_t n;
    if (!f) return -L_EBADF;
    if (f->kind != LFD_INET && f->kind != LFD_SOCK) return -L_ENOTSOCK;
    if (level == 1 && opt == 17) {                         /* SO_PEERCRED: ourselves */
        int32_t c[3] = { (int32_t)lx_getpid(), 0, 0 };
        n = 12;
        return lx_put_user(val, c, 12) || lx_put_user(ulen, &n, 4) ? -L_EFAULT : 0;
    }
    if (level == 1 && opt == 3) v = f->kind == LFD_INET && ((struct lx_sock *)f->obj)->udp ? 2 : 1;
    if (level == 1 && (opt == 7 || opt == 8)) v = 212992;  /* SO_SNDBUF, SO_RCVBUF */
    if (level == 1 && opt == 4 && f->kind == LFD_INET) {   /* SO_ERROR */
        struct lx_sock *s = (struct lx_sock *)f->obj;
        int err = 0;
        if (s->tcp >= 0 && (tcp_status(s->tcp, &err) & TCP_RDY_ERR)) v = -err;
    }
    if (lx_get_user(&n, ulen, 4)) return -L_EFAULT;
    if (n > 4) n = 4;
    return lx_put_user(val, &v, n) || lx_put_user(ulen, &n, 4) ? -L_EFAULT : 0;
}

int64_t lx_setsockopt(struct linux_proc *lp, uint64_t fd)
{
    struct linux_fd *f = lx_fd(lp, fd);
    if (!f) return -L_EBADF;
    return f->kind == LFD_INET || f->kind == LFD_SOCK ? 0 : -L_ENOTSOCK;
}

int64_t lx_shutdown(struct linux_proc *lp, uint64_t fd, uint64_t how)
{
    struct linux_fd *f = lx_fd(lp, fd);
    if (!f) return -L_EBADF;
    if (how > 2) return -L_EINVAL;
    if (f->kind == LFD_SOCK) return lx_sock_shutdown(lp, f, how);
    if (f->kind != LFD_INET) return -L_ENOTSOCK;
    return ((struct lx_sock *)f->obj)->rip ? 0 : -ENOTCONN;   /* the FIN goes with the close */
}

/* ---- data ----------------------------------------------------------------- */

int64_t lx_inet_send_k(struct linux_proc *lp, struct linux_fd *f, const uint8_t *k, uint32_t n, uint64_t flags,
                       uint64_t uaddr, uint64_t alen)
{
    struct lx_sock *s = (struct lx_sock *)f->obj;
    int nb = (f->flags & O_NONBLOCK_L) || (flags & 0x40);
    uint32_t done = 0;

    if (s->udp) {
        uint32_t ip = s->rip;
        uint16_t port = s->rport, fam;
        if (uaddr) {
            int e = get_addr(uaddr, alen, &fam, &ip, &port);
            if (e) return e;
            if (fam != 2) return -L_EAFNOSUPPORT;
        }
        if (!ip) return -L_EDESTADDRREQ;
        if (n > UDP_MAX) return -L_EMSGSIZE;
        if (!net_cfg.configured) return -ENETUNREACH;
        take_port(s, 0);
        for (int t = 0; ipv4_route_ready(ip, t % 10 == 0) != 0 && t < 50; t++) lx_sleep_ms(10);
        udp_send(ip, s->lport, port, k, n);
        return n;
    }
    if (s->tcp < 0) return -ENOTCONN;
    for (;;) {
        uint32_t gen = __atomic_load_n(&s->o.gen, __ATOMIC_ACQUIRE);
        int r = tcp_send_some(s->tcp, k + done, n - done);
        if (r < 0) {
            if (done) return done;
            if (r == -EPIPE && !(flags & 0x4000)) (void)lx_kill(lp, 0, 13);
            return r;
        }
        done += (uint32_t)r;
        if (done == n) return done;
        if (nb) return done ? (int64_t)done : -L_EAGAIN;
        if ((r = lx_wait_obj(lp, s, gen, -1)) != 0) return done ? (int64_t)done : r;
    }
}

int64_t lx_inet_recv_k(struct linux_proc *lp, struct linux_fd *f, uint8_t *k, uint32_t n, uint64_t flags,
                       uint8_t from[16], uint32_t *fromlen)
{
    struct lx_sock *s = (struct lx_sock *)f->obj;
    int nb = (f->flags & O_NONBLOCK_L) || (flags & 0x40), peek = (flags & 2) != 0;
    int r;

    *fromlen = 0;
    for (;;) {
        uint32_t gen = __atomic_load_n(&s->o.gen, __ATOMIC_ACQUIRE);
        if (s->udp) {
            uint64_t q;
            struct dgram d;
            spin_lock_irqsave(&s->q_lock, &q);
            if (s->count) {
                uint32_t head = s->head, count = s->count, take;
                ring_out(s, &d, sizeof d);
                take = d.len < n ? d.len : n;
                ring_out(s, k, take);
                ring_out(s, NULL, d.len - take);
                if (peek) { s->head = head; s->count = count; }
                spin_unlock_irqrestore(&s->q_lock, q);
                make_addr(from, d.ip, d.port);
                *fromlen = 16;
                return (flags & 0x20) ? d.len : take;       /* MSG_TRUNC: the real length */
            }
            spin_unlock_irqrestore(&s->q_lock, q);
        } else {
            if (s->tcp < 0) return -ENOTCONN;
            if (!n) return 0;
            if (s->npeek) {
                uint32_t t = s->npeek < n ? s->npeek : n;
                memcpy(k, s->peek, t);
                if (!peek) { s->npeek -= t; memmove(s->peek, s->peek + t, s->npeek); }
                return t;
            }
            if (peek && !s->peek && !(s->peek = (uint8_t *)kmalloc(PEEK_MAX))) return -L_ENOMEM;
            if (tcp_status(s->tcp, NULL) & TCP_RDY_WAIT) r = -ETIMEDOUT;
            else r = tcp_recv(s->tcp, peek ? s->peek : k, peek ? PEEK_MAX : n, 0);
            if (r > 0 && peek) { s->npeek = (uint32_t)r; continue; }
            if (r >= 0) return r;
            if (r != -ETIMEDOUT || (tcp_status(s->tcp, NULL) & TCP_RDY_ERR)) return r;
        }
        if (nb) return -L_EAGAIN;
        if ((r = lx_wait_obj(lp, s, gen, -1)) != 0) return r;
    }
}

#define COPY_MAX 65536u

int64_t lx_sendto(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags,
                  uint64_t uaddr, uint64_t alen)
{
    struct linux_fd *f = lx_fd(lp, fd);
    uint8_t *k;
    int64_t r;
    if (!f) return -L_EBADF;
    if (f->kind == LFD_SOCK) return lx_io_send(lp, f, buf, len, flags);
    if (f->kind != LFD_INET) return -L_ENOTSOCK;
    if (len > COPY_MAX) len = COPY_MAX;
    if (!(k = (uint8_t *)kmalloc((uint32_t)len + 1))) return -L_ENOMEM;
    r = lx_get_user(k, buf, len) ? -L_EFAULT : lx_inet_send_k(lp, f, k, (uint32_t)len, flags, uaddr, alen);
    kfree(k);
    return r;
}

int64_t lx_recvfrom(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags,
                    uint64_t uaddr, uint64_t ualen)
{
    struct linux_fd *f = lx_fd(lp, fd);
    uint8_t *k, from[16];
    uint32_t fl = 0, cap;
    int64_t r;
    if (!f) return -L_EBADF;
    if (f->kind == LFD_SOCK) return lx_io_recv(lp, f, buf, len, flags);
    if (f->kind != LFD_INET) return -L_ENOTSOCK;
    if (len > COPY_MAX) len = COPY_MAX;
    if (!(k = (uint8_t *)kmalloc((uint32_t)len + 1))) return -L_ENOMEM;
    r = lx_inet_recv_k(lp, f, k, (uint32_t)len, flags, from, &fl);
    if (r > 0 && lx_put_user(buf, k, (uint64_t)r < len ? (uint64_t)r : len)) r = -L_EFAULT;
    kfree(k);
    if (r >= 0 && uaddr && ualen) {
        if (lx_get_user(&cap, ualen, 4)) return -L_EFAULT;
        if (lx_put_user(uaddr, from, cap < fl ? cap : fl) || lx_put_user(ualen, &fl, 4)) return -L_EFAULT;
    }
    return r;
}

/* sendmmsg, recvmmsg: struct mmsghdr is a msghdr (56 bytes) and the count. */
int64_t lx_mmsg(struct linux_proc *lp, uint64_t fd, uint64_t vec, uint64_t n, uint64_t flags, int send)
{
    int64_t done = 0;
    if (n > 1024) n = 1024;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t m = vec + i * 64;
        int64_t r = send ? lx_sendmsg(lp, fd, m, flags) : lx_recvmsg(lp, fd, m, flags | (done ? 0x40 : 0));
        uint32_t c = (uint32_t)r;
        if (r < 0) return done ? done : r;
        if (lx_put_user(m + 56, &c, 4)) return -L_EFAULT;
        done++;
    }
    return done;
}

#define POLLIN_L   0x001u
#define POLLOUT_L  0x004u
#define POLLERR_L  0x008u
#define POLLHUP_L  0x010u
#define POLLRDHUP_L 0x2000u

uint32_t lx_inet_ready(void *obj, uint32_t *gen)
{
    struct lx_sock *s = (struct lx_sock *)obj;
    uint32_t st, r = 0;
    *gen = __atomic_load_n(&s->o.gen, __ATOMIC_ACQUIRE);
    if (s->udp) return POLLOUT_L | 0x100u | (s->count ? POLLIN_L | 0x40u : 0);
    if (s->tcp < 0) return POLLOUT_L | POLLHUP_L;
    st = tcp_status(s->tcp, NULL);
    if ((st & TCP_RDY_READ) || s->npeek) r |= POLLIN_L | 0x40u;
    if (st & TCP_RDY_WRITE) r |= POLLOUT_L | 0x100u;
    if (st & TCP_RDY_HUP) r |= POLLRDHUP_L;
    if (st & TCP_RDY_ERR) r |= POLLERR_L | POLLHUP_L | POLLOUT_L | 0x100u;
    return r;
}

uint32_t lx_inet_avail(void *obj)
{
    struct lx_sock *s = (struct lx_sock *)obj;
    uint64_t q;
    struct dgram d = { 0, 0, 0, 0 };
    if (!s->udp) return s->npeek + (s->tcp >= 0 ? tcp_available(s->tcp) : 0);
    spin_lock_irqsave(&s->q_lock, &q);
    if (s->count) {
        uint32_t head = s->head, count = s->count;
        ring_out(s, &d, sizeof d);
        s->head = head;
        s->count = count;
    }
    spin_unlock_irqrestore(&s->q_lock, q);
    return d.len;
}
