/* ============================================================================
 * tcp.c -- TCP client connections (RFC 9293 subset)
 *
 * Ported from FarfaOS (tcp.c) and made SMP-safe for this kernel.
 *
 *   - Active open only: SYN-SENT -> ESTABLISHED -> FIN-WAIT / CLOSE-WAIT.
 *   - 64 KiB receive ring; a segment that starts before rcv_nxt is trimmed,
 *     one that starts after it is kept at its place in the ring (up to
 *     TCP_OOO_MAX separate runs) and delivered once the hole is filled.
 *   - Sent data stays in a 32 KiB buffer until acknowledged; one timer per
 *     connection retransmits the oldest unacknowledged segment (RFC 6298:
 *     200 ms at least, from the measured round trip; doubled up to 16 s,
 *     8 tries). Three duplicate ACKs retransmit it at once, and each partial
 *     ACK the next one, until all that was in flight is acknowledged
 *     (RFC 6582).
 *   - A closed window is probed, in case the update that opens it was lost.
 *   - MSS option honoured, no window scaling, no SACK, no Nagle (callers
 *     hand over whole requests).
 *   - RST checked against the receive window (RFC 5961 3.2): exact match
 *     resets, in-window gets a challenge ACK, outside is ignored.
 *   - ISS and ephemeral ports come from the CSPRNG.
 *
 * Waiting: sleep_ms() busy-halts the calling thread without letting others
 * run, so nothing here uses it. A caller waiting on a connection blocks on
 * that connection's event (set by the RX path on every segment for it, and
 * by the timers when they kill it) for at most TCP_WAIT_SLICE_MS, then runs
 * the timers itself. The timer thread blocks on an event nobody sets.
 *
 * Locking: tcp_lock (irqsave) guards the connection table. Segments are
 * built into a caller-owned struct tcp_seg under the lock and transmitted
 * after it is released, so the IPv4/ARP/NIC paths never run under it.
 * ============================================================================ */

#include "kernel/net/tcp.h"
#include "kernel/net/net.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "kernel/timer.h"
#include "kernel/csprng.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "libc/string.h"

#define TCP_OOO_MAX  8u
#define TCP_RTO_MIN  200u
#define TCP_RTO_INIT 1000u
#define TCP_RTO_MAX  16000u

struct run { uint32_t from, to; };     /* sequence numbers, to excluded */

struct tcb {
    uint8_t  used, state, fin_rcvd, fin_sent;
    int      err;                  /* sticky -errno once the connection died */
    uint32_t gen;                  /* bumped on every reuse: stale handles fail */
    uint32_t rip;                  /* network order */
    uint16_t lport, rport;         /* host order */
    uint32_t iss, snd_una, snd_nxt, snd_wnd, rcv_nxt;
    uint16_t mss;
    uint8_t *rbuf; uint32_t rhead, rcount;
    uint8_t *sbuf; uint32_t slen;  /* bytes from snd_una, FIN excluded */
    uint64_t rtime;                /* ms: last (re)transmission of the oldest segment */
    uint32_t rto; int retries;
    uint32_t last_wnd;             /* window we last advertised */
    struct run ooo[TCP_OOO_MAX];   /* received beyond rcv_nxt: sorted, apart */
    uint32_t nooo;
    uint8_t  fin_ahead;            /* a FIN came beyond rcv_nxt, at fin_seq */
    uint32_t fin_seq;
    uint32_t srtt, rttvar;         /* ms, times 8 and 4; srtt 0: not measured */
    uint8_t  timing;               /* the segment ending at tseq is timed since tstart */
    uint32_t tseq;
    uint64_t tstart;
    uint32_t dupacks;
    uint8_t  recovering;           /* until recover is acknowledged */
    uint32_t recover;
    uint8_t  blocked;              /* the sender found the window closed */
    uint8_t  detached;             /* closed by its owner: freed by the timers */
    uint64_t detached_at;
};

struct tcp_seg {
    uint32_t dst;
    uint32_t len;                  /* 0 = nothing to send */
    uint8_t  b[TCP_HEADER_SIZE + 4 + TCP_MSS_DEFAULT];
};

#define TCP_WAIT_SLICE_MS 20u

static struct tcb tcbs[TCP_MAX_CONN];
static event_t tcb_ev[TCP_MAX_CONN];   /* one waiter per connection: auto-reset */
static int tcb_ev_ready;
static event_t s_timer_ev;            /* never set: a blocking 100 ms sleep */
static DEFINE_SPINLOCK(tcp_lock);
static tcp_tx_fn s_tx;             /* test hook; NULL = ipv4_send */
static uint32_t s_test_iss;
static int s_thread_started;
void (*tcp_activity)(int h);

/* ---------------------------------------------------------------- helpers */

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

static inline void wbe16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wbe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline uint16_t rbe16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rbe32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

static uint32_t sum16(const uint8_t *p, uint32_t len, uint32_t sum)
{
    while (len > 1) { sum += (uint32_t)((p[0] << 8) | p[1]); p += 2; len -= 2; }
    if (len) sum += (uint32_t)p[0] << 8;
    return sum;
}

uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip, const void *seg, uint32_t len)
{
    uint8_t ph[12];
    memcpy(ph, &src_ip, 4);        /* already network order */
    memcpy(ph + 4, &dst_ip, 4);
    ph[8] = 0; ph[9] = IP_PROTO_TCP;
    wbe16(ph + 10, (uint16_t)len);
    uint32_t s = sum16(ph, 12, 0);
    s = sum16((const uint8_t *)seg, len, s);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;           /* host order; 0 when verifying a valid segment */
}

static uint32_t rfree(const struct tcb *c) { return TCP_RBUF_SIZE - c->rcount; }

static int handle_of(int idx) { return (int)(((tcbs[idx].gen & 0x7FFFFFu) << 8) | (uint32_t)idx); }

static struct tcb *lookup(int h)
{
    if (h < 0) return NULL;
    uint32_t idx = (uint32_t)h & 0xFF;
    if (idx >= TCP_MAX_CONN) return NULL;
    struct tcb *c = &tcbs[idx];
    if (!c->used || (c->gen & 0x7FFFFFu) != ((uint32_t)h >> 8)) return NULL;
    return c;
}

/* Build a segment for c into out (lock held). */
static void build(struct tcb *c, uint8_t flags, uint32_t seq, const uint8_t *d, uint32_t len,
                  struct tcp_seg *out)
{
    uint8_t *s = out->b;
    uint32_t hl = (flags & TCP_SYN) ? 24 : 20;
    if (len > TCP_MSS_DEFAULT) len = TCP_MSS_DEFAULT;
    wbe16(s, c->lport); wbe16(s + 2, c->rport);
    wbe32(s + 4, seq); wbe32(s + 8, (flags & TCP_ACK) ? c->rcv_nxt : 0);
    s[12] = (uint8_t)((hl / 4) << 4); s[13] = flags;
    uint32_t w = rfree(c); if (w > 65535) w = 65535;
    wbe16(s + 14, (uint16_t)w); c->last_wnd = w;
    wbe16(s + 16, 0); wbe16(s + 18, 0);
    if (flags & TCP_SYN) { s[20] = 2; s[21] = 4; wbe16(s + 22, TCP_MSS_DEFAULT); }
    if (len) memcpy(s + hl, d, len);
    wbe16(s + 16, tcp_checksum(net_cfg.ip, c->rip, s, hl + len));
    out->dst = c->rip; out->len = hl + len;
}

static void build_rst(uint32_t ip, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                      int with_ack, struct tcp_seg *out)
{
    uint8_t *s = out->b;
    wbe16(s, dport); wbe16(s + 2, sport); wbe32(s + 4, seq); wbe32(s + 8, ack);
    s[12] = 5 << 4; s[13] = (uint8_t)(TCP_RST | (with_ack ? TCP_ACK : 0));
    wbe16(s + 14, 0); wbe16(s + 16, 0); wbe16(s + 18, 0);
    wbe16(s + 16, tcp_checksum(net_cfg.ip, ip, s, 20));
    out->dst = ip; out->len = 20;
}

static void transmit(const struct tcp_seg *g)
{
    if (!g->len) return;
    if (s_tx) s_tx(g->dst, g->b, g->len);
    else ipv4_send(g->dst, IP_PROTO_TCP, g->b, g->len);
}

static void die(struct tcb *c, int err)
{
    if (!c->err) c->err = err;
    c->state = TCP_ST_CLOSED;
}

/* What went wrong on the way since the last report (tcp_report). */
static uint32_t s_resent, s_ahead, s_timeouts;

static uint32_t rto_of(const struct tcb *c)
{
    uint32_t r;
    if (!c->srtt) return TCP_RTO_INIT;
    r = (c->srtt >> 3) + (c->rttvar > 10 ? c->rttvar : 10);
    return r < TCP_RTO_MIN ? TCP_RTO_MIN : r > TCP_RTO_MAX ? TCP_RTO_MAX : r;
}

static void measured(struct tcb *c, uint32_t ms)
{
    if (!ms) ms = 1;
    if (!c->srtt) { c->srtt = ms * 8; c->rttvar = ms * 2; return; }
    int32_t d = (int32_t)ms - (int32_t)(c->srtt >> 3);
    c->srtt = (uint32_t)((int32_t)c->srtt + d);
    if (d < 0) d = -d;
    c->rttvar = (uint32_t)((int32_t)c->rttvar + d - (int32_t)(c->rttvar >> 2));
    if (!c->srtt) c->srtt = 1;
}

/* The oldest unacknowledged segment again (lock held, slen > 0). */
static void resend(struct tcb *c, struct tcp_seg *out)
{
    c->rtime = now_ms();
    s_resent++;
    c->timing = 0;                                                /* Karn: it can't be timed any more */
    build(c, TCP_ACK | TCP_PSH, c->snd_una, c->sbuf, c->slen < c->mss ? c->slen : c->mss, out);
}

