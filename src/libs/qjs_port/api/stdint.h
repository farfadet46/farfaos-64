/* js_host.c sees QuickJS through these: the kernel has the fixed-width types */
#include "kernel/types.h"
#ifndef INT32_MAX
#define INT32_MIN  (-2147483647 - 1)
#define INT32_MAX  2147483647
#define UINT32_MAX 4294967295U
#define INT64_MAX  9223372036854775807L
#define INT64_MIN  (-INT64_MAX - 1L)
#endif
typedef long intptr_t;
#ifndef INTPTR_MAX
#define INTPTR_MAX INT64_MAX                  /* quickjs.h: 64-bit pointers (JS_PTR64) */
#endif
