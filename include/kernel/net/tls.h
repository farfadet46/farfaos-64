/* ============================================================================
 * tls.h -- TLS 1.3 / 1.2 client over a kernel TCP connection (Mbed TLS 3.6)
 *
 * Used by the HTTP client for https://. The server's certificate is checked
 * against the Mozilla root store built into the kernel (resources/certs/),
 * its dates against the kernel clock, its name against the host asked for.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

struct tls_conn;

/* Certificate check result (bits; 0 = the site is who it says it is). */
#define TLS_CERT_UNTRUSTED  0x01   /* no known authority signed it (self-signed...) */
#define TLS_CERT_EXPIRED    0x02   /* past its end date */
#define TLS_CERT_FUTURE     0x04   /* not valid yet */
#define TLS_CERT_NAME       0x08   /* issued for another name */
#define TLS_CERT_OTHER      0x10   /* revoked, bad key usage, unreadable... */
#define TLS_CERT_NOCLOCK    0x80   /* (note) the clock is not set: dates were not checked */
#define TLS_CERT_BAD        0x1F

/* flags for tls_open */
#define TLS_ALLOW_BAD_CERT  0x01   /* the user chose to go on despite a bad certificate */

/* Handshake over the open TCP handle (owned by the caller until tls_close),
 * with SNI = host. *cert gets the TLS_CERT_* bits. A bad certificate fails
 * with -EKEYREJECTED unless TLS_ALLOW_BAD_CERT (then the connection opens and
 * *cert says why it is not trusted). Other errors: -EPROTO (handshake refused
 * or broken), -ETIMEDOUT, -ECONNRESET, -ENOMEM. */
int  tls_open(int tcp, const char *host, uint64_t deadline_ms, uint32_t flags,
              struct tls_conn **out, uint32_t *cert);
/* Send all of data. 0 or a negative errno. */
int  tls_send(struct tls_conn *c, const void *data, uint32_t len, uint64_t deadline_ms);
/* Read up to max bytes: the count (> 0), 0 at the end (close_notify or TCP
 * close), or a negative errno (-ETIMEDOUT...). */
int  tls_recv(struct tls_conn *c, void *buf, uint32_t max, uint64_t deadline_ms);
/* Send close_notify and free (the TCP handle is not closed). */
void tls_close(struct tls_conn *c);
/* The negotiated protocol and cipher suite of an open connection. */
const char *tls_version(const struct tls_conn *c);
const char *tls_cipher(const struct tls_conn *c);
/* How many root certificates the kernel trusts (loads them on first use). */
int  tls_root_count(void);
