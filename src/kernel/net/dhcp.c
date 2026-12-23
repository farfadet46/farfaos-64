/* ============================================================================
 * dhcp.c -- DHCP client (RFC 2131)
 *
 * dhcp_discover() starts; dhcp_tick(), called by the network thread
 * (net/nic.c) while the active adapter has a link, sends again what was not
 * answered (2 s, 4 s, ... 32 s) and renews the lease from its half on. The
 * configuration changes only when an ACK arrives; a lease that runs out, or
 * a NAK, starts over.
 * ============================================================================ */

#include "kernel/net/net.h"
#include "kernel/net/ntp_client.h"
#include "kernel/csprng.h"
#include "kernel/klog.h"
#include "kernel/sched/spinlock.h"
#include "kernel/timer.h"
#include "libc/string.h"

enum { ST_IDLE = 0, ST_SELECTING, ST_REQUESTING, ST_BOUND, ST_RENEWING };

#define FIRST_RETRY_MS   2000u
#define MAX_RETRY_MS    32000u
#define RENEW_RETRY_MS  60000u
#define REQUEST_TRIES       4u

static DEFINE_SPINLOCK(s_lock);
static int s_state;
static uint32_t s_xid, s_tries, s_wait;
static uint64_t s_sent, s_renew_at, s_expire_at;
static struct dhcp_lease s_offer;

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

static uint8_t *opt_add(uint8_t *p, uint8_t code, uint8_t len, const void *data)
{
    *p++ = code;
    *p++ = len;
    memcpy(p, data, len);
    return p + len;
}

/* Send a DISCOVER, or a REQUEST for the offer (REQUESTING) or for the
 * address in use (RENEWING). */
static void transmit(uint8_t type, int state, uint32_t xid, const struct dhcp_lease *of)
{
    struct dhcp_packet pkt;
    static const char host[] = "farfaos";
    static const uint8_t params[] = { 1, 3, 6, 15, 28, 51, 58 };
    uint8_t id[7];
    memset(&pkt, 0, sizeof pkt);
    pkt.op = 1;
    pkt.htype = 1;
    pkt.hlen = 6;
    pkt.xid = htonl(xid);
    pkt.flags = htons(0x8000);                   /* answer by broadcast */
    if (state == ST_RENEWING) pkt.ciaddr = net_cfg.ip;
    memcpy(pkt.chaddr, net_cfg.mac, MAC_LEN);
    pkt.magic = htonl(DHCP_MAGIC_COOKIE);
    uint8_t *o = pkt.options;
    o = opt_add(o, 53, 1, &type);
    id[0] = 1;
    memcpy(id + 1, net_cfg.mac, MAC_LEN);
    o = opt_add(o, 61, sizeof id, id);
    if (type == DHCP_REQUEST && state != ST_RENEWING) {
        o = opt_add(o, 50, 4, &of->ip);
        o = opt_add(o, 54, 4, &of->server);
    }
    o = opt_add(o, 12, sizeof host - 1, host);
    o = opt_add(o, 55, sizeof params, params);
    *o++ = 0xFF;
    udp_send(0xFFFFFFFF, DHCP_CLIENT_PORT, DHCP_SERVER_PORT, &pkt, (uint32_t)(o - (uint8_t *)&pkt));
}

void dhcp_discover(void)
{
    uint64_t fl;
    uint32_t xid;
    csprng_fill(&xid, sizeof xid);
    spin_lock_irqsave(&s_lock, &fl);
    s_xid = xid;
    s_state = ST_SELECTING;
    s_tries = 0;
    s_wait = FIRST_RETRY_MS;
    s_sent = now_ms();
    spin_unlock_irqrestore(&s_lock, fl);
    transmit(DHCP_DISCOVER, ST_SELECTING, xid, NULL);
    klog(LOG_DEBUG, "net", "Discover sent");
}

void dhcp_stop(void)
{
    uint64_t fl;
    spin_lock_irqsave(&s_lock, &fl);
    s_state = ST_IDLE;
    net_cfg.configured = 0;
    net_cfg.ip = 0;
    spin_unlock_irqrestore(&s_lock, fl);
}

void dhcp_tick(uint64_t now)
{
    uint64_t fl;
    int send = 0, restart = 0;
    struct dhcp_lease of;
    spin_lock_irqsave(&s_lock, &fl);
    switch (s_state) {
    case ST_SELECTING:
        if (now - s_sent >= s_wait) send = DHCP_DISCOVER;
        break;
    case ST_REQUESTING:
        if (now - s_sent < s_wait) break;
        if (++s_tries >= REQUEST_TRIES) restart = 1;
        else send = DHCP_REQUEST;
        break;
    case ST_BOUND:
        if (now >= s_renew_at) { s_state = ST_RENEWING; send = DHCP_REQUEST; }
        break;
    case ST_RENEWING:
        if (now >= s_expire_at) { restart = 1; net_cfg.configured = 0; net_cfg.ip = 0; }
        else if (now - s_sent >= RENEW_RETRY_MS) send = DHCP_REQUEST;
        break;
    default:
        break;
    }
    if (send) {
        s_sent = now;
        if (s_state != ST_RENEWING) s_wait = s_wait * 2 > MAX_RETRY_MS ? MAX_RETRY_MS : s_wait * 2;
    }
    int state = s_state;
    uint32_t xid = s_xid;
    of = s_offer;
    spin_unlock_irqrestore(&s_lock, fl);
    if (restart) dhcp_discover();
    else if (send) transmit((uint8_t)send, state, xid, &of);
}