/* Queue n new bytes and build their segment (lock held; they fit). */
static void send_new(struct tcb *c, const uint8_t *d, uint32_t n, struct tcp_seg *out)
{
    memcpy(c->sbuf + c->slen, d, n);
    if (!c->slen) c->rtime = now_ms();
    c->slen += n;
    build(c, TCP_ACK | TCP_PSH, c->snd_nxt, d, n, out);
    c->snd_nxt += n;
    if (!c->timing) { c->timing = 1; c->tseq = c->snd_nxt; c->tstart = now_ms(); }
}

/* Room for a new segment of at most len bytes (lock held). */
static uint32_t sendable(struct tcb *c, uint32_t len)
{
    uint32_t inflight = c->snd_nxt - c->snd_una, room = TCP_SBUF_SIZE - c->slen;
    uint32_t wnd = c->snd_wnd > inflight ? c->snd_wnd - inflight : 0, n = len;
    if (n > room) n = room;
    if (n > wnd) n = wnd;
    if (n > c->mss) n = c->mss;
    if (len && !wnd && !c->blocked) { c->blocked = 1; if (!c->slen) c->rtime = now_ms(); }
    return n;
}

/* The bytes of seq..seq+n, at or beyond rcv_nxt and inside the window, into
 * their place in the ring. */
static void ring_put(struct tcb *c, uint32_t seq, const uint8_t *d, uint32_t n)
{
    uint32_t at = (c->rhead + c->rcount + (seq - c->rcv_nxt)) % TCP_RBUF_SIZE, k = TCP_RBUF_SIZE - at;
    if (k > n) k = n;
    memcpy(c->rbuf + at, d, k);
    memcpy(c->rbuf, d + k, n - k);
}

/* Remember that from..to is in the ring, beyond a hole. 0 when there are too
 * many holes: the sender will send it again. */
static int ooo_add(struct tcb *c, uint32_t from, uint32_t to)
{
    uint32_t i = 0, j;
    while (i < c->nooo && seq_lt(c->ooo[i].to, from)) i++;         /* wholly before, not touching */
    for (j = i; j < c->nooo && seq_le(c->ooo[j].from, to); j++) {  /* touching: one run with it */
        if (seq_lt(c->ooo[j].from, from)) from = c->ooo[j].from;
        if (seq_lt(to, c->ooo[j].to)) to = c->ooo[j].to;
    }
    if (i == j && c->nooo == TCP_OOO_MAX) return 0;
    memmove(&c->ooo[i + 1], &c->ooo[j], (c->nooo - j) * sizeof c->ooo[0]);
    c->nooo = c->nooo - (j - i) + 1;
    c->ooo[i].from = from;
    c->ooo[i].to = to;
    return 1;
}

/* rcv_nxt moved: what waited behind the hole follows. */
static void ooo_take(struct tcb *c)
{
    while (c->nooo && seq_le(c->ooo[0].from, c->rcv_nxt)) {
        if (seq_lt(c->rcv_nxt, c->ooo[0].to)) {
            uint32_t n = c->ooo[0].to - c->rcv_nxt;
            c->rcount += n;
            c->rcv_nxt += n;
        }
        c->nooo--;
        memmove(&c->ooo[0], &c->ooo[1], c->nooo * sizeof c->ooo[0]);
    }
}

/* Data and FIN of a segment (lock held). */
static void receive(struct tcb *c, uint32_t seq, const uint8_t *d, uint32_t dl, int fin)
{
    uint32_t end = seq + dl, last = c->rcv_nxt + rfree(c);         /* the window's end */
    if (c->fin_rcvd) return;
    if (fin && seq_le(c->rcv_nxt, end)) { c->fin_ahead = 1; c->fin_seq = end; }
    if (seq_lt(seq, c->rcv_nxt)) {                                /* already have its start */
        uint32_t off = c->rcv_nxt - seq;
        if (off >= dl) dl = 0;
        else { d += off; dl -= off; }
        seq = c->rcv_nxt;
    }
    if (seq_lt(last, seq + dl)) dl = seq_lt(seq, last) ? last - seq : 0;
    if (dl && seq == c->rcv_nxt) {
        ring_put(c, seq, d, dl);
        c->rcount += dl;
        c->rcv_nxt += dl;
        ooo_take(c);
    } else if (dl && ++s_ahead && ooo_add(c, seq, seq + dl)) {
        ring_put(c, seq, d, dl);
    }
    if (c->fin_ahead && c->rcv_nxt == c->fin_seq) {
        c->rcv_nxt++;
        c->fin_rcvd = 1;
        if (c->state == TCP_ST_ESTABLISHED) c->state = TCP_ST_CLOSE_WAIT;
    }
}

/* --------------------------------------------------------------- RX path */

