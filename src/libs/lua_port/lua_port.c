/* ============================================================================
 * lua_port.c -- the C library Lua 5.4 needs inside the FarfaOS 64 kernel
 *
 * String helpers, number conversion (strtod, printf %d %x %g %f %e...),
 * maths on the x87 unit, setjmp/longjmp for Lua errors, and a per-program
 * allocator with a memory limit. Adapted for x86-64 from FarfaOS 2's
 * ext_lua.c (same author, GPL-3.0). Built with SSE enabled: Lua numbers
 * are doubles; the scheduler saves FPU/SSE state per thread (lazy #NM).
 * ============================================================================ */
#include "flibc.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

/* kernel */
void *kmalloc(size_t size);
void kfree(void *ptr);
unsigned long heap_get_free(void);
unsigned long flua_uptime_ms(void);             /* lua_host.c */
void flua_panic(const char *msg) __attribute__((noreturn));

typedef unsigned long long u64_t;
typedef long long s64_t;

/* ---- strings ---- */
int lc_errno;
size_t lc_strspn(const char *s, const char *acc)
{
    size_t n = 0;
    while (s[n] && strchr(acc, s[n])) n++;
    return n;
}
char *lc_strpbrk(const char *s, const char *acc)
{
    for (; *s; s++) if (strchr(acc, *s)) return (char *)s;
    return 0;
}
int lc_strcoll(const char *a, const char *b) { return strcmp(a, b); }
char *lc_strerror(int e) { (void)e; return "erreur"; }
void lc_abort(void) { flua_panic("Lua : arret inattendu"); }
void *lc_no_realloc(void) { return 0; }
static struct lconv lc_lconv = { "." };
struct lconv *lc_localeconv(void) { return &lc_lconv; }
time_t lc_time(time_t *t) { time_t v = (time_t)(flua_uptime_ms() / 1000); if (t) *t = v; return v; }
clock_t lc_clock(void) { return (clock_t)flua_uptime_ms(); }

/* ---- setjmp / longjmp (Lua errors): rbx, rbp, r12-r15, rsp, rip ---- */
__asm__(
    ".text\n"
    ".globl lc_setjmp\n"
    "lc_setjmp:\n"
    "  movq %rbx, 0(%rdi)\n"
    "  movq %rbp, 8(%rdi)\n"
    "  movq %r12, 16(%rdi)\n"
    "  movq %r13, 24(%rdi)\n"
    "  movq %r14, 32(%rdi)\n"
    "  movq %r15, 40(%rdi)\n"
    "  leaq 8(%rsp), %rdx\n"
    "  movq %rdx, 48(%rdi)\n"
    "  movq (%rsp), %rdx\n"
    "  movq %rdx, 56(%rdi)\n"
    "  xorl %eax, %eax\n"
    "  ret\n"
    ".globl lc_longjmp\n"
    "lc_longjmp:\n"
    "  movl %esi, %eax\n"
    "  testl %eax, %eax\n"
    "  jnz 1f\n"
    "  incl %eax\n"
    "1:\n"
    "  movq 0(%rdi), %rbx\n"
    "  movq 8(%rdi), %rbp\n"
    "  movq 16(%rdi), %r12\n"
    "  movq 24(%rdi), %r13\n"
    "  movq 32(%rdi), %r14\n"
    "  movq 40(%rdi), %r15\n"
    "  movq 48(%rdi), %rsp\n"
    "  jmp *56(%rdi)\n");