int dhcp_parse(const void *data, uint32_t len, uint32_t xid, const uint8_t mac[6], struct dhcp_lease *l)
{
    const struct dhcp_packet *p = data;
    const uint32_t head = (uint32_t)__builtin_offsetof(struct dhcp_packet, options);
    int type = 0;
    memset(l, 0, sizeof *l);
    if (len < head || p->op != 2 || ntohl(p->xid) != xid || ntohl(p->magic) != DHCP_MAGIC_COOKIE ||
        memcmp(p->chaddr, mac, 6))
        return 0;
    l->ip = p->yiaddr;
    const uint8_t *o = p->options;
    uint32_t n = len - head, i = 0;
    while (i < n) {
        uint8_t code = o[i++];
        if (code == 0xFF) break;
        if (code == 0) continue;
        if (i >= n) break;
        uint8_t ol = o[i++];
        if (ol > n - i) break;
        uint32_t v = 0;
        if (ol >= 4) memcpy(&v, o + i, 4);
        switch (code) {
        case 1:  if (ol == 4) l->subnet = v; break;
        case 3:  if (ol >= 4) l->gateway = v; break;
        case 6:  if (ol >= 4) l->dns = v; break;
        case 51: if (ol == 4) l->lease_s = ntohl(v); break;
        case 53: if (ol == 1) type = o[i]; break;
        case 54: if (ol == 4) l->server = v; break;
        case 58: if (ol == 4) l->renew_s = ntohl(v); break;
        default: break;
        }
        i += ol;
    }
    if (!l->dns) l->dns = l->gateway;
    if (!l->subnet) l->subnet = MAKE_IP(255, 255, 255, 0);
    if (l->lease_s < 60) l->lease_s = l->lease_s ? 60 : 86400;
    if (!l->renew_s || l->renew_s >= l->lease_s) l->renew_s = l->lease_s / 2;
    return type;
}

#define IP4(v) (uint64_t)((v) & 0xFF), (uint64_t)(((v) >> 8) & 0xFF), \
               (uint64_t)(((v) >> 16) & 0xFF), (uint64_t)(((v) >> 24) & 0xFF)

void dhcp_handle(const void *data, uint32_t len)
{
    struct dhcp_lease l;
    uint64_t fl, now = now_ms();
    int request = 0, bound = 0, restart = 0, renewed = 0;
    spin_lock_irqsave(&s_lock, &fl);
    uint32_t xid = s_xid;
    int type = s_state == ST_IDLE ? 0 : dhcp_parse(data, len, xid, net_cfg.mac, &l);
    if (type == DHCP_OFFER && s_state == ST_SELECTING && l.ip) {
        s_offer = l;
        s_state = ST_REQUESTING;
        s_tries = 0;
        s_wait = FIRST_RETRY_MS;
        s_sent = now;
        request = 1;
    } else if (type == DHCP_ACK && (s_state == ST_REQUESTING || s_state == ST_RENEWING) && l.ip) {
        renewed = s_state == ST_RENEWING;
        net_cfg.ip = l.ip;
        net_cfg.subnet = l.subnet;
        net_cfg.gateway = l.gateway;
        net_cfg.dns = l.dns;
        net_cfg.configured = 1;
        s_renew_at = now + (uint64_t)l.renew_s * 1000u;
        s_expire_at = now + (uint64_t)l.lease_s * 1000u;
        s_state = ST_BOUND;
        bound = 1;
    } else if (type == DHCP_NAK && (s_state == ST_REQUESTING || s_state == ST_RENEWING)) {
        net_cfg.configured = 0;
        net_cfg.ip = 0;
        restart = 1;
    }
    spin_unlock_irqrestore(&s_lock, fl);
    if (request) transmit(DHCP_REQUEST, ST_REQUESTING, xid, &l);
    if (restart) dhcp_discover();
    if (bound && !renewed) {
        klog(LOG_INFO, "net", "DHCP: IP %u.%u.%u.%u, GW %u.%u.%u.%u, DNS %u.%u.%u.%u", IP4(l.ip), IP4(l.gateway),
             IP4(l.dns));
        ntp_client_kick();
    }
}
