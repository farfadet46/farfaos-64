/* ============================================================================
 * cookie.c -- the HTTP cookie jar (RFC 6265), one for the whole system
 *
 * http.c stores the Set-Cookie headers of each reply and sends the Cookie
 * header with each request; the browser reads and writes document.cookie
 * through the same jar (without the HttpOnly ones). In memory only.
 * ============================================================================ */

#include "kernel/net/cookie.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"

struct cookie {
    uint8_t  used, host_only, secure, http_only;
    int64_t  expires;                 /* Unix seconds, 0 = until shutdown */
    uint64_t born;                    /* order of creation: the oldest goes first when full */
    char     name[COOKIE_NAME_MAX];
    char     value[COOKIE_VALUE_MAX];
    char     domain[COOKIE_DOMAIN_MAX];
    char     path[COOKIE_PATH_MAX];
};

static struct cookie *jar;            /* COOKIE_MAX entries, made at first use */
static uint64_t jar_born;
static DEFINE_SPINLOCK(jar_lock);

static char low(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int ieq(const char *a, const char *b)
{
    while (*a && *b && low(*a) == low(*b)) { a++; b++; }
    return low(*a) == low(*b);
}

static int ieq_n(const char *a, const char *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) if (low(a[i]) != low(b[i])) return 0;
    return 1;
}

static int is_ip(const char *h)
{
    int dots = 0;
    for (; *h; h++) { if (*h == '.') dots++; else if (*h < '0' || *h > '9') return *h == ':' ? 1 : 0; }
    return dots == 3;
}

int cookie_domain_match(const char *host, const char *domain)
{
    if (ieq(host, domain)) return 1;
    uint32_t hl = (uint32_t)strlen(host), dl = (uint32_t)strlen(domain);
    if (!dl || dl >= hl || is_ip(host)) return 0;
    return host[hl - dl - 1] == '.' && ieq_n(host + hl - dl, domain, dl);
}

int cookie_path_match(const char *req, const char *cp)
{
    uint32_t cl = (uint32_t)strlen(cp);
    if (strncmp(req, cp, cl) != 0) return 0;
    return req[cl] == 0 || req[cl] == '/' || req[cl] == '?' || (cl && cp[cl - 1] == '/');
}

