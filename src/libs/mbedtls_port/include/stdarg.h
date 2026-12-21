/* FarfaOS: freestanding <stdarg.h> for Mbed TLS (libc/string.h has va_*). */
#pragma once
#include "libc/string.h"
#ifndef va_copy
#define va_copy(d, s) __builtin_va_copy(d, s)
#endif
