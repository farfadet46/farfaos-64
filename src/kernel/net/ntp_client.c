/* ============================================================================
 * ntp_client.c -- SNTP client (FarfaOS)
 *
 * Queries public NTP servers over UDP (RFC 4330 subset) and steps/slews the
 * wall clock through ke_ntp_adjtime() when the network is configured.
 * Patterned on the DNS stub resolver (dns.c): one query in flight, replies
 * demultiplexed in ntp_udp_input(), waits on events (never sleep_ms).
 *
 * The thread retries every minute while unsynced, then re-syncs hourly;
 * ntp_client_kick() (the Paramètres "Synchro NTP" button) wakes it at once.
 * A manual clock set in Paramètres supersedes NTP (wall clock policy), but
 * the next successful round to discipline the clock again.
 * ============================================================================ */

#include "kernel/net/ntp_client.h"
#include "kernel/net/dns.h"
#include "kernel/net/net.h"
#include "kernel/time/wall_clock.h"
#include "kernel/time/ntp_adj.h"
#include "kernel/time.h"
#include "kernel/errno.h"
#include "kernel/timer.h"
#include "kernel/csprng.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/event.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"
#include "libc/string.h"

#define NTP_PORT        123
#define NTP_PKT_LEN     48
#define NTP_UNIX_EPOCH_DIFF 2208988800LL   /* 1900 -> 1970, seconds */
#define FT_UNIX_EPOCH_DIFF  11644473600LL  /* 1601 -> 1970, seconds */
#define FT_PER_SEC      10000000LL         /* FILETIME ticks (100 ns) per second */
#define NTP_QUERY_MS    5000
#define NTP_RETRY_MS    60000
#define NTP_RESYNC_MS   3600000

static const char *const ntp_servers[] = {
    "pool.ntp.org",
    "time.google.com",
    "time.cloudflare.com",
};
#define NTP_SERVERS_N (sizeof ntp_servers / sizeof ntp_servers[0])

/* One query in flight at a time (mirrors the DNS resolver slot). */
static struct {
    int      busy;
    int      done;
    uint16_t port;
    uint32_t server;                 /* network order */
    uint8_t  tx_ts[8];               /* our transmit timestamp, echoed back */
    uint8_t  msg[NTP_PKT_LEN];
    uint32_t len;
    int64_t  recv_ft;                /* FILETIME when the reply landed */
} q;
static DEFINE_SPINLOCK(ntp_lock);

static event_t done_ev, kick_ev;
static int     events_ready;
static int     started;
static volatile int state = NTP_OFFLINE;
static volatile int64_t last_sync;   /* unix seconds, 0 = never */

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

static void set_state(int s)
{
    __atomic_store_n(&state, s, __ATOMIC_RELEASE);
}

static void ensure_events(void)
{
    if (__atomic_load_n(&events_ready, __ATOMIC_ACQUIRE)) return;
    event_init(&done_ev, "ntp-done", EVENT_AUTO_RESET, 0);
    event_init(&kick_ev, "ntp-kick", EVENT_AUTO_RESET, 0);
    __atomic_store_n(&events_ready, 1, __ATOMIC_RELEASE);
}

/* Sleep up to ms, waking early on kick. Returns 1 if kicked. */
static int wait_ms(uint32_t ms)
{
    ensure_events();
    return event_wait_timeout(&kick_ev, ms) ? 1 : 0;
}

/* NTP timestamp (sec, frac since 1900) -> FILETIME ticks. Validates the
 * resulting year range (2000..2100) so a bogus server cannot step the
 * clock into nonsense; returns 0 and clears *ok outside it. */
static int64_t ntp_ts_to_ft(uint32_t sec, uint32_t frac, int *ok)
{
    int64_t unix_s = (int64_t)sec - NTP_UNIX_EPOCH_DIFF;
    *ok = unix_s >= 946684800LL && unix_s <= 4102444800LL;
    if (!*ok) return 0;
    return (unix_s + FT_UNIX_EPOCH_DIFF) * FT_PER_SEC
         + (int64_t)(((uint64_t)frac * (uint64_t)FT_PER_SEC) >> 32);
}

static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* FILETIME -> NTP timestamp fields. */
static void ft_to_ntp_ts(int64_t ft, uint8_t *out)
{
    int64_t unix_s = ft / FT_PER_SEC - FT_UNIX_EPOCH_DIFF;
    uint64_t frac = (uint64_t)(ft % FT_PER_SEC);
    put32be(out, (uint32_t)(unix_s + NTP_UNIX_EPOCH_DIFF));
    put32be(out + 4, (uint32_t)((frac << 32) / (uint64_t)FT_PER_SEC));
}

int ntp_udp_input(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                  const void *data, uint32_t len)
{
    int64_t recv_ft = (int64_t)KeQuerySystemTime();
    int mine = 0;
    uint64_t irq;

    spin_lock_irqsave(&ntp_lock, &irq);
    if (q.busy && !q.done && src_port == NTP_PORT && dst_port == q.port
        && src_ip == q.server && len >= NTP_PKT_LEN && len <= NTP_PKT_LEN) {
        memcpy(q.msg, data, NTP_PKT_LEN);
        q.len = len;
        q.recv_ft = recv_ft;
        q.done = 1;
        mine = 1;
    }
    spin_unlock_irqrestore(&ntp_lock, irq);
    if (mine && __atomic_load_n(&events_ready, __ATOMIC_ACQUIRE))
        event_set(&done_ev);
    return mine;
}