/* ---- maths (x87 instructions, computed in extended precision) ---- */
typedef long double ld;
static int lc_isnan(double x) { return x != x; }
static int lc_isinf(double x) { return x == __builtin_huge_val() || x == -__builtin_huge_val(); }
double lc_fabs(double x) { return x < 0 ? -x : (x == 0 ? 0.0 : x); }
static ld lc_rnd(ld x, int mode) {          /* 0 au plus proche, 1 vers -inf, 2 vers +inf, 3 vers 0 */
    unsigned short cw, nw; ld r;
    __asm__ volatile("fnstcw %0" : "=m"(cw));
    nw = (cw & ~0x0C00) | (mode << 10);
    __asm__ volatile("fldcw %0" :: "m"(nw));
    __asm__("frndint" : "=t"(r) : "0"(x));
    __asm__ volatile("fldcw %0" :: "m"(cw));
    return r;
}
double lc_floor(double x) { return lc_rnd(x, 1); }
double lc_ceil(double x) { return lc_rnd(x, 2); }
double lc_sqrt(double x) { ld r; __asm__("fsqrt" : "=t"(r) : "0"((ld)x)); return r; }
static ld lc_fmodl(ld x, ld y) {
    ld r;
    __asm__("1: fprem\n\tfnstsw %%ax\n\ttestw $0x400, %%ax\n\tjnz 1b" : "=t"(r) : "0"(x), "u"(y) : "ax", "cc");
    return r;
}
double lc_fmod(double x, double y) {
    if (lc_isnan(x) || lc_isnan(y) || lc_isinf(x) || y == 0) return __builtin_nan("");
    if (lc_isinf(y)) return x;
    return lc_fmodl(x, y);
}
static ld lc_trig(ld x, int op) {           /* fsin / fcos / fptan ne marchent que pour |x| < 2^63 */
    ld r;
    if (x > 9.2e18L || x < -9.2e18L) x = lc_fmodl(x, 6.28318530717958647692528676655900577L);
    if (op == 0) __asm__("fsin" : "=t"(r) : "0"(x));
    else if (op == 1) __asm__("fcos" : "=t"(r) : "0"(x));
    else { ld one; __asm__("fptan" : "=t"(one), "=u"(r) : "0"(x)); }
    return r;
}
double lc_sin(double x) { if (lc_isnan(x) || lc_isinf(x)) return __builtin_nan(""); return lc_trig(x, 0); }
double lc_cos(double x) { if (lc_isnan(x) || lc_isinf(x)) return __builtin_nan(""); return lc_trig(x, 1); }
double lc_tan(double x) { if (lc_isnan(x) || lc_isinf(x)) return __builtin_nan(""); return lc_trig(x, 2); }
static ld lc_atan2l(ld y, ld x) { ld r; __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }
double lc_atan2(double y, double x) { return lc_atan2l(y, x); }
double lc_asin(double x) {
    if (x > 1 || x < -1 || lc_isnan(x)) return __builtin_nan("");
    ld c; __asm__("fsqrt" : "=t"(c) : "0"(1.0L - (ld)x * x));
    return lc_atan2l(x, c);
}
double lc_acos(double x) {
    if (x > 1 || x < -1 || lc_isnan(x)) return __builtin_nan("");
    ld c; __asm__("fsqrt" : "=t"(c) : "0"(1.0L - (ld)x * x));
    return lc_atan2l(c, x);
}
static ld lc_yl2x(ld y, ld x) { ld r; __asm__("fyl2x" : "=t"(r) : "0"(x), "u"(y) : "st(1)"); return r; }
static double lc_logk(double x, ld k) {
    if (lc_isnan(x) || x < 0) return __builtin_nan("");
    if (x == 0) return -__builtin_huge_val();
    if (lc_isinf(x)) return x;
    return lc_yl2x(k, x);
}
double lc_log(double x) { return lc_logk(x, 0.693147180559945309417232121458176568L); }
double lc_log2(double x) { return lc_logk(x, 1.0L); }
double lc_log10(double x) { return lc_logk(x, 0.301029995663981195213738894724493027L); }
static ld lc_scale(ld x, ld e) { ld r; __asm__("fscale" : "=t"(r) : "0"(x), "u"(e)); return r; }
static ld lc_exp2l(ld t) {                  /* 2^t */
    if (t != t) return t;
    if (t > 20000) return __builtin_huge_vall();
    if (t < -20000) return 0;
    ld i = lc_rnd(t, 0), f = t - i, r;
    __asm__("f2xm1" : "=t"(r) : "0"(f));
    return lc_scale(r + 1.0L, i);
}
double lc_exp(double x) { return lc_exp2l((ld)x * 1.44269504088896340735992468100189214L); }
double lc_ldexp(double x, int e) {
    if (x == 0 || lc_isnan(x) || lc_isinf(x)) return x;
    if (e > 5000) e = 5000;
    if (e < -5000) e = -5000;
    return lc_scale(x, e);
}
double lc_frexp(double x, int *e) {
    union { double d; u64_t u; } v = { x };
    *e = 0;
    if (x == 0 || lc_isnan(x) || lc_isinf(x)) return x;
    int ex = (v.u >> 52) & 0x7FF;
    if (ex == 0) { v.d = x * 18014398509481984.0; ex = ((v.u >> 52) & 0x7FF) - 54; }  /* dénormalisé : × 2^54 */
    *e = ex - 1022;
    v.u = (v.u & ~(0x7FFULL << 52)) | (1022ULL << 52);
    return v.d;
}
double lc_pow(double x, double y) {
    if (y == 0 || x == 1) return 1;
    if (lc_isnan(x) || lc_isnan(y)) return __builtin_nan("");
    int yint = lc_rnd(y, 3) == y;
    if (yint && y >= -1024 && y <= 1024) {    /* puissance entière exacte (ou presque) */
        long n = y < 0 ? -(long)y : (long)y; ld b = x, r = 1;
        while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
        return y < 0 ? 1.0L / r : r;
    }
    if (x == 0) return y > 0 ? 0.0 : __builtin_huge_val();
    int neg = 0;
    if (x < 0) {
        if (!yint) return __builtin_nan("");
        neg = lc_fmodl(y, 2) != 0;            /* exposant impair */
        x = -x;
    }
    if (lc_isinf(x)) { double r = y > 0 ? x : 0.0; return neg ? -r : r; }
    if (lc_isinf(y)) return (x > 1) == (y > 0) ? __builtin_huge_val() : 0.0;
    ld r = lc_exp2l(lc_yl2x(y, x));
    return neg ? -r : r;
}

