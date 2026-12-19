/* ============================================================================
 * dns.h -- DNS stub resolver (A records over UDP, RFC 1035)
 *
 * Asks the DHCP-provided server (net_cfg.dns, else the gateway), retries
 * once a second, caches answers for their TTL (at most 1 hour). Thread
 * context only: dns_resolve() polls with sleep_ms().
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

#define DNS_PORT        53
#define DNS_NAME_MAX    253

/* name -> IPv4 (network order). Dotted literals are parsed without a query.
 * Returns 0, -EINVAL (bad name), -ENETDOWN, -ENOENT (NXDOMAIN or no A
 * record), -ETIMEDOUT, -EIO (server failure or malformed answer). */
int dns_resolve(const char *name, uint32_t *ip_out, uint32_t timeout_ms);

/* "a.b.c.d" -> network-order IP. Returns 0 or -EINVAL. */
int dns_parse_ipv4(const char *s, uint32_t *ip_out);

/* UDP input hook: returns 1 if the datagram was a DNS answer we wait for. */
int dns_udp_input(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                  const void *data, uint32_t len);

/* Pure helpers (exposed for tests). */
int dns_build_query(uint8_t *out, uint32_t cap, uint16_t id, const char *name);
/* Parse an answer to query id: 0 + first A record (and its TTL), or
 * -ENOENT / -EIO as dns_resolve. */
int dns_parse_answer(const uint8_t *msg, uint32_t len, uint16_t id,
                     uint32_t *ip_out, uint32_t *ttl_out);
void dns_cache_flush(void);