void tcp_handle(uint32_t src_ip, uint32_t dst_ip, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    struct tcp_seg out;
    int again = 0;                                                /* retransmit the oldest segment */
    out.len = 0;

    if (len < TCP_HEADER_SIZE) return;
    uint32_t hl = (uint32_t)(p[12] >> 4) * 4;
    if (hl < TCP_HEADER_SIZE || hl > len) return;
    if (tcp_checksum(src_ip, dst_ip, p, len) != 0) return;      /* corrupt */

    uint16_t sport = rbe16(p), dport = rbe16(p + 2);
    uint32_t seq = rbe32(p + 4), ack = rbe32(p + 8);
    uint8_t fl = p[13];
    uint16_t wnd = rbe16(p + 14);
    const uint8_t *d = p + hl;
    uint32_t dl = len - hl;

    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = NULL;
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcb *t = &tcbs[i];
        if (t->used && t->state != TCP_ST_CLOSED && t->rip == src_ip &&
            t->rport == sport && t->lport == dport) { c = t; break; }
    }

    if (!c) {                                                     /* no such connection */
        if (!(fl & TCP_RST)) {
            if (fl & TCP_ACK) build_rst(src_ip, sport, dport, ack, 0, 0, &out);
            else build_rst(src_ip, sport, dport, 0, seq + dl + ((fl & TCP_SYN) ? 1u : 0u) +
                           ((fl & TCP_FIN) ? 1u : 0u), 1, &out);
        }
        goto done;
    }

    if (c->state == TCP_ST_SYN_SENT) {
        int ack_ok = (fl & TCP_ACK) && ack == c->iss + 1;
        if (fl & TCP_RST) {                                       /* refused, if it answers our SYN */
            if (ack_ok) die(c, -ECONNREFUSED);
            goto done;
        }
        if ((fl & TCP_ACK) && !ack_ok) {                          /* not for this SYN */
            build_rst(src_ip, sport, dport, ack, 0, 0, &out);
            goto done;
        }
        if ((fl & TCP_SYN) && ack_ok) {
            c->rcv_nxt = seq + 1; c->snd_una = ack; c->snd_wnd = wnd;
            for (uint32_t i = 20; i + 1 < hl; ) {                  /* options: only MSS matters */
                uint8_t k = p[i];
                if (k == 0) break;
                if (k == 1) { i++; continue; }
                if (p[i + 1] < 2) break;
                if (k == 2 && p[i + 1] == 4 && i + 3 < hl) {
                    uint16_t m = rbe16(p + i + 2);
                    if (m >= 256 && m < c->mss) c->mss = m;
                }
                i += p[i + 1];
            }
            c->state = TCP_ST_ESTABLISHED;
            if (!c->retries) measured(c, (uint32_t)(now_ms() - c->rtime));
            c->retries = 0; c->rto = rto_of(c);
            build(c, TCP_ACK, c->snd_nxt, NULL, 0, &out);
        }
        goto done;
    }

    /* synchronized states */
    if (fl & TCP_RST) {
        uint32_t win = c->last_wnd ? c->last_wnd : 1;
        if (seq == c->rcv_nxt) die(c, -ECONNRESET);
        else if ((uint32_t)(seq - c->rcv_nxt) < win)               /* RFC 5961: challenge ACK */
            build(c, TCP_ACK, c->snd_nxt, NULL, 0, &out);
        goto done;
    }
    if (fl & TCP_SYN) {                                           /* SYN in a synchronized state */
        build(c, TCP_ACK, c->snd_nxt, NULL, 0, &out);
        goto done;
    }
    if (!(fl & TCP_ACK)) goto done;

    if (seq_lt(c->snd_una, ack) && seq_le(ack, c->snd_nxt)) {    /* new data acknowledged */
        uint32_t n = ack - c->snd_una;
        if (n > c->slen) n = c->slen;                             /* the rest acknowledges our FIN */
        memmove(c->sbuf, c->sbuf + n, c->slen - n);
        c->slen -= n;
        if (c->timing && seq_le(c->tseq, ack)) {
            measured(c, (uint32_t)(now_ms() - c->tstart));
            c->timing = 0;
        }
        c->snd_una = ack; c->retries = 0; c->rto = rto_of(c); c->rtime = now_ms();
        c->snd_wnd = wnd; c->dupacks = 0;
        if (c->recovering && seq_le(c->recover, ack)) c->recovering = 0;
        if (c->recovering && c->slen) again = 1;                /* the next one was lost too */
    } else if (ack == c->snd_una) {
        if (c->slen && !dl && !(fl & TCP_FIN) && wnd == c->snd_wnd) {
            if (++c->dupacks == 3 && !c->recovering) {
                c->recovering = 1;
                c->recover = c->snd_nxt;
                again = 1;
            }
        }
        c->snd_wnd = wnd;                                         /* window update */
    }
    if (c->snd_wnd) c->blocked = 0;

    if (dl > 0 || (fl & TCP_FIN)) {
        receive(c, seq, d, dl, (fl & TCP_FIN) != 0);
        build(c, TCP_ACK, c->snd_nxt, NULL, 0, &out);             /* duplicates are re-ACKed too */
    } else if (seq == c->rcv_nxt - 1) {
        build(c, TCP_ACK, c->snd_nxt, NULL, 0, &out);             /* a probe: are you there? */
    }

    if (again) resend(c, &out);                                   /* it carries the ACK as well */

    if (c->state == TCP_ST_FIN_WAIT && c->fin_rcvd && c->snd_una == c->snd_nxt)
        c->state = TCP_ST_CLOSED;                                 /* both sides done */