/* One query against one server name. 0 on success (clock disciplined). */
static int ntp_query_one(const char *name)
{
    uint32_t ip;
    uint8_t pkt[NTP_PKT_LEN];
    int64_t t1_ft;
    uint64_t irq;
    int got = 0;
    uint64_t deadline;
    uint16_t rnd[1];

    if (dns_resolve(name, &ip, 3000) != 0) {
        klog(LOG_DEBUG, "ntp", "%s: DNS failed", name);
        return -1;
    }
    csprng_fill(rnd, sizeof rnd);

    /* Claim the query slot. */
    spin_lock_irqsave(&ntp_lock, &irq);
    if (!q.busy) {
        q.busy = 1; q.done = 0; q.len = 0;
        q.port = (uint16_t)(49152u + rnd[0] % 16384u);
        q.server = ip;
        got = 1;
    }
    spin_unlock_irqrestore(&ntp_lock, irq);
    if (!got) return -1;   /* another round is running (should not happen) */

    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0x23;         /* LI=0, version=4, mode=3 (client) */
    pkt[2] = 6;            /* poll: 64 s */
    pkt[3] = 0xEC;         /* precision ~2^-20 s */
    t1_ft = (int64_t)KeQuerySystemTime();
    ft_to_ntp_ts(t1_ft, pkt + 40);
    spin_lock_irqsave(&ntp_lock, &irq);
    memcpy(q.tx_ts, pkt + 40, 8);
    spin_unlock_irqrestore(&ntp_lock, irq);

    ensure_events();
    deadline = now_ms() + NTP_QUERY_MS;
    {
        uint64_t next_send = 0;
        while (now_ms() < deadline) {
            if (now_ms() >= next_send) {
                udp_send(ip, q.port, NTP_PORT, pkt, NTP_PKT_LEN);
                next_send = now_ms() + 1000;
            }
            if (__atomic_load_n(&q.done, __ATOMIC_ACQUIRE))
                break;
            (void)event_wait_timeout(&done_ev, 50);
        }
    }

    int ret = -ETIMEDOUT;
    if (__atomic_load_n(&q.done, __ATOMIC_ACQUIRE)) {
        const uint8_t *m = q.msg;
        uint8_t mode = m[0] & 7u;
        uint8_t li = m[0] >> 6;
        uint8_t stratum = m[1];
        int ok2, ok3;
        int64_t ft2, ft3, off100;
        if (mode == 4 || mode == 5) {
            if (li != 3 && stratum >= 1 && stratum <= 15
                && !memcmp(m + 24, q.tx_ts, 8)) {
                ft2 = ntp_ts_to_ft(get32be(m + 32), get32be(m + 36), &ok2);
                ft3 = ntp_ts_to_ft(get32be(m + 40), get32be(m + 44), &ok3);
                if (ok2 && ok3 && ft3 >= ft2) {
                    off100 = ((ft2 - t1_ft) + (ft3 - q.recv_ft)) / 2;
                    /* Reject absurd steps (> ~1 year); the discipline
                     * validates the target on top of this. */
                    if (off100 > 366LL * 86400 * FT_PER_SEC
                        || off100 < -366LL * 86400 * FT_PER_SEC) {
                        klog(LOG_WARN, "ntp", "%s: implausible offset", name);
                    } else {
                        ntp_adj_t adj;
                        adj.offset_ns = off100 * 100;
                        adj.freq_ppb = 0;
                        ke_ntp_adjtime(&adj);
                        klog(LOG_INFO, "ntp", "%s: synced, offset %lld ms",
                             name, (long long)(off100 / (FT_PER_SEC / 1000)));
                        ret = 0;
                    }
                }
            }
        }
        if (ret != 0)
            klog(LOG_DEBUG, "ntp", "%s: unusable reply (mode %u stratum %u)",
                 name, mode, stratum);
    } else {
        klog(LOG_DEBUG, "ntp", "%s: no reply", name);
    }

    spin_lock_irqsave(&ntp_lock, &irq);
    q.busy = 0;
    spin_unlock_irqrestore(&ntp_lock, irq);
    return ret;
}

/* Try every server once. 0 if one answered. */
static int ntp_sync_round(void)
{
    uint32_t i;
    set_state(NTP_SYNCING);
    for (i = 0; i < NTP_SERVERS_N; i++) {
        if (ntp_query_one(ntp_servers[i]) == 0) {
            __atomic_store_n(&last_sync, (int64_t)time_now(), __ATOMIC_RELEASE);
            set_state(NTP_SYNCED);
            return 0;
        }
    }
    set_state(net_cfg.configured ? NTP_WAITING : NTP_OFFLINE);
    return -1;
}

static void ntp_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (!net_cfg.configured) {
            set_state(NTP_OFFLINE);
            (void)wait_ms(5000);
            continue;
        }
        if (ntp_sync_round() == 0)
            (void)wait_ms(NTP_RESYNC_MS);
        else
            (void)wait_ms(NTP_RETRY_MS);
    }
}

void ntp_client_start(void)
{
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    ensure_events();
    if (kthread_create(ntp_thread, (void *)0, 65536u) < 0) {
        klog(LOG_WARN, "ntp", "sync thread create failed");
        __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    }
}

void ntp_client_kick(void)
{
    ntp_client_start();
    ensure_events();
    event_set(&kick_ev);
}

int ntp_client_state(void)
{
    return __atomic_load_n(&state, __ATOMIC_ACQUIRE);
}

int64_t ntp_client_last_sync(void)
{
    return __atomic_load_n(&last_sync, __ATOMIC_ACQUIRE);
}
