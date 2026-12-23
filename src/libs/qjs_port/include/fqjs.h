/* fqjs.h -- the small C library QuickJS needs inside the FarfaOS 64 kernel.
 *
 * Every standard header QuickJS includes (stdlib.h, math.h, time.h...) is a
 * one-line file in this directory that includes this one. The kernel has no
 * hosted libc: string functions come from the kernel's string.c, printf
 * formatting and the x87 maths from src/libs/lua_port/lua_port.c (lc_*),
 * the rest is in src/libs/qjs_port/qjs_port.c (fqjs_*). LP64. */
#ifndef FARFA_FQJS_H
#define FARFA_FQJS_H

/* On x86-64, quickjs.h packs pointers into NaN-boxed values, assuming
 * they fit in 47 bits: kernel heap addresses (0xffff8880...) do not.
 * Without __x86_64__ it uses its plain 16-byte value struct instead. Every
 * file that includes quickjs.h must agree (see also api/stdio.h). */
#undef __x86_64__

/* ---- stddef.h, stdint.h, stdbool.h, stdarg.h ---- */
typedef unsigned long size_t;
typedef long ssize_t;
typedef long ptrdiff_t;
typedef long intptr_t;
typedef unsigned long uintptr_t;
typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long int64_t;
typedef unsigned long uint64_t;
typedef long intmax_t;
typedef unsigned long uintmax_t;
typedef int64_t int_least64_t;
typedef uint64_t uint_least64_t;
typedef int wchar_t_fqjs;
#ifndef __cplusplus
#define bool _Bool
#define true 1
#define false 0
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif
#define offsetof(t, m) __builtin_offsetof(t, m)
typedef __builtin_va_list va_list;
#define va_start(ap, p) __builtin_va_start(ap, p)
#define va_end(ap)      __builtin_va_end(ap)
#define va_arg(ap, t)   __builtin_va_arg(ap, t)
#define va_copy(d, s)   __builtin_va_copy(d, s)

#define INT8_MIN   (-128)
#define INT8_MAX   127
#define UINT8_MAX  255
#define INT16_MIN  (-32768)
#define INT16_MAX  32767
#define UINT16_MAX 65535
#define INT32_MIN  (-2147483647 - 1)
#define INT32_MAX  2147483647
#define UINT32_MAX 4294967295U
#define INT64_MAX  9223372036854775807L
#define INT64_MIN  (-INT64_MAX - 1L)
#define UINT64_MAX 18446744073709551615UL
#define INTPTR_MAX INT64_MAX
#define UINTPTR_MAX UINT64_MAX
#define SIZE_MAX   UINT64_MAX
#define PTRDIFF_MAX INT64_MAX
#define INT64_C(x)  x ## L
#define UINT64_C(x) x ## UL
#define INT32_C(x)  x
#define UINT32_C(x) x ## U

/* inttypes.h */
#define PRId32 "d"
#define PRIu32 "u"
#define PRIx32 "x"
#define PRId64 "ld"
#define PRIu64 "lu"
#define PRIx64 "lx"
#define PRIX64 "lX"
#define PRIo64 "lo"

/* limits.h, float.h */
#define CHAR_BIT 8
#define SCHAR_MIN (-128)
#define SCHAR_MAX 127
#define UCHAR_MAX 255
#define CHAR_MIN SCHAR_MIN
#define CHAR_MAX SCHAR_MAX
#define SHRT_MIN (-32768)
#define SHRT_MAX 32767
#define USHRT_MAX 65535
#define INT_MIN (-2147483647 - 1)
#define INT_MAX 2147483647
#define UINT_MAX 4294967295U
#define LONG_MAX 9223372036854775807L
#define LONG_MIN (-LONG_MAX - 1L)
#define ULONG_MAX 18446744073709551615UL
#define LLONG_MAX 9223372036854775807LL
#define LLONG_MIN (-LLONG_MAX - 1LL)
#define ULLONG_MAX 18446744073709551615ULL
#define DBL_MANT_DIG 53
#define DBL_DIG 15
#define DBL_MAX 1.7976931348623157e308
#define DBL_MIN 2.2250738585072014e-308
#define DBL_EPSILON 2.2204460492503131e-16
#define DBL_MAX_EXP 1024
#define DBL_MIN_EXP (-1021)
#define FLT_MANT_DIG 24
#define FLT_MAX 3.40282347e+38F
#define FLT_MIN 1.17549435e-38F
#define FLT_EPSILON 1.19209290e-07F

/* ---- string.h (the kernel's) ---- */
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strcpy(char *d, const char *s);
char *strncpy(char *d, const char *s, size_t n);
char *strcat(char *d, const char *s);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *h, const char *n);
size_t strlcpy(char *d, const char *s, size_t n);
long strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
int atoi(const char *s);
#define strdup fqjs_strdup
char *fqjs_strdup(const char *s);