done:
    spin_unlock_irqrestore(&tcp_lock, irq);
    transmit(&out);
    if (c && tcb_ev_ready)
        event_set(&tcb_ev[c - tcbs]);                             /* wake its waiter */
    if (c && tcp_activity) tcp_activity(handle_of((int)(c - tcbs)));
}

/* ---------------------------------------------------------------- timers */

void tcp_tick(void)
{
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcp_seg out;
        uint8_t *rb = NULL, *sb = NULL;
        int died = 0;
        out.len = 0;
        uint64_t irq;
        spin_lock_irqsave(&tcp_lock, &irq);
        struct tcb *c = &tcbs[i];
        uint64_t now = now_ms();
        int fin_unacked = c->fin_sent && c->snd_una != c->snd_nxt && !c->slen;
        int probe = c->blocked && !c->slen && !fin_unacked &&
                    (c->state == TCP_ST_ESTABLISHED || c->state == TCP_ST_CLOSE_WAIT);
        int pending = c->state == TCP_ST_SYN_SENT || c->slen > 0 || fin_unacked || probe;
        if (c->used && c->state != TCP_ST_CLOSED && pending && now - c->rtime >= c->rto) {
            if (probe) {                                      /* window closed: ask, for as long as it takes */
                c->rtime = now;
                c->rto = c->rto * 2 > TCP_RTO_MAX ? TCP_RTO_MAX : c->rto * 2;
                build(c, TCP_ACK, c->snd_nxt - 1, NULL, 0, &out);
            } else if (++c->retries > 8) {
                die(c, -ETIMEDOUT);
                s_timeouts++;
                died = 1;
                if (tcb_ev_ready) event_set(&tcb_ev[i]);
            } else {
                c->rtime = now;
                c->rto = c->rto * 2 > TCP_RTO_MAX ? TCP_RTO_MAX : c->rto * 2;
                if (c->state == TCP_ST_SYN_SENT)
                    build(c, TCP_SYN, c->iss, NULL, 0, &out);
                else if (c->slen) {
                    c->recovering = 1;                        /* each ACK now brings the next one */
                    c->recover = c->snd_nxt;
                    resend(c, &out);
                } else
                    build(c, TCP_FIN | TCP_ACK, c->snd_nxt - 1, NULL, 0, &out);
            }
        }
        if (c->used && c->detached && (c->state == TCP_ST_CLOSED || now - c->detached_at > 10000)) {
            rb = c->rbuf; sb = c->sbuf;
            c->rbuf = c->sbuf = NULL;
            c->used = 0; c->detached = 0; c->state = TCP_ST_CLOSED;
        }
        spin_unlock_irqrestore(&tcp_lock, irq);
        transmit(&out);
        kfree(rb); kfree(sb);
        if (died && tcp_activity) tcp_activity(handle_of(i));
    }
}

