/* FarfaOS: freestanding <stddef.h> for Mbed TLS (see farfa_mbedtls_config.h). */
#pragma once
#include "kernel/types.h"
typedef long ptrdiff_t;
#ifndef offsetof
#define offsetof(t, m) __builtin_offsetof(t, m)
#endif