/* ---- stdlib.h ---- */
#define malloc  fqjs_malloc
#define free    fqjs_free
#define realloc fqjs_realloc
#define calloc  fqjs_calloc
#define malloc_usable_size fqjs_usable_size
#define qsort   fqjs_qsort
#define abort   fqjs_abort
#define exit(c) fqjs_abort()
#define getenv(n) ((char *)0)
#define strtod  lc_strtod
#define alloca  __builtin_alloca
void *fqjs_malloc(size_t n);
void fqjs_free(void *p);
void *fqjs_realloc(void *p, size_t n);
void *fqjs_calloc(size_t a, size_t b);
size_t fqjs_usable_size(const void *p);
void fqjs_qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *));
void fqjs_abort(void) __attribute__((noreturn));
double lc_strtod(const char *s, char **end);
static inline int abs(int x) { return x < 0 ? -x : x; }
static inline long labs(long x) { return x < 0 ? -x : x; }
static inline long long llabs(long long x) { return x < 0 ? -x : x; }
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

/* ---- ctype.h (ASCII) ---- */
static inline int isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int isupper(int c) { return c >= 'A' && c <= 'Z'; }
static inline int islower(int c) { return c >= 'a' && c <= 'z'; }
static inline int isalpha(int c) { return isupper(c) || islower(c); }
static inline int isalnum(int c) { return isalpha(c) || isdigit(c); }
static inline int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static inline int isprint(int c) { return c >= 32 && c < 127; }
static inline int tolower(int c) { return isupper(c) ? c + 32 : c; }
static inline int toupper(int c) { return islower(c) ? c - 32 : c; }

/* ---- errno.h ---- */
#define errno lc_errno
extern int lc_errno;
#define ERANGE 34
#define EINVAL 22
#define ENOMEM 12
#define ETIMEDOUT 110
#define EINTR 4

/* ---- assert.h: QuickJS's invariants are not checked here ---- */
#define assert(x) ((void)0)

/* ---- stdio.h: no files; printing goes nowhere (console.log is the host's) ---- */
typedef struct fqjs_file FILE;
#define EOF (-1)
#define stdin  ((FILE *)0)
#define stdout ((FILE *)0)
#define stderr ((FILE *)0)
#define snprintf  lc_snprintf
#define vsnprintf lc_vsnprintf
#define sprintf   lc_sprintf
int lc_vsnprintf(char *b, size_t n, const char *fmt, va_list ap);
int lc_snprintf(char *b, size_t n, const char *fmt, ...);
int lc_sprintf(char *b, const char *fmt, ...);
#define printf(...)        0
#define fprintf(f, ...)    0
#define vfprintf(f, ...)   0
#define putchar(c)         ((void)(c))
#define fputc(c, f)        ((void)(c))
#define fputs(s, f)        0
#define fwrite(b, s, n, f) ((size_t)(n))
#define fflush(f)          0

/* ---- setjmp.h (the Lua port's) ---- */
typedef unsigned long jmp_buf[8];
#define setjmp  lc_setjmp
#define longjmp lc_longjmp
int lc_setjmp(jmp_buf b) __attribute__((returns_twice));
void lc_longjmp(jmp_buf b, int v) __attribute__((noreturn));

/* ---- math.h ---- */
#define HUGE_VAL  (__builtin_huge_val())
#define INFINITY  (__builtin_inff())
#define NAN       (__builtin_nanf(""))
#define isnan(x)    __builtin_isnan(x)
#define isinf(x)    __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x)  __builtin_signbit(x)
#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, x)
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#define M_PI 3.14159265358979323846
#define M_E  2.7182818284590452354
#define floor lc_floor
#define ceil  lc_ceil
#define fmod  lc_fmod
#define sqrt  lc_sqrt
#define sin   lc_sin
#define cos   lc_cos
#define tan   lc_tan
#define asin  lc_asin
#define acos  lc_acos
#define atan2 lc_atan2
#define exp   lc_exp
#define log   lc_log
#define log2  lc_log2
#define log10 lc_log10
#define ldexp lc_ldexp
#define frexp lc_frexp
#define fabs  lc_fabs
#define pow   fqjs_pow
#define atan  fqjs_atan
#define sinh  fqjs_sinh
#define cosh  fqjs_cosh
#define tanh  fqjs_tanh
#define asinh fqjs_asinh
#define acosh fqjs_acosh
#define atanh fqjs_atanh
#define expm1 fqjs_expm1
#define log1p fqjs_log1p
#define cbrt  fqjs_cbrt
#define hypot fqjs_hypot
#define trunc fqjs_trunc
#define round fqjs_round
#define rint  fqjs_rint
#define lrint fqjs_lrint
#define modf  fqjs_modf
#define fmin  fqjs_fmin
#define fmax  fqjs_fmax
#define copysign __builtin_copysign
#define scalbn lc_ldexp
double lc_floor(double), lc_ceil(double), lc_fmod(double, double);
double lc_sqrt(double), lc_sin(double), lc_cos(double), lc_tan(double), lc_asin(double);
double lc_acos(double), lc_atan2(double, double), lc_exp(double), lc_log(double);
double lc_log2(double), lc_log10(double), lc_ldexp(double, int), lc_frexp(double, int *), lc_fabs(double);
double fqjs_pow(double, double), fqjs_atan(double), fqjs_sinh(double), fqjs_cosh(double), fqjs_tanh(double);
double fqjs_asinh(double), fqjs_acosh(double), fqjs_atanh(double), fqjs_expm1(double), fqjs_log1p(double);
double fqjs_cbrt(double), fqjs_hypot(double, double), fqjs_trunc(double), fqjs_round(double), fqjs_rint(double);
long fqjs_lrint(double);
double fqjs_modf(double, double *), fqjs_fmin(double, double), fqjs_fmax(double, double);

