/* ============================================================================
 * http.c -- HTTP/1.1 GET client over kernel TCP (port of FarfaOS http.c)
 *
 * One request per connection ("Connection: close"), identity encoding,
 * Content-Length or chunked bodies, up to HTTP_MAX_REDIRECTS redirects.
 * The body is collected into a growing kmalloc buffer bounded by the
 * caller's max_body. https:// runs over kernel/net/tls.c (TLS 1.2).
 * ============================================================================ */

#include "kernel/net/http.h"
#include "kernel/net/tcp.h"
#include "kernel/net/tls.h"
#include "kernel/net/dns.h"
#include "kernel/net/net.h"
#include "kernel/errno.h"
#include "kernel/mm/heap.h"
#include "kernel/timer.h"
#include "kernel/time.h"
#include "kernel/net/cookie.h"
#include "libc/string.h"

/* the same as navigator.userAgent (js_host.c): sites see one browser */
#define HTTP_UA "Mozilla/5.0 (FarfaOS 64) Navigateur/1.0 QuickJS"

/* FarfaOS: addresses up to this long (a video's address on YouTube is
 * about 1500 characters); their buffers are on the heap, not the stack. */
#define HTTP_URL_MAX  4096u
#define HTTP_COOKIE_MAX 8192u
#define HTTP_REQ_MAX  (HTTP_URL_MAX + HTTP_COOKIE_MAX + 1024u)

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int ieq_n(const char *a, const char *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (lower(a[i]) != lower(b[i])) return 0;
    return 1;
}

static void copy_trim(char *dst, uint32_t cap, const char *s, uint32_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
}

