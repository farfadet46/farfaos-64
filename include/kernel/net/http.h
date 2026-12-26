/* HTTP client URL components. */
#pragma once

#include "kernel/types.h"

struct url {
    char *scheme;
    char *host;
    uint16_t port;
    char *path;
    char *query;
    uint8_t https;
};

/* Parse a NUL-terminated HTTP(S) URL. The strings live in buf until the
 * caller reuses it. buf may equal input, otherwise storage must be disjoint.
 * strlen(input)+1 always suffices. Host omits IPv6 brackets. Path and query
 * retain escapes. A missing query is NULL, an empty query is "".
 * On -EINVAL, out is cleared and buf is unchanged. */
int url_parse(const char *input, char *buf, size_t buf_len, struct url *out);

static inline int url_is_https(const struct url *url)
{
    return url->https;
}

/* ---------------------------------------------------------------------------
 * HTTP/1.1 GET client over kernel TCP (FarfaOS port). Plain http:// only for
 * now: https:// returns -ENOSYS until TLS is wired in.
 * ------------------------------------------------------------------------- */

#define HTTP_MAX_REDIRECTS 5
#define HTTP_HEAD_MAX      16384u

struct http_response {
    int      status;              /* 200, 404... */
    uint8_t *body;                /* kmalloc'd, NUL-terminated; free with http_response_free */
    uint32_t body_len;
    char     content_type[96];
    char     final_url[512];      /* after redirects */
    uint8_t  tls;                 /* fetched over https:// */
    uint32_t cert;                /* https://: TLS_CERT_* bits of the last hop (0 = valid) */
};

/* http_get_ex flags */
#define HTTP_ALLOW_BAD_CERT 0x01  /* go on despite a refused certificate (user's choice) */
#define HTTP_RANGE          0x02  /* opts->range_from .. range_to only (answer 206) */

/* GET url into out. Returns 0 (any status, check out->status), or -EINVAL,
 * -E2BIG (body over max_body), -ENOMEM, -EIO (malformed reply), -ELOOP (too
 * many redirects), -EPROTO (TLS handshake failed), or a TCP/DNS error.
 * https:// goes through kernel/net/tls.h (certificates checked). */
int  http_get(const char *url, struct http_response *out, uint32_t max_body, uint32_t timeout_ms);
/* The same with HTTP_* flags. A refused certificate gives -EKEYREJECTED with
 * out->cert set (why) and out->final_url (where). */
int  http_get_ex(const char *url, struct http_response *out, uint32_t max_body, uint32_t timeout_ms,
                 uint32_t flags);
void http_response_free(struct http_response *r);

/* FarfaOS: a request with options (any of them may be zero / NULL). */
struct http_opts {
    const char   *method;         /* "POST", or NULL for GET */
    const char   *body;           /* POST body */
    uint32_t      body_len;
    const char   *content_type;   /* of the body (default: a form, urlencoded) */
    volatile uint32_t *progress;  /* body bytes received so far */
    volatile int64_t  *total;     /* Content-Length, -1 unknown */
    volatile int      *cancel;    /* set it to stop (gives -ECANCELED) */
    uint32_t           range_from, range_to;   /* with HTTP_RANGE, both ends in */
};
int  http_request(const char *url, const struct http_opts *o, struct http_response *out, uint32_t max_body,
                  uint32_t timeout_ms, uint32_t flags);

/* document.cookie for a page: the cookies its scripts may see ("a=1; b=2",
 * HttpOnly ones left out) -> length, or -1; and one assignment -> 0, or -1. */
int  http_cookie_get(const char *page_url, char *out, uint32_t cap);
int  http_cookie_set(const char *page_url, const char *line);

/* Pure helpers (exposed for tests). */
/* An address as sent: fragment dropped, forbidden bytes %-escaped. 0 or -EINVAL. */
int http_url_clean(const char *in, char *out, uint32_t cap);
struct http_head {
    int      status;
    uint32_t head_len;            /* bytes up to and including the blank line */
    int      chunked;
    int64_t  content_length;      /* -1 if absent */
    char     location[4096];      /* FarfaOS: long redirects (consent pages) */
    char     content_type[96];
};
/* 0, 1 = need more bytes, or -EIO. */
int http_parse_head(const char *buf, uint32_t len, struct http_head *h);
/* Decode a chunked body in place. Returns the decoded length or -EIO. */
int http_dechunk(uint8_t *buf, uint32_t len);
/* Resolve a Location against the current URL into out. 0 or -EINVAL. */
int http_resolve_location(const char *base, const char *loc, char *out, uint32_t cap);