/* ---- conversions des nombres ---- */
static ld lc_p10(int k) {                   /* 10^k en précision étendue */
    ld r = 1, b = 10; int n = k < 0 ? -k : k;
    while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
    return k < 0 ? 1.0L / r : r;
}
static ld lc_mul10(ld v, int k) {           /* v × 10^k sans perdre de précision pour k < 0 */
    if (k >= 0) return v * lc_p10(k);
    if (k < -4900) return v / lc_p10(4900) / lc_p10(-k - 4900);
    return v / lc_p10(-k);
}
static s64_t lc_lround(ld v) { s64_t r; __asm__("fistpll %0" : "=m"(r) : "t"(v) : "st"); return r; }

double lc_strtod(const char *s, char **end) {
    const char *p = s; int neg = 0, any = 0, ex = 0, nd = 0;
    u64_t m = 0;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    for (; isdigit((unsigned char)*p); p++, any = 1) {
        if (nd < 19) { m = m * 10 + (*p - '0'); if (m) nd++; } else ex++;
    }
    if (*p == '.') {
        p++;
        for (; isdigit((unsigned char)*p); p++, any = 1)
            if (nd < 19) { m = m * 10 + (*p - '0'); ex--; if (m) nd++; }
    }
    if (!any) { if (end) *end = (char *)s; return 0; }
    if (*p == 'e' || *p == 'E') {
        const char *q = p + 1; int en = 0, e = 0;
        if (*q == '-' || *q == '+') en = *q++ == '-';
        if (isdigit((unsigned char)*q)) {
            for (; isdigit((unsigned char)*q); q++) if (e < 100000) e = e * 10 + (*q - '0');
            ex += en ? -e : e; p = q;
        }
    }
    if (end) *end = (char *)p;
    ld v = m;
    if (m) v = lc_mul10(v, ex);
    double d = v;
    if (lc_isinf(d)) lc_errno = ERANGE;
    return neg ? -d : d;
}

/* ---- printf ---- */
struct lc_out { char *b; size_t n, len; };
static void lc_put(struct lc_out *o, char c) { if (o->len + 1 < o->n) o->b[o->len] = c; o->len++; }
static void lc_puts(struct lc_out *o, const char *s, int n) { while (n-- > 0) lc_put(o, *s++); }
static void lc_pad(struct lc_out *o, char c, int n) { while (n-- > 0) lc_put(o, c); }

/* n chiffres significatifs (1..18) de v > 0 dans d ; renvoie l'exposant décimal du premier chiffre */
static int lc_digits(ld v, int n, char *d) {
    int e = (int)lc_rnd(lc_yl2x(0.301029995663981195213738894724493027L, v), 1);
    s64_t lim = 1; for (int i = 0; i < n; i++) lim *= 10;
    s64_t mm = 0;
    for (int tries = 0; tries < 3; tries++) {
        mm = lc_lround(lc_mul10(v, n - 1 - e));
        if (mm >= lim) e++;
        else if (mm < lim / 10) e--;
        else break;
    }
    if (mm >= lim) mm = lim - 1;
    for (int i = n - 1; i >= 0; i--) { d[i] = '0' + mm % 10; mm /= 10; }
    return e;
}

