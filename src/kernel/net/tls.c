/* ============================================================================
 * tls.c -- TLS 1.2 client for the kernel (see kernel/net/tls.h)
 *
 * The glue Mbed TLS needs: memory (kmalloc), randomness (the kernel CSPRNG),
 * locks (kernel mutexes), the clock (kernel UTC time), the root certificates
 * (build/generated/ca_roots.c, from resources/certs/) and a transport (kernel
 * TCP, with the caller's deadline). Configuration:
 * src/libs/mbedtls_port/include/farfa_mbedtls_config.h.
 * ============================================================================ */

#include "kernel/net/tls.h"
#include "kernel/net/tcp.h"
#include "kernel/mm/heap.h"
#include "kernel/csprng.h"
#include "kernel/timer.h"
#include "kernel/time.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "libc/string.h"

#include "kernel/sched/mutex.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"

#include "mbedtls/ssl.h"
#include "mbedtls/error.h"
#include "mbedtls/threading.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/platform_util.h"
#include "psa/crypto.h"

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

/* ---- the clock ---- */

long long farfa_tls_time(long long *t)
{
    long long now = (long long)time_now();         /* UTC, 0 while the clock is not set */
    if (t) *t = now;
    return now;
}

struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *tt, struct tm *tm_buf)
{
    struct datetime d;
    time_to_datetime((time_t)*tt, 0, &d);
    memset(tm_buf, 0, sizeof *tm_buf);
    tm_buf->tm_year = (int)d.year - 1900;
    tm_buf->tm_mon = (int)d.month - 1;
    tm_buf->tm_mday = d.day;
    tm_buf->tm_hour = d.hour;
    tm_buf->tm_min = d.minute;
    tm_buf->tm_sec = d.second;
    tm_buf->tm_wday = d.weekday;
    return tm_buf;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    return (mbedtls_ms_time_t)(uptime_ns() / 1000000ull);
}

/* ---- the root certificates ---- */

extern const uint32_t farfa_ca_roots_count, farfa_ca_roots_len;
extern const uint8_t farfa_ca_roots[];
static mbedtls_x509_crt s_roots;
static int s_nroots;

/* Parse the built-in store once (called inside tls_global_init). */
static void load_roots(void)
{
    uint32_t off = 0;
    mbedtls_x509_crt_init(&s_roots);
    while (off + 4 <= farfa_ca_roots_len) {
        const uint8_t *p = farfa_ca_roots + off;
        uint32_t len;
        if (p[0] != 0x30) break;                       /* SEQUENCE */
        if (p[1] == 0x82) len = 4u + ((uint32_t)p[2] << 8 | p[3]);
        else if (p[1] == 0x81) len = 3u + p[2];
        else if (p[1] == 0x83 && off + 5 <= farfa_ca_roots_len)
            len = 5u + ((uint32_t)p[2] << 16 | (uint32_t)p[3] << 8 | p[4]);
        else break;
        if (off + len > farfa_ca_roots_len) break;
        if (mbedtls_x509_crt_parse_der(&s_roots, p, len) == 0) s_nroots++;
        off += len;
    }
    klog(LOG_INFO, "tls", "%d of %u root certificates loaded", (uint64_t)s_nroots,
         (uint64_t)farfa_ca_roots_count);
}

/* PSA's random generator (MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG): the kernel CSPRNG. */
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *ctx, uint8_t *out,
                                             size_t size, size_t *len)
{
    (void)ctx;
    csprng_fill(out, size);
    *len = size;
    return PSA_SUCCESS;
}

/* MBEDTLS_THREADING_ALT: PSA keeps its keys in global slots, and the page,
 * its style sheets and its images load on parallel threads. */
static void mtx_init(mbedtls_threading_mutex_t *m)
{
    mutex_t *k = kmalloc_zeroed(sizeof *k);
    m->k = k;
    m->is_valid = k != NULL;
    if (k) mutex_init(k, "mbedtls");
}

static void mtx_free(mbedtls_threading_mutex_t *m)
{
    if (m->k) kfree(m->k);
    m->k = NULL;
    m->is_valid = 0;
}

static int mtx_lock(mbedtls_threading_mutex_t *m)
{
    if (!m->is_valid) return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
    mutex_lock((mutex_t *)m->k);
    return 0;
}

static int mtx_unlock(mbedtls_threading_mutex_t *m)
{
    if (!m->is_valid) return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
    mutex_unlock((mutex_t *)m->k);
    return 0;
}

