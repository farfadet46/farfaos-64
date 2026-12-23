/* qjs_port.c -- the parts of the C library QuickJS needs that the kernel
 * and the Lua port (src/libs/lua_port/lua_port.c) do not already provide:
 * the heap, sorting, the time of day and the rest of math.h.
 * Built with SSE like QuickJS itself (see the Makefile). */
#include "fqjs.h"

/* the kernel's (declared here: this file sees only the fqjs.h headers) */
void *kmalloc(size_t size);
void kfree(void *ptr);
long time_now(void);
long time_now_local(void);
uint64_t uptime_ns(void);
struct fqjs_datetime {
    uint16_t year;
    uint8_t month, day, hour, minute, second, weekday;
    int16_t tz_offset_min;
};
void time_to_datetime(long ts, int16_t tz_offset_min, struct fqjs_datetime *out);
long datetime_to_time(const struct fqjs_datetime *dt);
void fjs_abort(void) __attribute__((noreturn));          /* the JavaScript host */

/* ---- heap: a 16-byte header keeps the size (realloc, usable_size) ---- */

#define HDR 16

void *fqjs_malloc(size_t n)
{
    if (n > (1ul << 30)) return NULL;
    uint8_t *p = kmalloc(n + HDR);
    if (!p) return NULL;
    *(size_t *)p = n;
    return p + HDR;
}

void fqjs_free(void *p)
{
    if (p) kfree((uint8_t *)p - HDR);
}

size_t fqjs_usable_size(const void *p)
{
    return p ? *(const size_t *)((const uint8_t *)p - HDR) : 0;
}

void *fqjs_realloc(void *p, size_t n)
{
    if (!p) return fqjs_malloc(n);
    if (!n) { fqjs_free(p); return NULL; }
    size_t old = fqjs_usable_size(p);
    if (n <= old && n + 256 > old) return p;              /* shrinking a little: keep it */
    void *q = fqjs_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, old < n ? old : n);
    fqjs_free(p);
    return q;
}

void *fqjs_calloc(size_t a, size_t b)
{
    if (b && a > (1ul << 30) / b) return NULL;
    void *p = fqjs_malloc(a * b);
    if (p) memset(p, 0, a * b);
    return p;
}

char *fqjs_strdup(const char *s)
{
    size_t n = strlen(s);
    char *d = fqjs_malloc(n + 1);
    if (d) memcpy(d, s, n + 1);
    return d;
}

void fqjs_abort(void) { fjs_abort(); }

/* ---- qsort: heap sort (no recursion, no extra memory) ---- */

static void swap_bytes(uint8_t *a, uint8_t *b, size_t n)
{
    while (n--) { uint8_t t = *a; *a++ = *b; *b++ = t; }
}

static void sift(uint8_t *base, size_t start, size_t end, size_t sz, int (*cmp)(const void *, const void *))
{
    size_t root = start;
    while (root * 2 + 1 <= end) {
        size_t child = root * 2 + 1, sw = root;
        if (cmp(base + sw * sz, base + child * sz) < 0) sw = child;
        if (child + 1 <= end && cmp(base + sw * sz, base + (child + 1) * sz) < 0) sw = child + 1;
        if (sw == root) return;
        swap_bytes(base + root * sz, base + sw * sz, sz);
        root = sw;
    }
}

void fqjs_qsort(void *b, size_t n, size_t sz, int (*cmp)(const void *, const void *))
{
    uint8_t *base = b;
    if (n < 2) return;
    for (size_t s = (n - 2) / 2 + 1; s-- > 0; ) sift(base, s, n - 1, sz, cmp);
    for (size_t end = n - 1; end > 0; end--) {
        swap_bytes(base, base + end * sz, sz);
        sift(base, 0, end - 1, sz, cmp);
    }
}

/* ---- 128-bit division (dtoa) ---- */

typedef unsigned __int128 u128;
u128 __udivti3(u128 a, u128 b);
u128 __umodti3(u128 a, u128 b);

static u128 udivmod128(u128 a, u128 b, u128 *rem)
{
    if (b == 0) { *rem = 0; return 0; }
    if (a < b) { *rem = a; return 0; }
    if ((a >> 64) == 0 && (b >> 64) == 0) {
        uint64_t x = (uint64_t)a, y = (uint64_t)b;
        *rem = x % y;
        return x / y;
    }
    u128 q = 0, r = 0;
    for (int i = 127; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1);
        if (r >= b) { r -= b; q |= (u128)1 << i; }
    }
    *rem = r;
    return q;
}

u128 __udivti3(u128 a, u128 b) { u128 r; return udivmod128(a, b, &r); }
u128 __umodti3(u128 a, u128 b) { u128 r; udivmod128(a, b, &r); return r; }

/* ---- math.h ---- */

double lc_pow(double x, double y);
double fqjs_pow(double x, double y) { return lc_pow(x, y); }
double fqjs_atan(double x) { return lc_atan2(x, 1.0); }

double fqjs_expm1(double x)
{
    if (x > -1e-5 && x < 1e-5) return x + x * x / 2 + x * x * x / 6;
    return lc_exp(x) - 1.0;
}

double fqjs_log1p(double x)
{
    if (x > -1e-4 && x < 1e-4) return x - x * x / 2 + x * x * x / 3;
    return lc_log(1.0 + x);
}

double fqjs_sinh(double x)
{
    if (x > -1e-5 && x < 1e-5) return x;
    double e = lc_exp(x);
    return (e - 1.0 / e) / 2;
}

double fqjs_cosh(double x) { double e = lc_exp(x); return (e + 1.0 / e) / 2; }

double fqjs_tanh(double x)
{
    if (x > 20) return 1.0;
    if (x < -20) return -1.0;
    if (x > -1e-5 && x < 1e-5) return x;
    double e = fqjs_expm1(2 * x);
    return e / (e + 2);
}