/* corps d'un nombre à virgule (sans signe ni remplissage) */
static int lc_fmtf(char *out, ld v, char conv, int prec, int alt) {
    char dg[24]; int len = 0;
    char up = (conv >= 'A' && conv <= 'Z');
    char c = up ? conv + 32 : conv;
    if (prec < 0) prec = 6;
    if (prec > 60) prec = 60;
    if (c == 'g') {
        int P = prec ? prec : 1, X = 0;
        if (v != 0) X = lc_digits(v, P > 18 ? 18 : P, dg);
        if (X < -4 || X >= P) { c = 'e'; prec = P - 1; }
        else { c = 'f'; prec = P - 1 - X; }
        len = lc_fmtf(out, v, up ? c - 32 : c, prec, 1);
        if (!alt) {                              /* %g : supprime les zéros inutiles */
            char *ep = 0; int i, dot = -1;
            for (i = 0; i < len; i++) { if (out[i] == '.') dot = i; if (out[i] == 'e' || out[i] == 'E') { ep = out + i; break; } }
            if (dot >= 0) {
                int stop = ep ? (int)(ep - out) : len, k = stop;
                while (k > dot + 1 && out[k - 1] == '0') k--;
                if (k == dot + 1) k = dot;
                memmove(out + k, out + stop, len - stop);
                len -= stop - k;
            }
        }
        return len;
    }
    if (c == 'e') {
        int n = prec + 1, e = 0, nn = n > 18 ? 18 : n;
        if (v == 0) memset(dg, '0', nn);
        else e = lc_digits(v, nn, dg);
        out[len++] = dg[0];
        if (prec || alt) out[len++] = '.';
        for (int i = 1; i < n; i++) out[len++] = i < nn ? dg[i] : '0';
        out[len++] = up ? 'E' : 'e';
        out[len++] = e < 0 ? '-' : '+';
        int ae = e < 0 ? -e : e;
        if (ae >= 100) { out[len++] = '0' + ae / 100; ae %= 100; }
        out[len++] = '0' + ae / 10; out[len++] = '0' + ae % 10;
        return len;
    }
    /* %f */
    ld sc = lc_mul10(v, prec);
    if (sc < 9e17L) {                            /* cas courant : entier exact */
        s64_t m = lc_lround(sc); char tmp[24]; int t = 0;
        do { tmp[t++] = '0' + m % 10; m /= 10; } while (m);
        while (t <= prec) tmp[t++] = '0';
        for (int i = t - 1; i >= prec; i--) out[len++] = tmp[i];
        if (prec || alt) out[len++] = '.';
        for (int i = prec - 1; i >= 0; i--) out[len++] = tmp[i];
        return len;
    }
    int e = lc_digits(v, 18, dg);                /* grand nombre : 18 chiffres exacts, puis des zéros */
    for (int i = 0; i <= e; i++) { out[len++] = i < 18 ? dg[i] : '0'; if (len > 330) break; }
    if (prec || alt) out[len++] = '.';
    for (int i = 0; i < prec; i++) out[len++] = (e + 1 + i) < 18 ? dg[e + 1 + i] : '0';
    return len;
}