/* ---- fenv.h: round to nearest only ---- */
#define FE_TONEAREST  0
#define FE_DOWNWARD   0x400
#define FE_UPWARD     0x800
#define FE_TOWARDZERO 0xc00
static inline int fesetround(int r) { (void)r; return 0; }
static inline int fegetround(void) { return FE_TONEAREST; }

/* ---- time.h, sys/time.h ---- */
typedef long time_t;
typedef long clock_t;
typedef long suseconds_t;
struct timeval { time_t tv_sec; suseconds_t tv_usec; };
struct timespec { time_t tv_sec; long tv_nsec; };
struct timezone { int tz_minuteswest, tz_dsttime; };
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    long tm_gmtoff;
    const char *tm_zone;
};
#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1
typedef int clockid_t;
#define gettimeofday fqjs_gettimeofday
#define clock_gettime fqjs_clock_gettime
#define localtime_r fqjs_localtime_r
#define gmtime_r fqjs_gmtime_r
#define mktime fqjs_mktime
#define time fqjs_time
int fqjs_gettimeofday(struct timeval *tv, void *tz);
int fqjs_clock_gettime(clockid_t c, struct timespec *ts);
struct tm *fqjs_localtime_r(const time_t *t, struct tm *out);
struct tm *fqjs_gmtime_r(const time_t *t, struct tm *out);
time_t fqjs_mktime(struct tm *tm);
time_t fqjs_time(time_t *t);

/* ---- pthread.h: one thread per interpreter; the class id lock is not needed ---- */
typedef int pthread_mutex_t;
typedef int pthread_cond_t;
typedef int pthread_condattr_t;
#define PTHREAD_MUTEX_INITIALIZER 0
static inline int pthread_mutex_lock(pthread_mutex_t *m) { (void)m; return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }
static inline int pthread_cond_init(pthread_cond_t *c, void *a) { (void)c; (void)a; return 0; }
static inline int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }
static inline int pthread_cond_signal(pthread_cond_t *c) { (void)c; return 0; }
static inline int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { (void)c; (void)m; return 0; }
static inline int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t)
{ (void)c; (void)m; (void)t; return ETIMEDOUT; }
static inline int pthread_condattr_init(pthread_condattr_t *a) { (void)a; return 0; }
static inline int pthread_condattr_setclock(pthread_condattr_t *a, int c) { (void)a; (void)c; return 0; }
static inline int pthread_condattr_destroy(pthread_condattr_t *a) { (void)a; return 0; }
static inline int pthread_cond_init2(void) { return 0; }

/* ---- stdatomic.h (clang builtins) ---- */
#define memory_order_seq_cst __ATOMIC_SEQ_CST
#define atomic_load(p)                 __c11_atomic_load((p), __ATOMIC_SEQ_CST)
#define atomic_store(p, v)             __c11_atomic_store((p), (v), __ATOMIC_SEQ_CST)
#define atomic_exchange(p, v)          __c11_atomic_exchange((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_add(p, v)         __c11_atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_sub(p, v)         __c11_atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_and(p, v)         __c11_atomic_fetch_and((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_or(p, v)          __c11_atomic_fetch_or((p), (v), __ATOMIC_SEQ_CST)
#define atomic_fetch_xor(p, v)         __c11_atomic_fetch_xor((p), (v), __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_strong(p, e, v) \
    __c11_atomic_compare_exchange_strong((p), (e), (v), __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

#endif
