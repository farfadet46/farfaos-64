/* ============================================================================
 * tls.c -- TLS 1.2 client for the kernel (see kernel/net/tls.h)
 *
 * The glue Mbed TLS needs: memory (kmalloc), randomness (the kernel CSPRNG)
 * and a transport (kernel TCP, with the caller's deadline). Configuration:
 * src/libs/mbedtls_port/include/farfa_mbedtls_config.h.
 * ============================================================================ */

#include "kernel/net/tls.h"
#include "kernel/net/tcp.h"
#include "kernel/mm/heap.h"
#include "kernel/csprng.h"
#include "kernel/timer.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "libc/string.h"

#include "mbedtls/ssl.h"
#include "mbedtls/error.h"

struct tls_conn {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config  conf;
    int                 tcp;
    uint64_t            deadline;   /* of the current call */
    int                 tcp_err;    /* last transport error (negative errno) */
};

/* ---- what Mbed TLS asks of the platform ---- */

void *farfa_tls_calloc(unsigned long n, unsigned long size)
{
    if (size && n > (~0ul) / size) return NULL;
    return kmalloc_zeroed((size_t)(n * size));
}

void farfa_tls_free(void *p)
{
    if (p) kfree(p);
}

static int rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    csprng_fill(out, len);
    return 0;
}

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

static uint32_t left(const struct tls_conn *c)
{
    uint64_t n = now_ms();
    return c->deadline > n ? (uint32_t)(c->deadline - n > 0xFFFFFFFFull ? 0xFFFFFFFFu : c->deadline - n) : 1u;
}

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    struct tls_conn *c = ctx;
    if (len > 0x7FFFFFFF) len = 0x7FFFFFFF;
    int r = tcp_send(c->tcp, buf, (uint32_t)len, left(c));
    if (r) { c->tcp_err = r; return MBEDTLS_ERR_SSL_INTERNAL_ERROR; }
    return (int)len;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    struct tls_conn *c = ctx;
    if (len > 0x7FFFFFFF) len = 0x7FFFFFFF;
    if (now_ms() >= c->deadline) { c->tcp_err = -ETIMEDOUT; return MBEDTLS_ERR_SSL_TIMEOUT; }
    int got = tcp_recv(c->tcp, buf, (uint32_t)len, left(c));
    if (got > 0) return got;
    if (got == 0) return 0;                            /* EOF */
    c->tcp_err = got;
    return got == -ETIMEDOUT ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int map_err(struct tls_conn *c, int r)
{
    if (c->tcp_err) return c->tcp_err;
    if (r == MBEDTLS_ERR_SSL_TIMEOUT) return -ETIMEDOUT;
    if (r == MBEDTLS_ERR_SSL_ALLOC_FAILED) return -ENOMEM;
    return -EPROTO;
}

/* ---- the API ---- */

int tls_open(int tcp, const char *host, uint64_t deadline_ms, struct tls_conn **out)
{
    static const char *alpn[] = { "http/1.1", NULL };
    struct tls_conn *c = kmalloc_zeroed(sizeof *c);
    int r;
    *out = NULL;
    if (!c) return -ENOMEM;
    c->tcp = tcp;
    c->deadline = deadline_ms;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) goto fail;
    /* No root store yet: the server is not authenticated (see tls.h). */
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&c->conf, rng, NULL);
    (void)mbedtls_ssl_conf_alpn_protocols(&c->conf, alpn);
    r = mbedtls_ssl_setup(&c->ssl, &c->conf);
    if (r) goto fail;
    if (host && host[0]) {
        r = mbedtls_ssl_set_hostname(&c->ssl, host);
        if (r) goto fail;
    }
    mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
    while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (now_ms() >= c->deadline) { c->tcp_err = -ETIMEDOUT; break; }
            continue;
        }
        break;
    }
    if (r) goto fail;
    klog(LOG_INFO, "tls", "%s: %s (certificate not verified)", host ? host : "?",
         mbedtls_ssl_get_ciphersuite(&c->ssl));
    *out = c;
    return 0;
fail:
    {
        int e = map_err(c, r);
        klog(LOG_WARN, "tls", "%s: handshake failed (mbedtls -0x%04x, errno %d)", host ? host : "?",
             (uint64_t)(uint32_t)-r, (uint64_t)(int64_t)e);
        mbedtls_ssl_free(&c->ssl);
        mbedtls_ssl_config_free(&c->conf);
        kfree(c);
        return e;
    }
}

int tls_send(struct tls_conn *c, const void *data, uint32_t len, uint64_t deadline_ms)
{
    const unsigned char *p = data;
    c->deadline = deadline_ms;
    while (len) {
        int r = mbedtls_ssl_write(&c->ssl, p, len);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (now_ms() >= c->deadline) return -ETIMEDOUT;
            continue;
        }
        if (r < 0) return map_err(c, r);
        p += r;
        len -= (uint32_t)r;
    }
    return 0;
}

int tls_recv(struct tls_conn *c, void *buf, uint32_t max, uint64_t deadline_ms)
{
    c->deadline = deadline_ms;
    for (;;) {
        int r = mbedtls_ssl_read(&c->ssl, buf, max);
        if (r > 0) return r;
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE ||
            r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            if (now_ms() >= c->deadline) return -ETIMEDOUT;
            continue;
        }
        /* a server that just drops TCP without close_notify: treat as the end */
        if (c->tcp_err == 0 && r == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
        return map_err(c, r);
    }
}

void tls_close(struct tls_conn *c)
{
    if (!c) return;
    c->deadline = now_ms() + 500;
    (void)mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    kfree(c);
}

const char *tls_cipher(const struct tls_conn *c)
{
    const char *s = c ? mbedtls_ssl_get_ciphersuite(&c->ssl) : NULL;
    return s ? s : "";
}