double fqjs_asinh(double x)
{
    double a = x < 0 ? -x : x;
    if (a < 1e-5) return x;
    double r = lc_log(a + lc_sqrt(a * a + 1));
    return x < 0 ? -r : r;
}

double fqjs_acosh(double x)
{
    if (x < 1) return __builtin_nan("");
    return lc_log(x + lc_sqrt(x * x - 1));
}

double fqjs_atanh(double x)
{
    if (x > -1e-5 && x < 1e-5) return x;
    return 0.5 * lc_log((1 + x) / (1 - x));
}

double fqjs_cbrt(double x)
{
    if (x == 0 || isnan(x) || isinf(x)) return x;
    double a = x < 0 ? -x : x;
    double r = lc_pow(a, 1.0 / 3.0);
    r = r - (r * r * r - a) / (3 * r * r);                 /* one Newton step */
    return x < 0 ? -r : r;
}

double fqjs_hypot(double x, double y)
{
    if (isinf(x) || isinf(y)) return INFINITY;
    if (isnan(x) || isnan(y)) return __builtin_nan("");
    x = x < 0 ? -x : x;
    y = y < 0 ? -y : y;
    double m = x > y ? x : y, n = x > y ? y : x;
    if (m == 0) return 0;
    double r = n / m;
    return m * lc_sqrt(1 + r * r);
}

double fqjs_trunc(double x)
{
    if (isnan(x) || isinf(x)) return x;
    return x < 0 ? lc_ceil(x) : lc_floor(x);
}

double fqjs_rint(double x)
{
    if (isnan(x) || isinf(x)) return x;
    const double big = 4503599627370496.0;                /* 2^52 */
    double a = x < 0 ? -x : x;
    if (a >= big) return x;
    volatile double t = a + big;                          /* rounds to nearest, ties to even */
    double r = t - big;
    return x < 0 ? -r : r;
}

long fqjs_lrint(double x) { return (long)fqjs_rint(x); }

double fqjs_round(double x)
{
    if (isnan(x) || isinf(x)) return x;
    double a = x < 0 ? -x : x;
    double f = lc_floor(a);
    double r = (a - f >= 0.5) ? f + 1 : f;
    return x < 0 ? -r : r;
}

double fqjs_modf(double x, double *ip)
{
    double i = fqjs_trunc(x);
    *ip = i;
    if (isinf(x)) return __builtin_copysign(0.0, x);
    return x - i;
}

double fqjs_fmin(double a, double b) { if (isnan(a)) return b; if (isnan(b)) return a; return a < b ? a : b; }
double fqjs_fmax(double a, double b) { if (isnan(a)) return b; if (isnan(b)) return a; return a > b ? a : b; }

/* ---- time ---- */

static long s_ms_offset;            /* wall clock ms - uptime ms, set at the first call */
static int s_have_offset;

static long now_ms(void)
{
    long up = (long)(uptime_ns() / 1000000ull);
    if (!s_have_offset || (up / 1000) % 60 == 0) {        /* follow clock changes once a minute */
        long wall = time_now();
        if (wall > 0) { s_ms_offset = wall * 1000 - up; s_have_offset = 1; }
    }
    return up + s_ms_offset;
}

int fqjs_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    long ms = now_ms();
    tv->tv_sec = ms / 1000;
    tv->tv_usec = (ms % 1000) * 1000;
    return 0;
}

int fqjs_clock_gettime(clockid_t c, struct timespec *ts)
{
    if (c == CLOCK_MONOTONIC) {
        uint64_t ns = uptime_ns();
        ts->tv_sec = (time_t)(ns / 1000000000ull);
        ts->tv_nsec = (long)(ns % 1000000000ull);
        return 0;
    }
    long ms = now_ms();
    ts->tv_sec = ms / 1000;
    ts->tv_nsec = (ms % 1000) * 1000000;
    return 0;
}

time_t fqjs_time(time_t *t)
{
    time_t v = now_ms() / 1000;
    if (t) *t = v;
    return v;
}

static long local_offset(void)
{
    long off = time_now_local() - time_now();
    if (off > 14 * 3600 || off < -14 * 3600) off = 0;
    return off;
}

static struct tm *to_tm(time_t t, long off, struct tm *out)
{
    struct fqjs_datetime d;
    time_to_datetime(t + off, 0, &d);
    memset(out, 0, sizeof *out);
    out->tm_year = d.year - 1900;
    out->tm_mon = d.month - 1;
    out->tm_mday = d.day;
    out->tm_hour = d.hour;
    out->tm_min = d.minute;
    out->tm_sec = d.second;
    out->tm_wday = d.weekday;
    out->tm_gmtoff = off;
    out->tm_zone = off ? "local" : "UTC";
    static const int cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int y = d.year, leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    out->tm_yday = cum[out->tm_mon] + d.day - 1 + (leap && out->tm_mon > 1);
    return out;
}

struct tm *fqjs_localtime_r(const time_t *t, struct tm *out) { return to_tm(*t, local_offset(), out); }
struct tm *fqjs_gmtime_r(const time_t *t, struct tm *out) { return to_tm(*t, 0, out); }

time_t fqjs_mktime(struct tm *tm)
{
    struct fqjs_datetime d;
    memset(&d, 0, sizeof d);
    int y = tm->tm_year + 1900, mo = tm->tm_mon;
    while (mo < 0) { mo += 12; y--; }
    while (mo > 11) { mo -= 12; y++; }
    d.year = (uint16_t)y;
    d.month = (uint8_t)(mo + 1);
    d.day = 1;
    long base = datetime_to_time(&d);
    long t = base + (long)(tm->tm_mday - 1) * 86400 + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
    return t - local_offset();
}