int http_parse_head(const char *buf, uint32_t len, struct http_head *h)
{
    memset(h, 0, sizeof *h);
    h->content_length = -1;
    uint32_t end = 0;
    for (uint32_t i = 3; i < len; i++)
        if (buf[i - 3] == '\r' && buf[i - 2] == '\n' && buf[i - 1] == '\r' && buf[i] == '\n') {
            end = i + 1;
            break;
        }
    if (!end) return len >= HTTP_HEAD_MAX ? -EIO : 1;
    h->head_len = end;

    /* status line: HTTP/1.x SSS ... */
    if (end < 12 || memcmp(buf, "HTTP/1.", 7) != 0 || buf[8] != ' ') return -EIO;
    if (buf[9] < '1' || buf[9] > '5' || buf[10] < '0' || buf[10] > '9' || buf[11] < '0' || buf[11] > '9')
        return -EIO;
    h->status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');

    uint32_t o = 0;
    while (o < end && buf[o] != '\n') o++;
    o++;
    while (o < end) {
        uint32_t ls = o;
        while (o < end && buf[o] != '\n') o++;
        uint32_t le = o;                                  /* at '\n' */
        o++;
        if (le > ls && buf[le - 1] == '\r') le--;
        if (le == ls) break;                              /* blank line */
        uint32_t colon = ls;
        while (colon < le && buf[colon] != ':') colon++;
        if (colon == le) continue;
        uint32_t kl = colon - ls;
        const char *v = buf + colon + 1;
        uint32_t vl = le - colon - 1;
        if (kl == 14 && ieq_n(buf + ls, "content-length", 14)) {
            int64_t n = 0;
            int digits = 0;
            for (uint32_t i = 0; i < vl; i++) {
                if (v[i] >= '0' && v[i] <= '9') {
                    if (n > (int64_t)1 << 40) return -EIO;
                    n = n * 10 + (v[i] - '0');
                    digits++;
                } else if (v[i] != ' ' && v[i] != '\t') {
                    return -EIO;
                }
            }
            if (!digits) return -EIO;
            if (h->content_length >= 0 && h->content_length != n) return -EIO;   /* conflicting */
            h->content_length = n;
        } else if (kl == 17 && ieq_n(buf + ls, "transfer-encoding", 17)) {
            for (uint32_t i = 0; i + 7 <= vl; i++)
                if (ieq_n(v + i, "chunked", 7)) h->chunked = 1;
        } else if (kl == 8 && ieq_n(buf + ls, "location", 8)) {
            copy_trim(h->location, sizeof h->location, v, vl);
        } else if (kl == 12 && ieq_n(buf + ls, "content-type", 12)) {
            copy_trim(h->content_type, sizeof h->content_type, v, vl);
        }
    }
    if (h->chunked) h->content_length = -1;               /* RFC 9112 6.3: chunked wins */
    return 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = lower(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int http_dechunk(uint8_t *buf, uint32_t len)
{
    uint32_t r = 0, w = 0;
    for (;;) {
        uint64_t sz = 0;
        int digits = 0;
        while (r < len && hexval((char)buf[r]) >= 0) {
            sz = sz * 16 + (uint64_t)hexval((char)buf[r++]);
            if (++digits > 8) return -EIO;
        }
        if (!digits) return -EIO;
        while (r < len && buf[r] != '\n') r++;            /* chunk extensions */
        if (r >= len) return -EIO;
        r++;
        if (sz == 0) return (int)w;                       /* trailers ignored */
        if (sz > len - r) return -EIO;
        memmove(buf + w, buf + r, (size_t)sz);
        w += (uint32_t)sz; r += (uint32_t)sz;
        if (r < len && buf[r] == '\r') r++;
        if (r >= len || buf[r] != '\n') return -EIO;
        r++;
    }
}

int http_resolve_location(const char *base, const char *loc, char *out, uint32_t cap)
{
    uint32_t ll = (uint32_t)strlen(loc);
    if (!ll) return -EINVAL;
    if (ieq_n(loc, "http://", 7) || ieq_n(loc, "https://", 8)) {
        if (ll >= cap) return -EINVAL;
        memcpy(out, loc, ll + 1);
        return 0;
    }
    /* scheme://host[:port] of base */
    const char *p = strstr(base, "://");
    if (!p) return -EINVAL;
    p += 3;
    while (*p && *p != '/' && *p != '?' && *p != '#') p++;
    uint32_t origin = (uint32_t)(p - base);
    if (loc[0] == '/' && loc[1] == '/') {                 /* scheme-relative */
        uint32_t sl = (uint32_t)(strstr(base, "://") - base) + 1;
        if (sl + ll >= cap) return -EINVAL;
        memcpy(out, base, sl);
        memcpy(out + sl, loc, ll + 1);
        return 0;
    }
    uint32_t keep = origin;
    if (loc[0] != '/') {                                  /* relative to the directory */
        const char *path_end = p;
        while (*path_end && *path_end != '?' && *path_end != '#') path_end++;
        const char *slash = NULL;
        for (const char *s = p; s < path_end; s++) if (*s == '/') slash = s;
        keep = slash ? (uint32_t)(slash - base) + 1 : origin;
        if (!slash) {
            if (origin + 1 + ll >= cap) return -EINVAL;
            memcpy(out, base, origin);
            out[origin] = '/';
            memcpy(out + origin + 1, loc, ll + 1);
            return 0;
        }
    }
    if (keep + ll >= cap) return -EINVAL;
    memcpy(out, base, keep);
    memcpy(out + keep, loc, ll + 1);
    return 0;
}

static int cookie_page(const char *page_url, char *ubuf, struct url *u)
{
    return page_url && strlen(page_url) < HTTP_URL_MAX && url_parse(page_url, ubuf, HTTP_URL_MAX, u) == 0 ? 0 : -1;
}

int http_cookie_get(const char *page_url, char *out, uint32_t cap)
{
    struct url u;
    char *ubuf = kmalloc(HTTP_URL_MAX);
    int r = -1;
    if (ubuf && cap && cookie_page(page_url, ubuf, &u) == 0)
        r = (int)cookie_get(u.host, *u.path ? u.path : "/", url_is_https(&u), 1, out, cap, (int64_t)time_now());
    kfree(ubuf);
    return r;
}

int http_cookie_set(const char *page_url, const char *line)
{
    struct url u;
    char *ubuf = kmalloc(HTTP_URL_MAX);
    int r = -1;
    if (ubuf && line && cookie_page(page_url, ubuf, &u) == 0)
        r = cookie_set(u.host, *u.path ? u.path : "/", url_is_https(&u), line, 1, (int64_t)time_now());
    kfree(ubuf);
    return r;
}

void http_response_free(struct http_response *r)
{
    if (!r) return;
    kfree(r->body);
    r->body = NULL;
    r->body_len = 0;
}

static uint64_t now_ms(void) { return uptime_ns() / 1000000ull; }

/* FarfaOS: one connection, plain TCP or TLS (https://) on top of it. */
struct conn { int tcp; struct tls_conn *tls; };

static int conn_send(struct conn *c, const void *d, uint32_t n, uint64_t deadline)
{
    if (c->tls) return tls_send(c->tls, d, n, deadline);
    uint64_t now = now_ms();
    return tcp_send(c->tcp, d, n, deadline > now ? (uint32_t)(deadline - now) : 1);
}

static int conn_recv(struct conn *c, void *b, uint32_t max, uint64_t deadline)
{
    if (c->tls) return tls_recv(c->tls, b, max, deadline);
    uint64_t now = now_ms();
    return tcp_recv(c->tcp, b, max, deadline > now ? (uint32_t)(deadline - now) : 1);
}

static void conn_close(struct conn *c)
{
    if (c->tls) tls_close(c->tls);
    c->tls = NULL;
    tcp_close(c->tcp);
}

static int append(uint8_t **buf, uint32_t *len, uint32_t *cap, const uint8_t *d, uint32_t n, uint32_t limit)
{
    if (*len + n > limit) return -E2BIG;
    if (*len + n + 1 > *cap) {
        uint32_t nc = *cap ? *cap : 16384;
        while (nc < *len + n + 1) nc *= 2;
        if (nc > limit + 1) nc = limit + 1;
        uint8_t *nb = kmalloc(nc);
        if (!nb) return -ENOMEM;
        if (*len) memcpy(nb, *buf, *len);
        kfree(*buf);
        *buf = nb;
        *cap = nc;
    }
    memcpy(*buf + *len, d, n);
    *len += n;
    (*buf)[*len] = 0;
    return 0;
}


/* Every Set-Cookie line of a reply's head into the jar. */
static void store_cookies(const char *h, uint32_t hl, const struct url *u, int https)
{
    const char *path = *u->path ? u->path : "/";
    int64_t now = (int64_t)time_now();
    uint32_t o = 0;
    while (o < hl) {
        uint32_t ls = o;
        while (o < hl && h[o] != '\n') o++;
        uint32_t le = o++;
        if (le > ls && h[le - 1] == '\r') le--;
        if (le - ls > 11 && ieq_n(h + ls, "set-cookie:", 11)) {
            uint32_t n = le - ls - 11;
            char *line = kmalloc(n + 1);
            if (!line) continue;
            memcpy(line, h + ls + 11, n);
            line[n] = 0;
            (void)cookie_set(u->host, path, https, line, 0, now);
            kfree(line);
        }
    }
}

/* One request, no redirect handling. ubuf: HTTP_URL_MAX bytes, req: HTTP_REQ_MAX. */
static int get_once_in(const char *url, struct http_response *out, struct http_head *head,
                       uint32_t max_body, uint64_t deadline, uint32_t flags, const struct http_opts *o,
                       char *ubuf, char *req)
{
    struct url u;
    if (strlen(url) >= HTTP_URL_MAX) return -EINVAL;
    if (url_parse(url, ubuf, HTTP_URL_MAX, &u) != 0) return -EINVAL;
    int https = url_is_https(&u);
    out->tls = 0;
    out->cert = 0;

    uint32_t ip;
    uint64_t now = now_ms();
    if (now >= deadline) return -ETIMEDOUT;
    int r = dns_resolve(u.host, &ip, (uint32_t)(deadline - now));
    if (r) return r;
    now = now_ms();
    int h = tcp_connect(ip, u.port, (uint32_t)(deadline > now ? deadline - now : 1));
    if (h < 0) return h;
    struct conn cn = { h, NULL };
    if (https) {
        r = tls_open(h, u.host, deadline, (flags & HTTP_ALLOW_BAD_CERT) ? TLS_ALLOW_BAD_CERT : 0, &cn.tls,
                     &out->cert);
        if (r) { tcp_close(h); return r; }
        out->tls = 1;
    }

    uint32_t n = 0;
#define PUT(s) do { const char *s_ = (s); uint32_t l_ = (uint32_t)strlen(s_); \
                    if (n + l_ >= HTTP_REQ_MAX) { conn_close(&cn); return -EINVAL; } \
                    memcpy(req + n, s_, l_); n += l_; } while (0)
    int post = o && o->method && !strcmp(o->method, "POST");
    PUT(post ? "POST " : "GET "); PUT(*u.path ? u.path : "/");
    if (u.query) { PUT("?"); PUT(u.query); }
    PUT(" HTTP/1.1\r\nHost: "); PUT(u.host);
    if (u.port != (https ? 443 : 80)) {
        char pb[8]; int pl = 0; uint16_t p = u.port; char t[6]; int tl = 0;
        do { t[tl++] = (char)('0' + p % 10); p /= 10; } while (p);
        pb[pl++] = ':';
        while (tl) pb[pl++] = t[--tl];
        pb[pl] = 0;
        PUT(pb);
    }
    PUT("\r\nUser-Agent: " HTTP_UA "\r\nAccept: */*\r\nAccept-Encoding: identity\r\n"
        "Connection: close\r\n");
    {
        char *ck = kmalloc(HTTP_COOKIE_MAX);
        if (ck && cookie_get(u.host, *u.path ? u.path : "/", https, 0, ck, HTTP_COOKIE_MAX, (int64_t)time_now())) {
            PUT("Cookie: "); PUT(ck); PUT("\r\n");
        }
        kfree(ck);
    }
    if (o && (flags & HTTP_RANGE)) {
        char rg[48];
        snprintf(rg, sizeof rg, "Range: bytes=%u-%u\r\n", o->range_from, o->range_to);
        PUT(rg);
    }
    if (post) {
        char cl[16];
        uint32_t v = o->body_len, cn_ = 0;
        char t[12];
        int tl = 0;
        do { t[tl++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (tl) cl[cn_++] = t[--tl];
        cl[cn_] = 0;
        PUT("Content-Type: ");
        PUT(o->content_type ? o->content_type : "application/x-www-form-urlencoded");
        PUT("\r\nContent-Length: "); PUT(cl); PUT("\r\n");
    }
    PUT("\r\n");
#undef PUT
    r = conn_send(&cn, req, n, deadline);
    if (!r && post && o->body_len) r = conn_send(&cn, o->body, o->body_len, deadline);
    if (r) { conn_close(&cn); return r; }

    uint8_t *buf = NULL;
    uint32_t len = 0, cap = 0;
    int have_head = 0;
    uint8_t *tmp = kmalloc(4096);                         /* off the stack: callers may be deep */
    if (!tmp) { conn_close(&cn); return -ENOMEM; }
    uint32_t limit = max_body + HTTP_HEAD_MAX;
    for (;;) {
        now = now_ms();
        if (now >= deadline) { r = -ETIMEDOUT; break; }
        if (o && o->cancel && *o->cancel) { r = -ECANCELED; break; }
        int got = conn_recv(&cn, tmp, 4096, deadline);
        if (got == 0) { r = 0; break; }                   /* server closed: end of body */
        if (got < 0) { r = got; break; }
        r = append(&buf, &len, &cap, tmp, (uint32_t)got, limit);
        if (r) break;
        if (!have_head) {
            int hr = http_parse_head((const char *)buf, len, head);
            if (hr < 0) { r = hr; break; }
            if (hr == 0) have_head = 1;
            /* the size is known: take the whole buffer once instead of doubling it */
            uint64_t want = (uint64_t)head->head_len + (uint64_t)head->content_length + 1;
            if (hr == 0 && head->content_length > 0 && want > cap && want <= (uint64_t)limit + 1) {
                uint8_t *nb = kmalloc((uint32_t)want);
                if (!nb) { r = -ENOMEM; break; }
                memcpy(nb, buf, len);
                kfree(buf);
                buf = nb;
                cap = (uint32_t)want;
            }
        }
        if (have_head && o && o->progress) {
            *o->progress = len - head->head_len;
            if (o->total) *o->total = head->content_length;
        }
        if (have_head && head->content_length >= 0 &&
            (uint64_t)len - head->head_len >= (uint64_t)head->content_length) { r = 0; break; }
    }
    conn_close(&cn);
    kfree(tmp);
    if (!r && !have_head) {
        int hr = buf ? http_parse_head((const char *)buf, len, head) : 1;
        r = hr == 0 ? 0 : -EIO;
    }
    if (r) { kfree(buf); return r; }
    store_cookies((const char *)buf, head->head_len, &u, https);

    uint32_t blen = len - head->head_len;
    if (head->content_length >= 0) {
        if ((uint64_t)blen < (uint64_t)head->content_length) { kfree(buf); return -EIO; }  /* cut short */
        blen = (uint32_t)head->content_length;
    }
    memmove(buf, buf + head->head_len, blen);
    if (head->chunked) {
        int d = http_dechunk(buf, blen);
        if (d < 0) { kfree(buf); return d; }
        blen = (uint32_t)d;
    }
    if (blen > max_body) { kfree(buf); return -E2BIG; }
    buf[blen] = 0;
    out->status = head->status;
    out->body = buf;
    out->body_len = blen;
    copy_trim(out->content_type, sizeof out->content_type, head->content_type,
              (uint32_t)strlen(head->content_type));
    return 0;
}

/* As browsers send an address: no fragment, and the bytes a URL may not
 * hold (spaces, |, {, }, non-ASCII...) %-escaped. 0, or -EINVAL if too long. */
int http_url_clean(const char *in, char *out, uint32_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t n = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && *p != '#'; p++) {
        unsigned char c = *p;
        int esc = c <= 0x20 || c >= 0x7f || strchr("\"<>\\^`{|}", c);
        if (n + (esc ? 3u : 1u) >= cap) return -EINVAL;
        if (esc) { out[n++] = '%'; out[n++] = hex[c >> 4]; out[n++] = hex[c & 15]; }
        else out[n++] = (char)c;
    }
    out[n] = 0;
    return 0;
}

static int get_once(const char *url, struct http_response *out, struct http_head *head,
                    uint32_t max_body, uint64_t deadline, uint32_t flags, const struct http_opts *o)
{
    char *ubuf = kmalloc(HTTP_URL_MAX), *req = kmalloc(HTTP_REQ_MAX);
    int r = -ENOMEM;
    if (ubuf && req) r = get_once_in(url, out, head, max_body, deadline, flags, o, ubuf, req);
    kfree(ubuf);
    kfree(req);
    return r;
}

/* out->final_url holds 512 bytes: a longer address is left empty (the caller keeps its own). */
static void set_final(struct http_response *out, const char *cur)
{
    uint32_t l = (uint32_t)strlen(cur);
    if (l < sizeof out->final_url) memcpy(out->final_url, cur, l + 1);
    else out->final_url[0] = 0;
}

int http_request(const char *url, const struct http_opts *o, struct http_response *out, uint32_t max_body,
                 uint32_t timeout_ms, uint32_t flags);

int http_get(const char *url, struct http_response *out, uint32_t max_body, uint32_t timeout_ms)
{
    return http_get_ex(url, out, max_body, timeout_ms, 0);
}

int http_get_ex(const char *url, struct http_response *out, uint32_t max_body, uint32_t timeout_ms,
                uint32_t flags)
{
    return http_request(url, NULL, out, max_body, timeout_ms, flags);
}

int http_request(const char *url, const struct http_opts *o, struct http_response *out, uint32_t max_body,
                 uint32_t timeout_ms, uint32_t flags)
{
    struct http_opts get_after;                 /* a POST redirected by 301/302/303 goes on as GET */
    if (!url || !out) return -EINVAL;
    memset(out, 0, sizeof *out);
    uint64_t deadline = now_ms() + timeout_ms;
    char *cur = kmalloc(HTTP_URL_MAX), *next = kmalloc(HTTP_URL_MAX);
    struct http_head *head = kmalloc(sizeof *head);       /* 4 KB of Location: off the stack */
    if (!cur || !next || !head) { kfree(cur); kfree(next); kfree(head); return -ENOMEM; }
    if (http_url_clean(url, cur, HTTP_URL_MAX)) { kfree(cur); kfree(next); kfree(head); return -EINVAL; }
    int ret = -ELOOP;
    for (int hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        int r = get_once(cur, out, head, max_body, deadline, flags, o);
        if (r == -EKEYREJECTED) set_final(out, cur);
        if (r) { ret = r; break; }
        int redirect = (out->status == 301 || out->status == 302 || out->status == 303 ||
                        out->status == 307 || out->status == 308) && head->location[0];
        if (!redirect) {
            set_final(out, cur);
            ret = 0;
            break;
        }
        if (http_resolve_location(cur, head->location, next, HTTP_URL_MAX)) {
            set_final(out, cur);
            ret = 0;                                      /* unusable Location: keep the 3xx */
            break;
        }
        int was = out->status;
        http_response_free(out);
        if (http_url_clean(next, cur, HTTP_URL_MAX)) { set_final(out, next); ret = -EINVAL; break; }
        if (o && o->method && was != 307 && was != 308) {
            get_after = *o;
            get_after.method = NULL;
            get_after.body = NULL;
            get_after.body_len = 0;
            o = &get_after;
        }
    }
    kfree(cur);
    kfree(next);
    kfree(head);
    return ret;
}