int lc_vsnprintf(char *b, size_t n, const char *f, va_list ap) {
    struct lc_out o = { b, n, 0 };
    for (; *f; f++) {
        if (*f != '%') { lc_put(&o, *f); continue; }
        f++;
        int left = 0, plus = 0, space = 0, alt = 0, zero = 0, width = 0, prec = -1, lng = 0;
        for (;; f++) {
            if (*f == '-') left = 1; else if (*f == '+') plus = 1; else if (*f == ' ') space = 1;
            else if (*f == '#') alt = 1; else if (*f == '0') zero = 1; else break;
        }
        if (*f == '*') { width = va_arg(ap, int); if (width < 0) { left = 1; width = -width; } f++; }
        else while (isdigit((unsigned char)*f)) width = width * 10 + (*f++ - '0');
        if (*f == '.') {
            f++; prec = 0;
            if (*f == '*') { prec = va_arg(ap, int); f++; }
            else while (isdigit((unsigned char)*f)) prec = prec * 10 + (*f++ - '0');
        }
        for (;; f++) {
            if (*f == 'l') lng++; else if (*f == 'h' || *f == 'z' || *f == 't' || *f == 'L') ;
            else if (*f == 'j') lng = 2; else break;
        }
        char conv = *f, buf[400], pre[3] = { 0 }; int len = 0, np = 0;
        if (!conv) break;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            u64_t u; int neg = 0;
            if (conv == 'p') { u = (u64_t)(unsigned long)va_arg(ap, void *); conv = 'x'; alt = 1; }
            else if (conv == 'd' || conv == 'i') {
                s64_t s = lng >= 1 ? va_arg(ap, s64_t) : (s64_t)va_arg(ap, int);
                if (s < 0) { neg = 1; u = (u64_t)0 - (u64_t)s; } else u = s;
            } else u = lng >= 1 ? va_arg(ap, u64_t) : (u64_t)va_arg(ap, unsigned);
            int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X') ? 16 : 10;
            const char *dg = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            char tmp[24]; int t = 0;
            while (u) { tmp[t++] = dg[u % base]; u /= base; }
            if (prec < 0 && !t) tmp[t++] = '0';
            if (prec >= 0) zero = 0;
            while (t < prec) tmp[t++] = '0';
            if (alt && base == 8 && (t == 0 || tmp[t - 1] != '0')) tmp[t++] = '0';
            for (int i = t - 1; i >= 0; i--) buf[len++] = tmp[i];
            if (neg) pre[np++] = '-'; else if (plus && (conv == 'd' || conv == 'i')) pre[np++] = '+';
            else if (space && (conv == 'd' || conv == 'i')) pre[np++] = ' ';
            if (alt && base == 16 && len && !(len == 1 && buf[0] == '0')) { pre[np++] = '0'; pre[np++] = conv; }
            break;
        }
        case 'c': buf[len++] = (char)va_arg(ap, int); zero = 0; break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int l = strlen(s); if (prec >= 0 && l > prec) l = prec;
            if (width > l && !left) lc_pad(&o, ' ', width - l);
            lc_puts(&o, s, l);
            if (width > l && left) lc_pad(&o, ' ', width - l);
            continue;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
            double d = va_arg(ap, double);
            int up = conv == 'F' || conv == 'E' || conv == 'G';
            if (d < 0 || (d == 0 && 1 / d < 0)) { pre[np++] = '-'; d = -d; }
            else if (plus) pre[np++] = '+'; else if (space) pre[np++] = ' ';
            if (lc_isnan(d) || lc_isinf(d)) {
                memcpy(buf, lc_isnan(d) ? (up ? "NAN" : "nan") : (up ? "INF" : "inf"), 3); len = 3; zero = 0;
                if (lc_isnan(d)) np = 0;
            } else len = lc_fmtf(buf, d, conv, prec, alt);
            break;
        }
        case '%': lc_put(&o, '%'); continue;
        default: lc_put(&o, '%'); lc_put(&o, conv); continue;
        }
        int tot = len + np;
        if (!left && !zero && width > tot) lc_pad(&o, ' ', width - tot);
        lc_puts(&o, pre, np);
        if (!left && zero && width > tot) lc_pad(&o, '0', width - tot);
        lc_puts(&o, buf, len);
        if (left && width > tot) lc_pad(&o, ' ', width - tot);
    }
    if (o.n) o.b[o.len < o.n ? o.len : o.n - 1] = 0;
    return o.len;
}
int lc_snprintf(char *b, size_t n, const char *f, ...) {
    va_list ap; va_start(ap, f); int r = lc_vsnprintf(b, n, f, ap); va_end(ap); return r;
}
int lc_sprintf(char *b, const char *f, ...) {
    va_list ap; va_start(ap, f); int r = lc_vsnprintf(b, 0x7FFFFFFF, f, ap); va_end(ap); return r;
}


/* ======================================================================= */
/* Allocator of one Lua program: small blocks (<= 512 bytes) kept by size in
 * 64 KB pages (thousands of small Lua objects would be slow on the kernel
 * heap), big blocks straight from the kernel heap. A limit protects the
 * rest of the system. */