static void events_init(void)
{
    if (__atomic_load_n(&tcb_ev_ready, __ATOMIC_ACQUIRE)) return;
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    if (!tcb_ev_ready) {
        for (int i = 0; i < TCP_MAX_CONN; i++) event_init(&tcb_ev[i], "tcp", EVENT_AUTO_RESET, 0);
        event_init(&s_timer_ev, "tcp_timer", EVENT_AUTO_RESET, 0);
        __atomic_store_n(&tcb_ev_ready, 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&tcp_lock, irq);
}

/* Block until something happens on connection idx (or a slice passes),
 * then run the timers. */
static void tcp_wait(int idx)
{
    if (tcb_ev_ready && idx >= 0 && idx < TCP_MAX_CONN)
        (void)event_wait_timeout(&tcb_ev[idx], TCP_WAIT_SLICE_MS);
    else
        yield();
    tcp_tick();
}

/* A line in the journal when segments were lost, at most every ten seconds. */
static void tcp_report(void)
{
    static uint64_t last;
    uint64_t now = now_ms(), irq;
    uint32_t r, a, t;
    if (now - last < 10000) return;
    last = now;
    spin_lock_irqsave(&tcp_lock, &irq);
    r = s_resent; a = s_ahead; t = s_timeouts;
    s_resent = s_ahead = s_timeouts = 0;
    spin_unlock_irqrestore(&tcp_lock, irq);
    if (r || a || t)
        klog(LOG_WARN, "tcp", "%u segment(s) sent again, %u received after a hole, %u connection(s) timed out",
             (uint64_t)r, (uint64_t)a, (uint64_t)t);
}

static void tcp_timer_main(void *arg)
{
    (void)arg;
    for (;;) {
        (void)event_wait_timeout(&s_timer_ev, 100);
        tcp_tick();
        tcp_report();
    }
}

void tcp_init(void)
{
    events_init();
    if (__atomic_exchange_n(&s_thread_started, 1, __ATOMIC_ACQ_REL)) return;
    if (kthread_create(tcp_timer_main, NULL, 16384u) < 0) {
        __atomic_store_n(&s_thread_started, 0, __ATOMIC_RELEASE);
        klog(LOG_WARN, "tcp", "timer thread not started; retransmissions run from waiting calls");
    }
}

/* ------------------------------------------------------------------- API */

static uint32_t rand32(void)
{
    uint32_t v;
    csprng_fill(&v, sizeof v);
    return v;
}

/* Claim a slot (lock held). Buffers are allocated by the caller. */
static int claim(uint32_t ip, uint16_t lport, uint16_t rport, uint8_t *rb, uint8_t *sb)
{
    for (int i = 0; i < TCP_MAX_CONN; i++) {
        struct tcb *c = &tcbs[i];
        if (c->used) continue;
        uint32_t gen = c->gen + 1;
        memset(c, 0, sizeof *c);
        c->gen = gen; c->used = 1;
        c->rbuf = rb; c->sbuf = sb;
        c->rip = ip; c->rport = rport; c->lport = lport;
        c->iss = s_test_iss ? s_test_iss : rand32();
        c->snd_una = c->iss; c->snd_nxt = c->iss + 1;
        c->mss = TCP_MSS_DEFAULT; c->rto = TCP_RTO_INIT; c->rtime = now_ms();
        c->state = TCP_ST_SYN_SENT;
        return i;
    }
    return -1;
}

static int port_in_use(uint16_t p)
{
    for (int i = 0; i < TCP_MAX_CONN; i++)
        if (tcbs[i].used && tcbs[i].lport == p) return 1;
    return 0;
}

/* Free a slot's buffers (lock NOT held). */
static void release(struct tcb *c)
{
    uint8_t *rb, *sb;
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    rb = c->rbuf; sb = c->sbuf;
    c->rbuf = c->sbuf = NULL;
    c->used = 0; c->state = TCP_ST_CLOSED;
    spin_unlock_irqrestore(&tcp_lock, irq);
    kfree(rb); kfree(sb);
}

int tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms)
{
    if (!net_cfg.configured) return -ENETDOWN;
    if (!ip || ip == 0xFFFFFFFFu || !port) return -EINVAL;
    uint8_t *rb = kmalloc(TCP_RBUF_SIZE), *sb = kmalloc(TCP_SBUF_SIZE);
    if (!rb || !sb) { kfree(rb); kfree(sb); return -ENOMEM; }

    uint64_t deadline = now_ms() + timeout_ms;
    /* Resolve the next hop first: ipv4_send drops the packet on an ARP miss,
     * and a lost SYN would cost a whole retransmission timeout. */
    uint64_t arp_deadline = now_ms() + (timeout_ms < 1000 ? timeout_ms : 1000);
    events_init();
    for (int n = 0; ipv4_route_ready(ip, n % 10 == 0) != 0 && now_ms() < arp_deadline; n++)
        (void)event_wait_timeout(&s_timer_ev, TCP_WAIT_SLICE_MS);   /* ARP request every ~200 ms */

    struct tcp_seg out;
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    uint16_t lport;
    int tries = 0;
    do { lport = (uint16_t)(49152u + rand32() % 16384u); } while (port_in_use(lport) && ++tries < 64);
    int idx = claim(ip, lport, port, rb, sb);
    if (idx >= 0) build(&tcbs[idx], TCP_SYN, tcbs[idx].iss, NULL, 0, &out);
    spin_unlock_irqrestore(&tcp_lock, irq);
    if (idx < 0) { kfree(rb); kfree(sb); return -EMFILE; }
    transmit(&out);

    struct tcb *c = &tcbs[idx];
    while (__atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == TCP_ST_SYN_SENT && now_ms() < deadline)
        tcp_wait(idx);
    if (c->state != TCP_ST_ESTABLISHED) {
        int err = c->err ? c->err : -ETIMEDOUT;
        release(c);
        return err;
    }
    return handle_of(idx);
}

int tcp_send(int h, const void *data, uint32_t len, uint32_t timeout_ms)
{
    const uint8_t *d = (const uint8_t *)data;
    uint64_t deadline = now_ms() + timeout_ms;
    while (len > 0) {
        struct tcp_seg out;
        out.len = 0;
        uint64_t irq;
        spin_lock_irqsave(&tcp_lock, &irq);
        struct tcb *c = lookup(h);
        int err = 0;
        if (!c) err = -ENOTCONN;
        else if (c->err) err = c->err;
        else if (c->state != TCP_ST_ESTABLISHED && c->state != TCP_ST_CLOSE_WAIT) err = -ENOTCONN;
        uint32_t n = 0;
        if (!err) {
            n = sendable(c, len);
            if (n) send_new(c, d, n, &out);
        }
        spin_unlock_irqrestore(&tcp_lock, irq);
        if (err) return err;
        if (n) {
            transmit(&out);
            d += n; len -= n;
            deadline = now_ms() + timeout_ms;
        } else {
            if (now_ms() >= deadline) return -ETIMEDOUT;
            tcp_wait(h & 0xFF);
        }
    }
    return 0;
}

