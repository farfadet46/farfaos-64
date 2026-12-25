#ifndef KERNEL_NET_COOKIE_H
#define KERNEL_NET_COOKIE_H
/* cookie.h -- the HTTP cookie jar (RFC 6265), one for the whole system.
 *
 * Set-Cookie headers of every reply go in; the Cookie header of every
 * request comes out. Kept in memory only: they are gone at shutdown. */
#include "kernel/types.h"

#define COOKIE_MAX        256
#define COOKIE_NAME_MAX   128
#define COOKIE_VALUE_MAX  4096
#define COOKIE_DOMAIN_MAX 128
#define COOKIE_PATH_MAX   256

/* One Set-Cookie value (or a document.cookie assignment when from_js) for a
 * reply from host/path. 0 stored or deleted, -1 refused. now: Unix seconds
 * (0 = the clock is not set: Expires is then ignored, Max-Age still counts). */
int cookie_set(const char *host, const char *path, int https, const char *line, int from_js, int64_t now);

/* The cookies for a request to host/path: "a=1; b=2" into out (cap bytes,
 * NUL included). for_js leaves out HttpOnly ones. Returns the length. */
uint32_t cookie_get(const char *host, const char *path, int https, int for_js, char *out, uint32_t cap,
                    int64_t now);

/* Every cookie out, and the jar's memory back. */
void cookie_clear(void);

/* Pure helpers, exposed for tests. */
int cookie_domain_match(const char *host, const char *domain);
int cookie_path_match(const char *req_path, const char *cookie_path);
/* "Wdy, DD Mon YYYY HH:MM:SS GMT" (and the old "DD-Mon-YY" forms) -> Unix seconds, or -1. */
int64_t cookie_parse_date(const char *s, uint32_t len);

#endif
