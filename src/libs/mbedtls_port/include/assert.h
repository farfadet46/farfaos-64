/* FarfaOS: <assert.h> for Mbed TLS: assertions compile out. */
#pragma once
#define assert(x) ((void)0)
#ifndef static_assert
#define static_assert _Static_assert
#endif
