/* flibc.h -- the small C library Lua 5.4 needs inside the FarfaOS 64 kernel.
 * Types and limits are in flibc_types.h (shared with the binding files). */
#ifndef FARFA_LUA_FLIBC_H
#define FARFA_LUA_FLIBC_H
#include "flibc_types.h"

/* string.h */
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strcpy(char *d, const char *s);
char *strchr(const char *s, int c);
char *strstr(const char *h, const char *n);
#define strspn   lc_strspn
#define strpbrk  lc_strpbrk
#define strcoll  lc_strcoll
#define strerror lc_strerror
size_t lc_strspn(const char *s, const char *acc);
char *lc_strpbrk(const char *s, const char *acc);
int lc_strcoll(const char *a, const char *b);
char *lc_strerror(int e);

/* stdlib.h: Lua allocates through lua_newstate's allocator only */
#define strtod  lc_strtod
#define abort   lc_abort
#define getenv(n) ((char *)0)
#define realloc(p, n) lc_no_realloc()
#define free(p) ((void)(p))
void *lc_no_realloc(void);
double lc_strtod(const char *s, char **end);
void lc_abort(void) __attribute__((noreturn));
static inline int abs(int x) { return x < 0 ? -x : x; }
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

/* ctype.h (ASCII only) */
static inline int isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int isupper(int c) { return c >= 'A' && c <= 'Z'; }
static inline int islower(int c) { return c >= 'a' && c <= 'z'; }
static inline int isalpha(int c) { return isupper(c) || islower(c); }
static inline int isalnum(int c) { return isalpha(c) || isdigit(c); }
static inline int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static inline int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static inline int iscntrl(int c) { return (c >= 0 && c < 32) || c == 127; }
static inline int isgraph(int c) { return c > 32 && c < 127; }
static inline int isprint(int c) { return c >= 32 && c < 127; }
static inline int ispunct(int c) { return isgraph(c) && !isalnum(c); }
static inline int tolower(int c) { return isupper(c) ? c + 32 : c; }
static inline int toupper(int c) { return islower(c) ? c - 32 : c; }

/* errno.h */
#define errno lc_errno
extern int lc_errno;
#define ERANGE 34
#define EINVAL 22

/* locale.h */
struct lconv { char *decimal_point; };
#define localeconv lc_localeconv
struct lconv *lc_localeconv(void);
#define LC_ALL 0
#define LC_NUMERIC 1

/* time.h */
typedef long long time_t;
typedef long clock_t;
#define CLOCKS_PER_SEC 1000
#define time  lc_time
#define clock lc_clock
time_t lc_time(time_t *t);
clock_t lc_clock(void);

/* setjmp.h: rbx, rbp, r12, r13, r14, r15, rsp, rip */
typedef unsigned long jmp_buf[8];
#define setjmp  lc_setjmp
#define longjmp lc_longjmp
#define _setjmp  lc_setjmp
#define _longjmp lc_longjmp
int lc_setjmp(jmp_buf b) __attribute__((returns_twice));
void lc_longjmp(jmp_buf b, int v) __attribute__((noreturn));

/* math.h (x87 instructions, extended precision) */
#define HUGE_VAL (__builtin_huge_val())
#define floor lc_floor
#define ceil  lc_ceil
#define fmod  lc_fmod
#define pow   lc_pow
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
double lc_floor(double), lc_ceil(double), lc_fmod(double, double), lc_pow(double, double);
double lc_sqrt(double), lc_sin(double), lc_cos(double), lc_tan(double), lc_asin(double);
double lc_acos(double), lc_atan2(double, double), lc_exp(double), lc_log(double);
double lc_log2(double), lc_log10(double), lc_ldexp(double, int), lc_frexp(double, int *), lc_fabs(double);

/* stdio.h: no C files (programs use the FarfaOS functions) */
typedef struct lc_file FILE;
#define EOF (-1)
#define BUFSIZ 512
#define stdin  ((FILE *)0)
#define stdout ((FILE *)0)
#define stderr ((FILE *)0)
#define snprintf  lc_snprintf
#define sprintf   lc_sprintf
#define vsnprintf lc_vsnprintf
#define fopen(n, m)       ((FILE *)0)
#define freopen(n, m, f)  ((FILE *)0)
#define fclose(f)         0
#define getc(f)           EOF
#define fread(b, s, n, f) 0
#define fwrite(b, s, n, f) 0
#define feof(f)           1
#define ferror(f)         0
#define fflush(f)         0
#define fprintf(f, ...)   0
#define printf(...)       0
int lc_vsnprintf(char *b, size_t n, const char *fmt, va_list ap);
int lc_snprintf(char *b, size_t n, const char *fmt, ...);
int lc_sprintf(char *b, const char *fmt, ...);

/* signal.h */
typedef int sig_atomic_t;
#endif
