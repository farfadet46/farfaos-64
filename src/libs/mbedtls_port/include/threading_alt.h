/* FarfaOS: MBEDTLS_THREADING_ALT mutex type. The kernel side
 * (src/kernel/net/tls.c) installs init/free/lock/unlock with
 * mbedtls_threading_set_alt(); the storage is opaque here so Mbed TLS does
 * not need the kernel headers. */
#pragma once
typedef struct mbedtls_threading_mutex_t {
    void *k;                  /* the kernel mutex (kmalloc'd) */
    char  is_valid;
} mbedtls_threading_mutex_t;