#define TCP_RECV_WAIT (-0x7FFF)                       /* not a count, not an errno */

int tcp_recv(int h, void *buf, uint32_t max, uint32_t timeout_ms)
{
    uint8_t *o = (uint8_t *)buf;
    uint64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        struct tcp_seg out;
        out.len = 0;
        /* FarfaOS: the "keep waiting" marker used to be 1, which is also what a
         * read of exactly one byte returns: such a read went round the loop,
         * read the next byte over it, and so on until the ring was empty, then
         * timed out (TLS reads a 1-byte ChangeCipherSpec body). */
        int ret = TCP_RECV_WAIT;
        uint64_t irq;
        spin_lock_irqsave(&tcp_lock, &irq);
        struct tcb *c = lookup(h);
        if (!c) {
            ret = -ENOTCONN;
        } else if (c->rcount && max) {
            uint32_t n = max < c->rcount ? max : c->rcount;
            for (uint32_t i = 0; i < n; i++) o[i] = c->rbuf[(c->rhead + i) % TCP_RBUF_SIZE];
            c->rhead = (c->rhead + n) % TCP_RBUF_SIZE; c->rcount -= n;
            if (c->last_wnd < 8192 && rfree(c) >= 16384 && c->state != TCP_ST_CLOSED)
                build(c, TCP_ACK, c->snd_nxt, NULL, 0, &out);   /* window reopened */
            ret = (int)n;
        } else if (c->fin_rcvd) {
            ret = 0;
        } else if (c->err) {
            ret = c->err;
        } else if (c->state == TCP_ST_CLOSED) {
            ret = -ECONNRESET;
        }
        spin_unlock_irqrestore(&tcp_lock, irq);
        transmit(&out);
        if (ret != TCP_RECV_WAIT) return ret;
        if (now_ms() >= deadline) return -ETIMEDOUT;
        tcp_wait(h & 0xFF);
    }
}

uint32_t tcp_available(int h)
{
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = lookup(h);
    uint32_t n = c ? c->rcount : 0;
    spin_unlock_irqrestore(&tcp_lock, irq);
    return n;
}

void tcp_close(int h)
{
    struct tcp_seg out;
    out.len = 0;
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = lookup(h);
    if (c && !c->err && (c->state == TCP_ST_ESTABLISHED || c->state == TCP_ST_CLOSE_WAIT)) {
        build(c, TCP_FIN | TCP_ACK, c->snd_nxt, NULL, 0, &out);
        c->snd_nxt++; c->fin_sent = 1;
        if (!c->slen) { c->rtime = now_ms(); c->retries = 0; c->rto = rto_of(c); }
        c->state = TCP_ST_FIN_WAIT;
    }
    spin_unlock_irqrestore(&tcp_lock, irq);
    if (!c) return;
    transmit(&out);
    uint64_t deadline = now_ms() + 300;                /* let the peer acknowledge */
    while (now_ms() < deadline && c->state == TCP_ST_FIN_WAIT && c->snd_una != c->snd_nxt)
        tcp_wait((int)(c - tcbs));
    release(c);
}

/* ----------------------------------------------------------- without waiting */

int tcp_connect_start(uint32_t ip, uint16_t port)
{
    if (!net_cfg.configured) return -ENETDOWN;
    if (!ip || ip == 0xFFFFFFFFu || !port) return -EINVAL;
    uint8_t *rb = kmalloc(TCP_RBUF_SIZE), *sb = kmalloc(TCP_SBUF_SIZE);
    if (!rb || !sb) { kfree(rb); kfree(sb); return -ENOMEM; }
    uint64_t arp_deadline = now_ms() + 300;            /* the next hop is known after the first */
    events_init();
    for (int n = 0; ipv4_route_ready(ip, n % 10 == 0) != 0 && now_ms() < arp_deadline; n++)
        (void)event_wait_timeout(&s_timer_ev, TCP_WAIT_SLICE_MS);
    struct tcp_seg out;
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    uint16_t lport;
    int tries = 0;
    do { lport = (uint16_t)(49152u + rand32() % 16384u); } while (port_in_use(lport) && ++tries < 64);
    int idx = claim(ip, lport, port, rb, sb);
    if (idx >= 0) build(&tcbs[idx], TCP_SYN, tcbs[idx].iss, NULL, 0, &out);
    int h = idx >= 0 ? handle_of(idx) : -EMFILE;
    spin_unlock_irqrestore(&tcp_lock, irq);
    if (idx < 0) { kfree(rb); kfree(sb); return h; }
    transmit(&out);
    return h;
}