/* days since 1970-01-01 of a civil date */
static int64_t days_from_civil(int64_t y, int64_t m, int64_t d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

int64_t cookie_parse_date(const char *s, uint32_t len)
{
    static const char mon[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    int have_t = 0, have_d = 0, have_m = 0, have_y = 0;
    int hh = 0, mi = 0, ss = 0, day = 0, month = 0, year = 0;
    uint32_t i = 0;
    while (i < len) {
        while (i < len && !((s[i] >= '0' && s[i] <= '9') || (low(s[i]) >= 'a' && low(s[i]) <= 'z') || s[i] == ':'))
            i++;
        uint32_t b = i;
        while (i < len && ((s[i] >= '0' && s[i] <= '9') || (low(s[i]) >= 'a' && low(s[i]) <= 'z') || s[i] == ':'))
            i++;
        uint32_t n = i - b;
        if (!n) break;
        const char *t = s + b;
        if (!have_t && n >= 5 && memchr(t, ':', n)) {
            int v[3] = { 0, 0, 0 }, k = 0, dig = 0, ok = 1;
            for (uint32_t j = 0; j < n && ok; j++) {
                if (t[j] == ':') { if (!dig || ++k > 2) ok = 0; dig = 0; }
                else if (t[j] >= '0' && t[j] <= '9' && dig < 2) { v[k] = v[k] * 10 + (t[j] - '0'); dig++; }
                else ok = 0;
            }
            if (ok && k == 2 && dig) { hh = v[0]; mi = v[1]; ss = v[2]; have_t = 1; continue; }
        }
        int digits = 1;
        for (uint32_t j = 0; j < n; j++) if (t[j] < '0' || t[j] > '9') digits = 0;
        if (!have_d && digits && n <= 2) {
            day = t[0] - '0';
            if (n == 2) day = day * 10 + t[1] - '0';
            have_d = 1;
            continue;
        }
        if (!have_m && n >= 3) {
            for (int m = 0; m < 12; m++)
                if (ieq_n(t, mon + m * 3, 3)) { month = m + 1; have_m = 1; break; }
            if (have_m) continue;
        }
        if (!have_y && digits && (n == 2 || n == 4)) {
            for (uint32_t j = 0; j < n; j++) year = year * 10 + (t[j] - '0');
            if (n == 2) year += year >= 70 ? 1900 : 2000;
            have_y = 1;
        }
    }
    if (!have_t || !have_d || !have_m || !have_y) return -1;
    if (day < 1 || day > 31 || year < 1601 || hh > 23 || mi > 59 || ss > 59) return -1;
    return days_from_civil(year, month, day) * 86400 + hh * 3600 + mi * 60 + ss;
}

static void copy_cut(char *dst, uint32_t cap, const char *s, uint32_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
}

static int64_t parse_int(const char *s, uint32_t n, int *ok)
{
    int64_t v = 0;
    int neg = 0, dig = 0;
    while (n && *s == ' ') { s++; n--; }
    if (n && *s == '-') { neg = 1; s++; n--; }
    for (; n && *s >= '0' && *s <= '9'; s++, n--) { if (v < ((int64_t)1 << 40)) v = v * 10 + (*s - '0'); dig++; }
    while (n && *s == ' ') { s++; n--; }
    *ok = dig && !n;
    return neg ? -v : v;
}

static int jar_ready(void)
{
    if (jar) return 1;
    struct cookie *j = kmalloc_zeroed(sizeof(struct cookie) * COOKIE_MAX);
    if (!j) return 0;
    uint64_t irq;
    spin_lock_irqsave(&jar_lock, &irq);
    if (!jar) { jar = j; j = NULL; }
    spin_unlock_irqrestore(&jar_lock, irq);
    kfree(j);
    return 1;
}

int cookie_set(const char *host, const char *path, int https, const char *line, int from_js, int64_t now)
{
    if (!host || !*host || !line || !jar_ready()) return -1;
    struct cookie *c = kmalloc_zeroed(sizeof *c);
    if (!c) return -1;
    int r = -1;
    const char *semi = strchr(line, ';');
    uint32_t pl = semi ? (uint32_t)(semi - line) : (uint32_t)strlen(line);
    const char *eq = memchr(line, '=', pl);
    if (!eq) goto out;
    {
        uint32_t nl = (uint32_t)(eq - line), vl = pl - nl - 1;
        const char *nm = line;
        while (nl && (*nm == ' ' || *nm == '\t')) { nm++; nl--; }
        while (nl && (nm[nl - 1] == ' ' || nm[nl - 1] == '\t')) nl--;
        if (!nl || nl >= COOKIE_NAME_MAX || vl >= COOKIE_VALUE_MAX) goto out;
        copy_cut(c->name, sizeof c->name, nm, nl);
        copy_cut(c->value, sizeof c->value, eq + 1, vl);
    }
    int has_max_age = 0, del = 0;
    int64_t max_age = 0, expires = 0;
    char domain[COOKIE_DOMAIN_MAX] = "";
    for (const char *a = semi; a && *a; ) {
        a++;
        const char *e = strchr(a, ';');
        uint32_t al = e ? (uint32_t)(e - a) : (uint32_t)strlen(a);
        while (al && (*a == ' ' || *a == '\t')) { a++; al--; }
        const char *aeq = memchr(a, '=', al);
        uint32_t kl = aeq ? (uint32_t)(aeq - a) : al;
        while (kl && (a[kl - 1] == ' ' || a[kl - 1] == '\t')) kl--;
        const char *v = aeq ? aeq + 1 : a + al;
        uint32_t vl = aeq ? (uint32_t)(a + al - v) : 0;
        int ok;
        if (kl == 7 && ieq_n(a, "expires", 7)) {
            int64_t t = cookie_parse_date(v, vl);
            if (t >= 0) expires = t;
        } else if (kl == 7 && ieq_n(a, "max-age", 7)) {
            int64_t m = parse_int(v, vl, &ok);
            if (ok) { has_max_age = 1; max_age = m; }
        } else if (kl == 6 && ieq_n(a, "domain", 6)) {
            copy_cut(domain, sizeof domain, v, vl);
        } else if (kl == 4 && ieq_n(a, "path", 4)) {
            char p[COOKIE_PATH_MAX];
            copy_cut(p, sizeof p, v, vl);
            if (p[0] == '/') memcpy(c->path, p, sizeof p);
        } else if (kl == 6 && ieq_n(a, "secure", 6)) {
            c->secure = 1;
        } else if (kl == 8 && ieq_n(a, "httponly", 8)) {
            c->http_only = 1;
        }
        a = e;
    }
    if (c->secure && !https) goto out;                    /* RFC 6265bis: only from a secure page */
    if (from_js && c->http_only) goto out;
    if (has_max_age) {
        if (max_age <= 0) del = 1;
        else if (now > 0) c->expires = now + max_age;
    } else if (expires) {
        if (now > 0 && expires <= now) del = 1;
        else if (now > 0) c->expires = expires;
    }
    {
        const char *d = domain[0] == '.' ? domain + 1 : domain;
        if (*d) {
            if (!cookie_domain_match(host, d)) goto out;
            if (!strchr(d, '.') && !ieq(d, host)) goto out;   /* "com": not a site of its own */
            copy_cut(c->domain, sizeof c->domain, d, (uint32_t)strlen(d));
        } else {
            c->host_only = 1;
            if (strlen(host) >= sizeof c->domain) goto out;
            copy_cut(c->domain, sizeof c->domain, host, (uint32_t)strlen(host));
        }
        for (char *q = c->domain; *q; q++) *q = low(*q);
    }
    if (!c->path[0]) {                                    /* default: the directory of the request */
        const char *p = path && path[0] == '/' ? path : "/";
        uint32_t n = 0, last = 0;
        while (p[n] && p[n] != '?' && p[n] != '#') { if (p[n] == '/') last = n; n++; }
        if (last == 0) strcpy(c->path, "/");
        else copy_cut(c->path, sizeof c->path, p, last < sizeof c->path ? last : sizeof c->path - 1);
    }
    c->used = 1;

    uint64_t irq;
    spin_lock_irqsave(&jar_lock, &irq);
    int slot = -1, free_slot = -1, oldest = -1;
    for (int i = 0; i < COOKIE_MAX; i++) {
        struct cookie *k = &jar[i];
        if (k->used && k->expires && now > 0 && k->expires <= now) k->used = 0;
        if (!k->used) { if (free_slot < 0) free_slot = i; continue; }
        if (!strcmp(k->name, c->name) && !strcmp(k->domain, c->domain) && !strcmp(k->path, c->path)) slot = i;
        if (oldest < 0 || k->born < jar[oldest].born) oldest = i;
    }
    if (slot >= 0 && from_js && jar[slot].http_only) {
        r = -1;
    } else if (del) {
        if (slot >= 0) jar[slot].used = 0;
        r = 0;
    } else {
        int at = slot >= 0 ? slot : free_slot >= 0 ? free_slot : oldest;
        c->born = slot >= 0 ? jar[slot].born : ++jar_born;
        memcpy(&jar[at], c, sizeof *c);
        r = 0;
    }
    spin_unlock_irqrestore(&jar_lock, irq);
out:
    kfree(c);
    return r;
}

uint32_t cookie_get(const char *host, const char *path, int https, int for_js, char *out, uint32_t cap,
                    int64_t now)
{
    uint32_t n = 0;
    if (!cap) return 0;
    out[0] = 0;
    if (!host || !jar) return 0;
    const char *p = path && path[0] == '/' ? path : "/";
    uint64_t irq;
    spin_lock_irqsave(&jar_lock, &irq);
    for (int i = 0; i < COOKIE_MAX; i++) {
        struct cookie *k = &jar[i];
        if (!k->used) continue;
        if (k->expires && now > 0 && k->expires <= now) { k->used = 0; continue; }
        if (k->secure && !https) continue;
        if (for_js && k->http_only) continue;
        if (k->host_only ? !ieq(host, k->domain) : !cookie_domain_match(host, k->domain)) continue;
        if (!cookie_path_match(p, k->path)) continue;
        uint32_t nl = (uint32_t)strlen(k->name), vl = (uint32_t)strlen(k->value);
        uint32_t need = (n ? 2 : 0) + nl + 1 + vl;
        if (n + need >= cap) continue;                    /* the ones that fit */
        if (n) { out[n++] = ';'; out[n++] = ' '; }
        memcpy(out + n, k->name, nl); n += nl;
        out[n++] = '=';
        memcpy(out + n, k->value, vl); n += vl;
    }
    spin_unlock_irqrestore(&jar_lock, irq);
    out[n] = 0;
    return n;
}

void cookie_clear(void)
{
    uint64_t irq;
    spin_lock_irqsave(&jar_lock, &irq);
    struct cookie *j = jar;
    jar = NULL;                                           /* the memory goes back too */
    spin_unlock_irqrestore(&jar_lock, irq);
    kfree(j);
}
