/* ============================================================================
 * dns.c -- DNS stub resolver (A records over UDP, RFC 1035)
 *
 * Ported from FarfaOS (net.c dns_resolve) with strict bounds on every read:
 * names are walked with a hop limit (compression loops), every offset is
 * checked against the message length, and only class IN / type A answers
 * are used. Truncated (TC) answers are treated as failures.
 * ============================================================================ */

#include "kernel/net/dns.h"
#include "kernel/net/net.h"
#include "kernel/errno.h"
#include "kernel/timer.h"
#include "kernel/csprng.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/event.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

#define DNS_MSG_MAX   512
#define DNS_CACHE     16
#define DNS_TTL_MAX   3600

struct dns_cache_ent {
    char     name[DNS_NAME_MAX + 1];
    uint32_t ip;
    uint64_t expires_ms;
};

static struct dns_cache_ent cache[DNS_CACHE];
static uint32_t cache_next;

/* One query in flight at a time; a second caller waits for the slot. */
static struct {
    int      busy;
    int      done;
    uint16_t id, port;
    uint32_t server;
    uint8_t  msg[DNS_MSG_MAX];
    uint32_t len;
} q;
static DEFINE_SPINLOCK(dns_lock);
/* sleep_ms() busy-halts without letting other threads run: waits block on
 * this event instead (set when the answer arrives). */
static event_t dns_ev;
static int dns_ev_ready;

static void dns_wait(uint32_t ms)
{
    if (!__atomic_load_n(&dns_ev_ready, __ATOMIC_ACQUIRE)) {
        uint64_t irq;
        spin_lock_irqsave(&dns_lock, &irq);
        if (!dns_ev_ready) {
            event_init(&dns_ev, "dns", EVENT_AUTO_RESET, 0);
            __atomic_store_n(&dns_ev_ready, 1, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&dns_lock, irq);
    }
    (void)event_wait_timeout(&dns_ev, ms);
}

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int name_eq(const char *a, const char *b)
{
    while (*a && *b && lower(*a) == lower(*b)) { a++; b++; }
    return *a == 0 && *b == 0;
}

int dns_parse_ipv4(const char *s, uint32_t *ip_out)
{
    uint32_t v = 0;
    for (int part = 0; part < 4; part++) {
        uint32_t n = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            n = n * 10 + (uint32_t)(*s - '0');
            if (++digits > 3 || n > 255) return -EINVAL;
            s++;
        }
        if (!digits) return -EINVAL;
        v = (v << 8) | n;
        if (part < 3) {
            if (*s != '.') return -EINVAL;
            s++;
        }
    }
    if (*s) return -EINVAL;
    *ip_out = htonl(v);
    return 0;
}

int dns_build_query(uint8_t *out, uint32_t cap, uint16_t id, const char *name)
{
    uint32_t n = (uint32_t)strlen(name);
    if (n == 0 || n > DNS_NAME_MAX) return -EINVAL;
    if (name[n - 1] == '.') n--;                          /* absolute form */
    if (n == 0 || cap < 12 + n + 2 + 4) return -EINVAL;
    memset(out, 0, 12);
    out[0] = (uint8_t)(id >> 8); out[1] = (uint8_t)id;
    out[2] = 0x01;                                        /* RD */
    out[5] = 1;                                           /* QDCOUNT */
    uint32_t o = 12;
    uint32_t i = 0;
    while (i < n) {
        uint32_t start = i;
        while (i < n && name[i] != '.') {
            char c = name[i];
            int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                     c == '-' || c == '_';
            if (!ok) return -EINVAL;
            i++;
        }
        uint32_t ll = i - start;
        if (ll == 0 || ll > 63) return -EINVAL;
        out[o++] = (uint8_t)ll;
        memcpy(out + o, name + start, ll);
        o += ll;
        if (i < n) {
            i++;                                          /* skip the dot */
            if (i == n) return -EINVAL;                   /* "a.." */
        }
    }
    out[o++] = 0;
    out[o++] = 0; out[o++] = 1;                           /* QTYPE A */
    out[o++] = 0; out[o++] = 1;                           /* QCLASS IN */
    return (int)o;
}

/* Skip a (possibly compressed) name at *off. Returns 0 or -EIO. */
static int skip_name(const uint8_t *m, uint32_t len, uint32_t *off)
{
    uint32_t o = *off;
    for (int hops = 0; hops < 128; hops++) {
        if (o >= len) return -EIO;
        uint8_t l = m[o];
        if (l == 0) { *off = o + 1; return 0; }
        if ((l & 0xC0) == 0xC0) {                         /* pointer ends the name here */
            if (o + 1 >= len) return -EIO;
            *off = o + 2;
            return 0;
        }
        if (l & 0xC0) return -EIO;                        /* reserved label types */
        o += 1u + l;
    }
    return -EIO;
}

