/* ============================================================================
 * linux_mm.c -- mmap, munmap and mprotect of a Linux program (linux_int.h)
 *
 * Space is handed out downward from LINUX_MMAP_TOP and not reused (the
 * address space is 128 TiB). A mapping with access gets its frames at once,
 * zeroed or filled from its file; PROT_NONE only reserves, and mprotect gives
 * frames to the pages it opens. MAP_FIXED replaces what was there. A private
 * file mapping is a copy: writes stay in the program.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/klog.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "kernel/sched/task.h"

#define PROT_WRITE_L 2
#define PROT_EXEC_L  4
#define MAP_SHARED_L    0x01
#define MAP_FIXED_L     0x10
#define MAP_ANONYMOUS_L 0x20
#define MAP_GROWSDOWN_L 0x100
#define MAP_FIXED_NOREPLACE_L 0x100000

uint64_t lx_vm_bits(uint64_t prot)
{
    uint64_t b = VMM_FLAG_PRESENT | VMM_FLAG_USER;
    if (prot & PROT_WRITE_L) b |= VMM_FLAG_WRITABLE;
    if (!(prot & PROT_EXEC_L)) b |= VMM_FLAG_NX;
    return b;
}

/* Addresses a program may map at: not FarfaOS's own windows below 1 GiB. */
static int range_ok(uint64_t a, uint64_t len)
{
    return a >= USER_APP_BASE && len <= L_USER_TOP && a <= L_USER_TOP - len;
}

/* Give frames to the absent pages of [a, a + len), with `bits`. */
static int fill_absent(uintptr_t root, uint64_t a, uint64_t len, uint64_t bits)
{
    for (uint64_t p = a; p < a + len; p += L_PAGE) {
        if (vmm_query_pte_raw_in(root, p) != 0) continue;
        if (vmm_fill_user_pages(root, p, p + L_PAGE, bits, NULL, NULL) != 0) return -1;
    }
    return 0;
}

int64_t lx_mmap(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                int64_t fd, uint64_t off)
{
    uintptr_t root = vmm_active_root();
    uint64_t base;

    if (!lp) return -L_ENOMEM;
    if (!len || (off & (L_PAGE - 1))) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!(flags & MAP_ANONYMOUS_L)) {
        if (fd < 0 || lx_fd_is_console(lp, (uint64_t)fd)) return -L_EBADF;
        if ((flags & MAP_SHARED_L) && (prot & PROT_WRITE_L))
            klog(LOG_WARN, "linux", "mmap partag\xc3\xa9" "e en \xc3\xa9" "criture : "
                 "les \xc3\xa9" "critures restent en m\xc3\xa9moire");
    }
    if (flags & (MAP_FIXED_L | MAP_FIXED_NOREPLACE_L)) {
        if (addr & (L_PAGE - 1)) return -L_EINVAL;
        if (!range_ok(addr, len)) return -L_ENOMEM;
        base = addr;
        if (flags & MAP_FIXED_NOREPLACE_L) {
            for (uint64_t p = base; p < base + len; p += L_PAGE)
                if (vmm_query_pte_raw_in(root, p) != 0) return -L_EEXIST;
        }
        vmm_unmap_user_range(root, base, len / L_PAGE);
    } else {
        uint64_t align = len >= (2ull << 20) ? (2ull << 20) : 0x10000;
        if (lp->mmap_top < LINUX_MMAP_FLOOR + len + align) return -L_ENOMEM;
        base = (lp->mmap_top - len) & ~(align - 1);
        lp->mmap_top = base - L_PAGE;                  /* a hole between mappings */
    }
    if (prot == 0) return (int64_t)base;              /* reserved: frames come with mprotect */

    if (vmm_fill_user_pages(root, base, base + len, VMM_USER_RW | VMM_FLAG_NX, NULL, NULL) != 0) {
        vmm_unmap_user_range(root, base, len / L_PAGE);
        return -L_ENOMEM;
    }
    if (!(flags & MAP_ANONYMOUS_L)) {
        int r = lx_fd_read_into(lp, (uint64_t)fd, off, base, len);
        if (r) { vmm_unmap_user_range(root, base, len / L_PAGE); return r; }
    }
    (void)vmm_protect_present_range(base, len, lx_vm_bits(prot));
    return (int64_t)base;
}

int64_t lx_munmap(struct linux_proc *lp, uint64_t addr, uint64_t len)
{
    (void)lp;
    if ((addr & (L_PAGE - 1)) || !len) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!range_ok(addr, len)) return 0;               /* nothing of the program's there */
    vmm_unmap_user_range(vmm_active_root(), addr, len / L_PAGE);
    return 0;
}

int64_t lx_mprotect(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot)
{
    uintptr_t root = vmm_active_root();
    (void)lp;
    if (addr & (L_PAGE - 1)) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!len) return 0;
    if (!range_ok(addr, len)) return 0;               /* FarfaOS's windows keep their rights */
    if (prot == 0) return 0;                          /* kept as it is (pages are not taken back) */
    if (fill_absent(root, addr, len, VMM_USER_RW | VMM_FLAG_NX) != 0) return -L_ENOMEM;
    (void)vmm_protect_present_range(addr, len, lx_vm_bits(prot));
    return 0;
}
