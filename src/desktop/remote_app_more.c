/* ============================================================================
 * remote_app_more.c -- the applications' service, continued: what only some
 * applications use (the settings store; and, further down, Paramètres, the
 * network, Lua and the installer). See include/desktop/farfa_abi.h.
 * ============================================================================ */

#include "desktop/remote_app.h"
#include "desktop/farfa_abi.h"
#include "desktop/farfa_settings.h"
#include "kernel/cpu_security.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "libc/string.h"

static int ok_range(uint64_t p, uint64_t n) { return p && p < MM_USER_END && n <= MM_USER_END - p; }

static int get_str(char *dst, uint64_t src, uint32_t cap)
{
    uint32_t i = 0;
    if (!src || !cap) return -1;
    while (i < cap) {
        uint64_t a = src + i;
        uint32_t chunk = (uint32_t)(VMM_PAGE_SIZE - (a & (VMM_PAGE_SIZE - 1)));
        if (chunk > cap - i) chunk = cap - i;
        if (!ok_range(a, chunk) || copy_from_user(dst + i, (const void *)a, chunk) != 0) return -1;
        for (uint32_t k = 0; k < chunk; k++)
            if (!dst[i + k]) return 0;
        i += chunk;
    }
    dst[cap - 1] = 0;
    return -1;
}

static int put(uint64_t dst, const void *src, uint32_t n)
{
    if (!ok_range(dst, n)) return -1;
    return copy_to_user((void *)dst, src, n) == 0 ? 0 : -1;
}

int remote_app_more(struct ra_proc *p, uint32_t op, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5)
{
    char name[64], val[160];
    (void)p; (void)a4; (void)a5;

    switch (op) {
    case FOP_SET_GET_DWORD: {
        uint32_t v;
        if (get_str(name, a1, sizeof name) != 0) return -1;
        v = farfa_get_dword(name, (uint32_t)a2);
        return put(a3, &v, sizeof v);
    }
    case FOP_SET_SET_DWORD:
        if (!farfa_app_trusted() || get_str(name, a1, sizeof name) != 0) return -1;
        farfa_set_dword(name, (uint32_t)a2);
        return 0;
    case FOP_SET_GET_STR: {
        uint32_t cap = (uint32_t)a3 < sizeof val ? (uint32_t)a3 : sizeof val;
        int found;
        if (!cap || get_str(name, a1, sizeof name) != 0) return -1;
        found = farfa_get_str(name, val, cap);
        if (!found) val[0] = 0;
        if (put(a2, val, (uint32_t)strlen(val) + 1) != 0) return -1;
        return found;
    }
    case FOP_SET_SET_STR:
        if (!farfa_app_trusted() || get_str(name, a1, sizeof name) != 0 ||
            get_str(val, a2, sizeof val) != 0) return -1;
        farfa_set_str(name, val);
        return 0;
    default:
        return -1;
    }
}
