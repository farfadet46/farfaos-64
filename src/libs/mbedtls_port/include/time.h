/* FarfaOS: <time.h> for Mbed TLS. The clock comes from the kernel through
 * MBEDTLS_PLATFORM_TIME_MACRO / MBEDTLS_PLATFORM_GMTIME_R_ALT /
 * MBEDTLS_PLATFORM_MS_TIME_ALT (src/kernel/net/tls.c); only struct tm is
 * needed here. */
#pragma once
#include "kernel/types.h"
typedef int64_t time_t;          /* same type as kernel/time.h: a repeated typedef is allowed */
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
