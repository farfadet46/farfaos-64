/* ============================================================================
 * tls.h -- TLS 1.2 client over a kernel TCP connection (Mbed TLS 3.6)
 *
 * Used by the HTTP client for https://. The connection is encrypted, but the
 * server's certificate is NOT verified yet (no root certificate store): a
 * network attacker could pretend to be the site. Callers must say so.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

struct tls_conn;

/* Handshake over the open TCP handle (owned by the caller until tls_close),
 * with SNI = host. Returns 0 and *out, or -EPROTO (handshake refused or
 * broken), -ETIMEDOUT, -ECONNRESET, -ENOMEM. */
int  tls_open(int tcp, const char *host, uint64_t deadline_ms, struct tls_conn **out);
/* Send all of data. 0 or a negative errno. */
int  tls_send(struct tls_conn *c, const void *data, uint32_t len, uint64_t deadline_ms);
/* Read up to max bytes: the count (> 0), 0 at the end (close_notify or TCP
 * close), or a negative errno (-ETIMEDOUT...). */
int  tls_recv(struct tls_conn *c, void *buf, uint32_t max, uint64_t deadline_ms);
/* Send close_notify and free (the TCP handle is not closed). */
void tls_close(struct tls_conn *c);
/* The negotiated cipher suite name of an open connection ("" if none). */
const char *tls_cipher(const struct tls_conn *c);
