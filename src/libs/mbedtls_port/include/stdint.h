/* FarfaOS: freestanding <stdint.h> for Mbed TLS. kernel/types.h first: it
 * only typedefs while UINT8_MAX is not defined yet. */
#pragma once
#include "kernel/types.h"
#ifndef UINT8_MAX
#define UINT8_MAX   0xFF
#define UINT16_MAX  0xFFFF
#define UINT32_MAX  0xFFFFFFFFu
#define UINT64_MAX  0xFFFFFFFFFFFFFFFFull
#define INT8_MAX    0x7F
#define INT16_MAX   0x7FFF
#define INT32_MAX   0x7FFFFFFF
#define INT64_MAX   0x7FFFFFFFFFFFFFFFll
#define INT32_MIN   (-INT32_MAX - 1)
#define INT64_MIN   (-INT64_MAX - 1)
#endif
#ifndef SIZE_MAX
#define SIZE_MAX    UINT64_MAX
#endif
#ifndef UINTPTR_MAX
#define UINTPTR_MAX UINT64_MAX
#endif
typedef int64_t  intptr_t;
typedef uint64_t uintmax_t;
typedef int64_t  intmax_t;