#define LA_PAGE 65536
#define LA_SMALL 512
struct lbig { struct lbig *next, *prev; };     /* header of a big block (16 bytes) */
struct larena {
    size_t used, limit, peak;
    void *pages;
    struct lbig big;                            /* list of big blocks (circular) */
    void *freel[LA_SMALL / 16 + 1];
    char *cur; size_t left;
};
static void *la_get(struct larena *a, size_t n)
{
    if (a->used + n > a->limit) return 0;
    void *p;
    if (n > LA_SMALL) {
        struct lbig *b = kmalloc(n + sizeof *b);
        if (!b) return 0;
        b->next = a->big.next; b->prev = &a->big;
        a->big.next->prev = b; a->big.next = b;
        p = b + 1;
        a->used += n;
    } else {
        size_t c = (n + 15) >> 4, sz = c << 4;
        if (a->freel[c]) { p = a->freel[c]; a->freel[c] = *(void **)p; }
        else {
            if (a->left < sz) {
                char *pg = kmalloc(LA_PAGE);
                if (!pg) return 0;
                *(void **)pg = a->pages; a->pages = pg;
                a->cur = pg + 16; a->left = LA_PAGE - 16;
            }
            p = a->cur; a->cur += sz; a->left -= sz;
        }
        a->used += sz;
    }
    if (a->used > a->peak) a->peak = a->used;
    return p;
}
static void la_put(struct larena *a, void *p, size_t n)
{
    if (n > LA_SMALL) {
        struct lbig *b = (struct lbig *)p - 1;
        b->prev->next = b->next; b->next->prev = b->prev;
        kfree(b); a->used -= n; return;
    }
    size_t c = (n + 15) >> 4;
    *(void **)p = a->freel[c]; a->freel[c] = p;
    a->used -= c << 4;
}
static void *la_alloc(void *ud, void *p, size_t os, size_t ns)
{
    struct larena *a = ud;
    if (!ns) { if (p) la_put(a, p, os); return 0; }
    if (!p) return la_get(a, ns);
    if (os <= LA_SMALL && ns <= LA_SMALL && ((os + 15) >> 4) == ((ns + 15) >> 4)) return p;
    void *q = la_get(a, ns);
    if (!q) return ns <= os ? p : 0;            /* Lua counts on shrinks succeeding */
    memcpy(q, p, os < ns ? os : ns);
    la_put(a, p, os);
    return q;
}
/* A new Lua state with the safe libraries: base, coroutine, table, string,
 * math, utf8 (no io, os, package or debug: programs use the FarfaOS
 * functions). The limit is half the free heap, between 2 and 64 MB. */
lua_State *flua_new(void)
{
    struct larena *a = kmalloc(sizeof *a);
    if (!a) return 0;
    memset(a, 0, sizeof *a);
    a->big.next = a->big.prev = &a->big;
    size_t fr = heap_get_free() / 2;
    a->limit = fr > ((size_t)64 << 20) ? ((size_t)64 << 20) : fr;
    if (a->limit < ((size_t)2 << 20)) a->limit = (size_t)2 << 20;
    lua_State *L = lua_newstate(la_alloc, a);
    if (!L) { kfree(a); return 0; }
    static const luaL_Reg libs[] = {
        { LUA_GNAME, luaopen_base }, { LUA_COLIBNAME, luaopen_coroutine }, { LUA_TABLIBNAME, luaopen_table },
        { LUA_STRLIBNAME, luaopen_string }, { LUA_MATHLIBNAME, luaopen_math }, { LUA_UTF8LIBNAME, luaopen_utf8 },
        { 0, 0 } };
    for (const luaL_Reg *l = libs; l->func; l++) { luaL_requiref(L, l->name, l->func, 1); lua_pop(L, 1); }
    lua_pushnil(L); lua_setglobal(L, "dofile");         /* no C files */
    lua_pushnil(L); lua_setglobal(L, "loadfile");
    return L;
}
static void la_free_all(struct larena *a)
{
    while (a->pages) { void *n = *(void **)a->pages; kfree(a->pages); a->pages = n; }
    while (a->big.next != &a->big) { struct lbig *b = a->big.next; a->big.next = b->next; kfree(b); }
    kfree(a);
}
void flua_close(lua_State *L)
{
    void *ud; lua_getallocf(L, &ud);
    lua_close(L);
    la_free_all(ud);
}
/* A program stopped in the middle of Lua code (longjmp out of a hook): its
 * state cannot be closed cleanly, so all its memory is given back at once. */
void flua_discard(lua_State *L)
{
    void *ud; lua_getallocf(L, &ud);
    la_free_all(ud);
}
size_t flua_memory(lua_State *L) { void *ud; lua_getallocf(L, &ud); return ((struct larena *)ud)->used; }