uint32_t tcp_status(int h, int *err)
{
    uint32_t r = 0;
    uint64_t irq;
    if (err) *err = 0;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = lookup(h);
    if (!c) {
        r = TCP_RDY_ERR | TCP_RDY_HUP | TCP_RDY_READ;
        if (err) *err = -ENOTCONN;
    } else {
        if (c->state == TCP_ST_SYN_SENT) r |= TCP_RDY_WAIT;
        if (c->rcount) r |= TCP_RDY_READ;
        if (c->fin_rcvd) r |= TCP_RDY_READ | TCP_RDY_HUP;
        if (c->err || c->state == TCP_ST_CLOSED) {
            r |= TCP_RDY_READ | TCP_RDY_HUP | (c->err ? TCP_RDY_ERR : 0);
            if (err) *err = c->err;
        } else if (c->state == TCP_ST_ESTABLISHED || c->state == TCP_ST_CLOSE_WAIT) {
            uint32_t inflight = c->snd_nxt - c->snd_una;
            if (c->slen < TCP_SBUF_SIZE && c->snd_wnd > inflight) r |= TCP_RDY_WRITE;
        }
    }
    spin_unlock_irqrestore(&tcp_lock, irq);
    return r;
}

int tcp_send_some(int h, const void *data, uint32_t len)
{
    const uint8_t *d = (const uint8_t *)data;
    uint32_t done = 0;
    while (done < len) {
        int err = 0;
        uint32_t st = tcp_status(h, &err), n = len - done > TCP_MSS_DEFAULT ? TCP_MSS_DEFAULT : len - done;
        if (st & TCP_RDY_ERR) return done ? (int)done : (err ? err : -ECONNRESET);
        if (!(st & TCP_RDY_WRITE)) {
            if (st & TCP_RDY_HUP && !(st & TCP_RDY_WAIT) && !done) return -EPIPE;
            uint64_t f;                    /* a closed window is watched from now on */
            spin_lock_irqsave(&tcp_lock, &f);
            struct tcb *w = lookup(h);
            if (w && w->state != TCP_ST_SYN_SENT) (void)sendable(w, n);
            spin_unlock_irqrestore(&tcp_lock, f);
            break;
        }
        /* One owner sends on a connection: the room seen can only have grown,
         * but for a window that is part of a segment. */
        struct tcp_seg out;
        out.len = 0;
        uint64_t irq;
        spin_lock_irqsave(&tcp_lock, &irq);
        struct tcb *c = lookup(h);
        if (c && (c->state == TCP_ST_ESTABLISHED || c->state == TCP_ST_CLOSE_WAIT)) {
            n = sendable(c, n);
            if (n) send_new(c, d + done, n, &out);
        } else {
            n = 0;
        }
        spin_unlock_irqrestore(&tcp_lock, irq);
        if (!n) break;
        transmit(&out);
        done += n;
    }
    return (int)done;
}

void tcp_close_later(int h)
{
    struct tcp_seg out;
    out.len = 0;
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = lookup(h);
    if (c) {
        if (!c->err && (c->state == TCP_ST_ESTABLISHED || c->state == TCP_ST_CLOSE_WAIT)) {
            build(c, TCP_FIN | TCP_ACK, c->snd_nxt, NULL, 0, &out);
            c->snd_nxt++; c->fin_sent = 1;
            if (!c->slen) { c->rtime = now_ms(); c->retries = 0; c->rto = rto_of(c); }
            c->state = TCP_ST_FIN_WAIT;
        } else {
            c->state = TCP_ST_CLOSED;
        }
        c->detached = 1;
        c->detached_at = now_ms();
    }
    spin_unlock_irqrestore(&tcp_lock, irq);
    transmit(&out);
}

uint16_t tcp_local_port(int h)
{
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = lookup(h);
    uint16_t p = c ? c->lport : 0;
    spin_unlock_irqrestore(&tcp_lock, irq);
    return p;
}

/* ----------------------------------------------------------------- tests */

void tcp_test_set_tx(tcp_tx_fn fn) { s_tx = fn; }
void tcp_test_set_iss(uint32_t iss) { s_test_iss = iss; }

void tcp_test_reset(void)
{
    for (int i = 0; i < TCP_MAX_CONN; i++)
        if (tcbs[i].used) release(&tcbs[i]);
}

int tcp_test_open(uint32_t ip, uint16_t lport, uint16_t rport)
{
    uint8_t *rb = kmalloc(TCP_RBUF_SIZE), *sb = kmalloc(TCP_SBUF_SIZE);
    if (!rb || !sb) { kfree(rb); kfree(sb); return -ENOMEM; }
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    int idx = claim(ip, lport, rport, rb, sb);
    spin_unlock_irqrestore(&tcp_lock, irq);
    if (idx < 0) { kfree(rb); kfree(sb); return -EMFILE; }
    return handle_of(idx);
}

int tcp_test_state(int h)
{
    uint64_t irq;
    spin_lock_irqsave(&tcp_lock, &irq);
    struct tcb *c = lookup(h);
    int st = c ? c->state : -1;
    spin_unlock_irqrestore(&tcp_lock, irq);
    return st;
}