int dns_parse_answer(const uint8_t *m, uint32_t len, uint16_t id, uint32_t *ip_out, uint32_t *ttl_out)
{
    if (len < 12) return -EIO;
    if (((uint16_t)(m[0] << 8) | m[1]) != id) return -EIO;
    if (!(m[2] & 0x80)) return -EIO;                      /* not a response */
    if (m[2] & 0x02) return -EIO;                         /* truncated */
    uint8_t rcode = m[3] & 0x0F;
    if (rcode == 3) return -ENOENT;                       /* NXDOMAIN */
    if (rcode != 0) return -EIO;
    uint32_t qd = (uint32_t)(m[4] << 8) | m[5];
    uint32_t an = (uint32_t)(m[6] << 8) | m[7];
    uint32_t o = 12;
    for (uint32_t i = 0; i < qd; i++) {
        if (skip_name(m, len, &o)) return -EIO;
        o += 4;
        if (o > len) return -EIO;
    }
    for (uint32_t i = 0; i < an; i++) {
        if (skip_name(m, len, &o)) return -EIO;
        if (o + 10 > len) return -EIO;
        uint16_t type = (uint16_t)((m[o] << 8) | m[o + 1]);
        uint16_t cls = (uint16_t)((m[o + 2] << 8) | m[o + 3]);
        uint32_t ttl = ((uint32_t)m[o + 4] << 24) | ((uint32_t)m[o + 5] << 16) |
                       ((uint32_t)m[o + 6] << 8) | m[o + 7];
        uint16_t rdl = (uint16_t)((m[o + 8] << 8) | m[o + 9]);
        o += 10;
        if (o + rdl > len) return -EIO;
        if (type == 1 && cls == 1 && rdl == 4) {
            uint32_t ip;
            memcpy(&ip, m + o, 4);                        /* stays network order */
            *ip_out = ip;
            if (ttl_out) *ttl_out = ttl;
            return 0;
        }
        o += rdl;                                         /* CNAME and others */
    }
    return -ENOENT;
}

int dns_udp_input(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                  const void *data, uint32_t len)
{
    int mine = 0;
    uint64_t irq;
    spin_lock_irqsave(&dns_lock, &irq);
    if (q.busy && !q.done && src_port == DNS_PORT && dst_port == q.port && src_ip == q.server &&
        len >= 2 && len <= DNS_MSG_MAX) {
        const uint8_t *m = (const uint8_t *)data;
        if (((uint16_t)(m[0] << 8) | m[1]) == q.id) {
            memcpy(q.msg, m, len);
            q.len = len;
            q.done = 1;
            mine = 1;
        }
    }
    spin_unlock_irqrestore(&dns_lock, irq);
    if (mine && __atomic_load_n(&dns_ev_ready, __ATOMIC_ACQUIRE))
        event_set(&dns_ev);
    return mine;
}

static int cache_get(const char *name, uint32_t *ip)
{
    uint64_t now = now_ms();
    int hit = 0;
    uint64_t irq;
    spin_lock_irqsave(&dns_lock, &irq);
    for (int i = 0; i < DNS_CACHE; i++)
        if (cache[i].name[0] && cache[i].expires_ms > now && name_eq(cache[i].name, name)) {
            *ip = cache[i].ip;
            hit = 1;
            break;
        }
    spin_unlock_irqrestore(&dns_lock, irq);
    return hit;
}

static void cache_put(const char *name, uint32_t ip, uint32_t ttl)
{
    if (ttl > DNS_TTL_MAX) ttl = DNS_TTL_MAX;
    if (ttl == 0) return;
    uint64_t irq;
    spin_lock_irqsave(&dns_lock, &irq);
    struct dns_cache_ent *e = &cache[cache_next++ % DNS_CACHE];
    uint32_t n = (uint32_t)strlen(name);
    if (n > DNS_NAME_MAX) n = DNS_NAME_MAX;
    memcpy(e->name, name, n);
    e->name[n] = 0;
    e->ip = ip;
    e->expires_ms = now_ms() + (uint64_t)ttl * 1000u;
    spin_unlock_irqrestore(&dns_lock, irq);
}

void dns_cache_flush(void)
{
    uint64_t irq;
    spin_lock_irqsave(&dns_lock, &irq);
    memset(cache, 0, sizeof cache);
    spin_unlock_irqrestore(&dns_lock, irq);
}

int dns_resolve(const char *name, uint32_t *ip_out, uint32_t timeout_ms)
{
    if (!name || !ip_out) return -EINVAL;
    if (dns_parse_ipv4(name, ip_out) == 0) return 0;
    if (name_eq(name, "localhost")) { *ip_out = MAKE_IP(127, 0, 0, 1); return 0; }
    if (cache_get(name, ip_out)) return 0;
    if (!net_cfg.configured) return -ENETDOWN;
    uint32_t server = net_cfg.dns ? net_cfg.dns : net_cfg.gateway;
    if (!server) return -ENETDOWN;

    uint8_t query[DNS_MSG_MAX];
    uint16_t rnd[2];
    csprng_fill(rnd, sizeof rnd);
    int qlen = dns_build_query(query, sizeof query, rnd[0], name);
    if (qlen < 0) return qlen;

    uint64_t deadline = now_ms() + timeout_ms;
    for (;;) {                                            /* claim the query slot */
        uint64_t irq;
        int got = 0;
        spin_lock_irqsave(&dns_lock, &irq);
        if (!q.busy) {
            q.busy = 1; q.done = 0; q.len = 0;
            q.id = rnd[0];
            q.port = (uint16_t)(49152u + rnd[1] % 16384u);
            q.server = server;
            got = 1;
        }
        spin_unlock_irqrestore(&dns_lock, irq);
        if (got) break;
        if (now_ms() >= deadline) return -ETIMEDOUT;
        dns_wait(20);
    }

    int ret = -ETIMEDOUT;
    uint64_t next_send = 0;
    while (now_ms() < deadline) {
        if (now_ms() >= next_send) {
            udp_send(server, q.port, DNS_PORT, query, (uint32_t)qlen);
            next_send = now_ms() + 1000;
        }
        if (__atomic_load_n(&q.done, __ATOMIC_ACQUIRE)) {
            uint32_t ttl = 0;
            ret = dns_parse_answer(q.msg, q.len, q.id, ip_out, &ttl);
            if (ret == 0) cache_put(name, *ip_out, ttl);
            break;
        }
        dns_wait(50);
    }
    uint64_t irq;
    spin_lock_irqsave(&dns_lock, &irq);
    q.busy = 0;
    spin_unlock_irqrestore(&dns_lock, irq);
    return ret;
}