/* Once, before the first connection: locks, then PSA. */
static int tls_global_init(void)
{
    static DEFINE_SPINLOCK(once_lock);
    static volatile int state;              /* 0 not yet, 1 running, 2 done, 3 failed */
    uint64_t irq;
    int mine = 0;
    spin_lock_irqsave(&once_lock, &irq);
    if (state == 0) { state = 1; mine = 1; }
    spin_unlock_irqrestore(&once_lock, irq);
    if (mine) {
        mbedtls_threading_set_alt(mtx_init, mtx_free, mtx_lock, mtx_unlock);
        state = psa_crypto_init() == PSA_SUCCESS ? 2 : 3;
        if (state == 2) load_roots();
        if (state == 3) klog(LOG_ERROR, "tls", "PSA crypto init failed");
    }
    while (state == 1) yield();
    return state == 2 ? 0 : -EPROTO;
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

int tls_root_count(void)
{
    return tls_global_init() ? 0 : s_nroots;
}

/* Mbed TLS verification flags -> TLS_CERT_* (see tls.h). */
static uint32_t cert_bits(uint32_t f)
{
    uint32_t b = 0;
    if (f & (MBEDTLS_X509_BADCERT_NOT_TRUSTED | MBEDTLS_X509_BADCERT_MISSING | MBEDTLS_X509_BADCERT_SKIP_VERIFY))
        b |= TLS_CERT_UNTRUSTED;
    if (f & MBEDTLS_X509_BADCERT_EXPIRED) b |= TLS_CERT_EXPIRED;
    if (f & MBEDTLS_X509_BADCERT_FUTURE) b |= TLS_CERT_FUTURE;
    if (f & MBEDTLS_X509_BADCERT_CN_MISMATCH) b |= TLS_CERT_NAME;
    if (f & ~(uint32_t)(MBEDTLS_X509_BADCERT_NOT_TRUSTED | MBEDTLS_X509_BADCERT_MISSING |
                        MBEDTLS_X509_BADCERT_SKIP_VERIFY | MBEDTLS_X509_BADCERT_EXPIRED |
                        MBEDTLS_X509_BADCERT_FUTURE | MBEDTLS_X509_BADCERT_CN_MISMATCH |
                        MBEDTLS_X509_BADCRL_EXPIRED | MBEDTLS_X509_BADCRL_FUTURE))
        b |= TLS_CERT_OTHER;
    if (time_now() <= 0) {                         /* clock not set: dates mean nothing */
        b &= ~(uint32_t)(TLS_CERT_EXPIRED | TLS_CERT_FUTURE);
        b |= TLS_CERT_NOCLOCK;
    }
    return b;
}

int tls_open(int tcp, const char *host, uint64_t deadline_ms, uint32_t flags, struct tls_conn **out,
             uint32_t *cert)
{
    static const char *alpn[] = { "http/1.1", NULL };
    struct tls_conn *c;
    int r;
    *out = NULL;
    if (cert) *cert = 0;
    if (tls_global_init()) return -EPROTO;
    c = kmalloc_zeroed(sizeof *c);
    if (!c) return -ENOMEM;
    c->tcp = tcp;
    c->deadline = deadline_ms;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) goto fail;
    /* Checked against the built-in roots; the decision is taken below, so a
     * bad certificate can still be accepted when the user asked for it. */
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    mbedtls_ssl_conf_ca_chain(&c->conf, &s_roots, NULL);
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
    {
        uint32_t bits = cert_bits(mbedtls_ssl_get_verify_result(&c->ssl));
        if (cert) *cert = bits;
        klog(LOG_INFO, "tls", "%s: %s %s, certificate %s (0x%x)", host ? host : "?",
             mbedtls_ssl_get_version(&c->ssl), mbedtls_ssl_get_ciphersuite(&c->ssl),
             (bits & TLS_CERT_BAD) ? "REFUSED" : "valid", (uint64_t)bits);
        if ((bits & TLS_CERT_BAD) && !(flags & TLS_ALLOW_BAD_CERT)) {
            c->deadline = now_ms() + 500;
            (void)mbedtls_ssl_send_alert_message(&c->ssl, MBEDTLS_SSL_ALERT_LEVEL_FATAL,
                                                 MBEDTLS_SSL_ALERT_MSG_BAD_CERT);
            mbedtls_ssl_free(&c->ssl);
            mbedtls_ssl_config_free(&c->conf);
            kfree(c);
            return -EKEYREJECTED;
        }
    }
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

const char *tls_version(const struct tls_conn *c)
{
    const char *s = c ? mbedtls_ssl_get_version(&c->ssl) : NULL;
    return s ? s : "";
}

const char *tls_cipher(const struct tls_conn *c)
{
    const char *s = c ? mbedtls_ssl_get_ciphersuite(&c->ssl) : NULL;
    return s ? s : "";
}
