/* flibc_types.h -- types and limits of the small C library Lua 5.4 needs inside the FarfaOS 64 kernel.
 *
 * The kernel has no hosted libc. memcpy, memmove, memset, memcmp, memchr,
 * strlen, strcmp, strncmp, strcpy, strchr and strstr come from the kernel's
 * own string.c; everything else is written in lua_port.c under an lc_ prefix
 * (adapted from FarfaOS 2's ext_lua.c, for x86-64). LP64: long is 64 bits. */
#ifndef FARFA_LUA_FLIBC_TYPES_H
#define FARFA_LUA_FLIBC_TYPES_H

typedef unsigned long size_t;
typedef long ptrdiff_t;
typedef long intptr_t;
typedef unsigned long uintptr_t;
typedef long long intmax_t;
typedef unsigned long long uintmax_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
#ifndef offsetof
#define offsetof(t, m) __builtin_offsetof(t, m)
#endif
typedef __builtin_va_list va_list;
#ifndef va_start
#define va_start(ap, p) __builtin_va_start(ap, p)
#define va_end(ap)      __builtin_va_end(ap)
#define va_arg(ap, t)   __builtin_va_arg(ap, t)
#define va_copy(d, s)   __builtin_va_copy(d, s)
#endif

/* limits.h */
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
#define MB_LEN_MAX 4

/* float.h */
#define FLT_RADIX 2
#define DBL_MANT_DIG 53
#define DBL_DIG 15
#define DBL_MAX_10_EXP 308
#define DBL_MAX 1.7976931348623157e308
#define DBL_MIN 2.2250738585072014e-308
#define DBL_EPSILON 2.2204460492503131e-16
#define FLT_MANT_DIG 24
#define LDBL_MANT_DIG 64

#endif
