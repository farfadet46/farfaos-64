/* fmedia.h -- the small C library the video decoders need in FarfaOS 64
 * programs (src/libs/h264bsd: H.264; src/libs/faad2: AAC).
 *
 * Every standard header they include (stdlib.h, math.h, stdio.h...) is a
 * one-line file in this directory that includes this one. Programs have no
 * hosted libc: string functions come from FarfaOS's string.c, the maths
 * from src/libs/lua_port/lua_port.c (lc_*), the heap from
 * src/libs/media_port/media_port.c (fmedia_*). LP64. */
#ifndef FARFA_FMEDIA_H
#define FARFA_FMEDIA_H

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
typedef long off_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
#define offsetof(t, m) __builtin_offsetof(t, m)
typedef __builtin_va_list va_list;
#define va_start(ap, p) __builtin_va_start(ap, p)
#define va_end(ap)      __builtin_va_end(ap)
#define va_arg(ap, t)   __builtin_va_arg(ap, t)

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
#define SIZE_MAX   UINT64_MAX
#define CHAR_BIT 8
#define SHRT_MIN (-32768)
#define SHRT_MAX 32767
#define INT_MIN (-2147483647 - 1)
#define INT_MAX 2147483647
#define UINT_MAX 4294967295U
#define LONG_MAX 9223372036854775807L
#define DBL_MAX 1.7976931348623157e308
#define DBL_MIN 2.2250738585072014e-308
#define DBL_EPSILON 2.2204460492503131e-16
#define FLT_MAX 3.40282347e+38F
#define FLT_MIN 1.17549435e-38F
#define FLT_EPSILON 1.19209290e-07F

/* string.h */
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
char *strcpy(char *d, const char *s);

/* stdlib.h */
#define malloc  fmedia_malloc
#define free    fmedia_free
#define realloc fmedia_realloc
#define calloc  fmedia_calloc
#define abort() ((void)0)
#define exit(c) ((void)0)
void *fmedia_malloc(size_t n);
void fmedia_free(void *p);
void *fmedia_realloc(void *p, size_t n);
void *fmedia_calloc(size_t a, size_t b);
#define qsort   fmedia_qsort
void fmedia_qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *));
static inline int abs(int x) { return x < 0 ? -x : x; }
static inline long labs(long x) { return x < 0 ? -x : x; }

/* assert.h: not checked */
#define assert(x) ((void)0)

/* stdio.h: nothing is printed */
typedef struct fmedia_file FILE;
#define stdout ((FILE *)0)
#define stderr ((FILE *)0)
#define printf(...)     0
#define fprintf(f, ...) 0
#define fflush(f)       0
#define snprintf  lc_snprintf
#define sprintf   lc_sprintf
int lc_snprintf(char *b, size_t n, const char *fmt, ...);
int lc_sprintf(char *b, const char *fmt, ...);

/* math.h */
#define M_PI 3.14159265358979323846
#define floor lc_floor
#define ceil  lc_ceil
#define sqrt  lc_sqrt
#define sin   lc_sin
#define cos   lc_cos
#define exp   lc_exp
#define log   lc_log
#define fabs  lc_fabs
#define pow   lc_pow
double lc_floor(double), lc_ceil(double), lc_sqrt(double), lc_sin(double), lc_cos(double);
double lc_exp(double), lc_log(double), lc_fabs(double), lc_pow(double, double);

#endif
