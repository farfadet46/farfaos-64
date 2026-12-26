/* ============================================================================
 * linux_mm.c -- the address space of a Linux program (linux_int.h)
 *
 * A program reserves far more than it uses: Chromium takes 1.5 TiB of
 * addresses and touches 150 MiB. So mmap only writes a range in the table of
 * the process (struct lx_vma, sorted); a page gets its frame at the first
 * access, from the page fault (linux_page_fault) or before the kernel copies
 * from or to it (lx_prefault). An anonymous page is zeroed, a file's is read
 * with its neighbours, a memfd's is the memfd's own frame, the same wherever
 * it is mapped.
 *
 * A private file mapping is a copy. So is a shared one of a real file: the
 * writes stay in memory.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "kernel/sched/task.h"
#include "kernel/smp.h"
#include "libc/string.h"

#define PROT_READ_L  1
#define PROT_WRITE_L 2
#define PROT_EXEC_L  4
#define MAP_SHARED_L    0x01
#define MAP_FIXED_L     0x10
#define MAP_ANONYMOUS_L 0x20
#define MAP_FIXED_NOREPLACE_L 0x100000

#define FILE_AROUND 16u             /* pages read with the one touched: 64 KiB */
#define ANON_AROUND 4u

#define VMA_PAGES ((LINUX_VMA_MAX * sizeof(struct lx_vma) + L_PAGE - 1) / L_PAGE)

uint64_t lx_vm_bits(uint64_t prot)
{
    uint64_t b = VMM_FLAG_PRESENT;
    if (prot & (PROT_READ_L | PROT_WRITE_L | PROT_EXEC_L)) b |= VMM_FLAG_USER;
    if (prot & PROT_WRITE_L) b |= VMM_FLAG_WRITABLE;
    if (!(prot & PROT_EXEC_L)) b |= VMM_FLAG_NX;
    return b;
}

/* Addresses a program may map at: not FarfaOS's own windows below 1 GiB. */
static int range_ok(uint64_t a, uint64_t len)
{
    return a >= USER_APP_BASE && len <= L_USER_TOP && a <= L_USER_TOP - len;
}

int lx_mm_init(struct linux_proc *lp)
{
    uintptr_t phys = pmm_alloc_contiguous(VMA_PAGES);
    if (!phys) return -L_ENOMEM;
    lp->vma = (struct lx_vma *)mm_phys_to_hhdm(phys);
    lp->nvma = 0;
    lp->mmap_top = LINUX_MMAP_TOP;
    mutex_init(&lp->mm_lock, "linux_mm");
    return 0;
}

void lx_mm_free(struct linux_proc *lp)
{
    if (!lp->vma) return;
    for (uint32_t i = 0; i < lp->nvma; i++)
        if (lp->vma[i].file) lx_file_put(lp->vma[i].file);
    pmm_free_contiguous(mm_hhdm_to_phys(lp->vma), VMA_PAGES);
    lp->vma = NULL;
    lp->nvma = 0;
}

/* ---- the table (mm_lock held) --------------------------------------------- */

/* The first range that ends after addr. */
static uint32_t vma_at(const struct linux_proc *lp, uint64_t addr)
{
    uint32_t lo = 0, hi = lp->nvma;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (lp->vma[m].end <= addr) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static struct lx_vma *vma_find(struct linux_proc *lp, uint64_t addr)
{
    uint32_t i = vma_at(lp, addr);
    return i < lp->nvma && lp->vma[i].start <= addr ? &lp->vma[i] : NULL;
}

static int vma_insert(struct linux_proc *lp, uint32_t i, const struct lx_vma *v)
{
    if (lp->nvma >= LINUX_VMA_MAX) return -L_ENOMEM;
    memmove(&lp->vma[i + 1], &lp->vma[i], (lp->nvma - i) * sizeof *v);
    lp->vma[i] = *v;
    lp->nvma++;
    if (v->file) lx_file_get(v->file);
    return 0;
}

static void vma_delete(struct linux_proc *lp, uint32_t i)
{
    struct lx_file *f = lp->vma[i].file;
    memmove(&lp->vma[i], &lp->vma[i + 1], (lp->nvma - i - 1) * sizeof lp->vma[0]);
    lp->nvma--;
    if (f) lx_file_put(f);
}

/* Cut the range that crosses addr in two. */
static int vma_cut(struct linux_proc *lp, uint64_t addr)
{
    uint32_t i = vma_at(lp, addr);
    struct lx_vma hi;
    if (i >= lp->nvma || lp->vma[i].start >= addr) return 0;
    hi = lp->vma[i];
    hi.off += addr - hi.start;
    hi.start = addr;
    if (vma_insert(lp, i + 1, &hi)) return -L_ENOMEM;
    lp->vma[i].end = addr;
    return 0;
}

static int joins(const struct lx_vma *a, const struct lx_vma *b)
{
    if (a->end != b->start || a->prot != b->prot || a->file != b->file || a->shared != b->shared) return 0;
    if (!a->file) return 1;
    return a->off + (a->end - a->start) == b->off && a->fend == b->fend;
}

/* Join the ranges around i with their equal neighbours. */
static void vma_join(struct linux_proc *lp, uint32_t from, uint32_t to)
{
    uint32_t i = from ? from - 1 : 0;
    while (i + 1 < lp->nvma && i <= to) {
        if (joins(&lp->vma[i], &lp->vma[i + 1])) {
            lp->vma[i].end = lp->vma[i + 1].end;
            vma_delete(lp, i + 1);
            if (to) to--;
        } else {
            i++;
        }
    }
}

/* Give back the frames of [a, b): the empty spans are stepped over. */
static void drop_pages(uint64_t a, uint64_t b)
{
    uintptr_t root = vmm_active_root();
    while (a < b) {
        uint64_t p = vmm_next_used_in(root, a, b), n;
        if (p >= b) break;
        n = (b - p) / L_PAGE;
        if (n > 512) n = 512;
        vmm_unmap_user_range(root, p, n);
        a = p + n * L_PAGE;
    }
}

/* Take [a, b) out of the table, with its pages. */
static int vma_clear(struct linux_proc *lp, uint64_t a, uint64_t b)
{
    uint32_t i;
    if (vma_cut(lp, a) || vma_cut(lp, b)) return -L_ENOMEM;
    i = vma_at(lp, a);
    while (i < lp->nvma && lp->vma[i].start < b) vma_delete(lp, i);
    drop_pages(a, b);
    return 0;
}

static int vma_put(struct linux_proc *lp, const struct lx_vma *v)
{
    uint32_t i = vma_at(lp, v->start);
    int r = vma_insert(lp, i, v);
    if (!r) vma_join(lp, i, i + 1);
    return r;
}

static int range_free(struct linux_proc *lp, uint64_t a, uint64_t len)
{
    uint32_t i = vma_at(lp, a);
    return i >= lp->nvma || lp->vma[i].start >= a + len;
}

/* Room for len bytes: below mmap_top, or in a hole left above it. */
static uint64_t find_room(struct linux_proc *lp, uint64_t len)
{
    uint64_t align = len >= (2ull << 20) ? (2ull << 20) : 0x10000, base;
    if (lp->mmap_top >= LINUX_MMAP_FLOOR + len + align) {
        base = (lp->mmap_top - len) & ~(align - 1);
        if (range_free(lp, base, len)) {
            lp->mmap_top = base - L_PAGE;                      /* a hole between mappings */
            return base;
        }
    }
    base = (LINUX_MMAP_TOP - len) & ~(align - 1);
    for (uint32_t i = lp->nvma; i-- > 0;) {
        struct lx_vma *v = &lp->vma[i];
        if (v->start >= LINUX_MMAP_TOP || v->end <= base) continue;
        if (v->start < LINUX_MMAP_FLOOR + len + align) return 0;
        base = (v->start - L_PAGE - len) & ~(align - 1);
    }
    return base >= LINUX_MMAP_FLOOR ? base : 0;
}

/* ---- memfd ---------------------------------------------------------------- */

int64_t lx_memfd_resize(struct lx_file *f, uint64_t size)
{
    uint64_t n = (size + L_PAGE - 1) / L_PAGE;
    if (size > (1ull << 31)) return -L_ENOMEM;
    if (n > f->nframes) {
        uintptr_t *t = (uintptr_t *)kmalloc_zeroed(n * sizeof *t);
        if (!t) return -L_ENOMEM;
        if (f->frames) memcpy(t, f->frames, f->nframes * sizeof *t);
        kfree(f->frames);
        f->frames = t;
        f->nframes = n;
    }
    /* A smaller one keeps its frames: a mapping may still name them. */
    f->size = size;
    return 0;
}

uintptr_t lx_memfd_frame(struct lx_file *f, uint64_t index)
{
    uintptr_t fr, was = 0;
    if (index >= f->nframes) return 0;
    fr = __atomic_load_n(&f->frames[index], __ATOMIC_ACQUIRE);
    if (fr) return fr;
    if (!(fr = pmm_alloc_frame())) return 0;
    memset(mm_phys_to_hhdm(fr), 0, L_PAGE);
    if (!__atomic_compare_exchange_n(&f->frames[index], &was, fr, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pmm_free_frame(fr);
        return was;
    }
    return fr;
}

/* ---- the touch ------------------------------------------------------------ */

static int pte_allows(uint64_t pte, uint32_t access)
{
    if (!(pte & VMM_FLAG_PRESENT) || !(pte & VMM_FLAG_USER)) return 0;
    if ((access & PROT_WRITE_L) && !(pte & VMM_FLAG_WRITABLE)) return 0;
    if ((access & PROT_EXEC_L) && (pte & VMM_FLAG_NX)) return 0;
    return 1;
}

static int put_frame(uintptr_t root, uint64_t va, uintptr_t fr, uint64_t bits)
{
    if (vmm_map_user_range(root, va, fr, 1, bits | VMM_FLAG_PAGE_OWNED) == 0) return 0;
    pmm_free_frame(fr);
    return -L_ENOMEM;
}

static int touch_anon(struct linux_proc *lp, uintptr_t root, const struct lx_vma *v, uint64_t pg, uint64_t bits)
{
    uint64_t a = pg & ~(uint64_t)(ANON_AROUND * L_PAGE - 1), b = a + ANON_AROUND * L_PAGE;
    if (a < v->start) a = v->start;
    if (b > v->end) b = v->end;
    for (; a < b; a += L_PAGE) {
        uintptr_t fr;
        if (vmm_query_pte_raw_in(root, a) != 0) continue;
        if (!(fr = pmm_alloc_frame())) {
            if (a > pg) return 0;
            return -L_ENOMEM;
        }
        memset(mm_phys_to_hhdm(fr), 0, L_PAGE);
        if (put_frame(root, a, fr, bits)) return -L_ENOMEM;
        lp->mm_pages++;
    }
    return 0;
}

static int touch_file(struct linux_proc *lp, uintptr_t root, const struct lx_vma *v, uint64_t pg, uint64_t bits)
{
    uint64_t a = pg & ~(uint64_t)(FILE_AROUND * L_PAGE - 1), b = a + FILE_AROUND * L_PAGE, want, foff;
    uint8_t *k;
    int got = 0;

    if (a < v->start) a = v->start;
    if (b > v->end) b = v->end;
    want = v->fend > a ? (v->fend < b ? v->fend : b) - a : 0;
    foff = v->off + (a - v->start);
    k = (uint8_t *)kmalloc(FILE_AROUND * L_PAGE);
    if (!k) return -L_ENOMEM;
    if (want && foff < v->file->node->size) {
        uint64_t left = v->file->node->size - foff;
        if (want > left) want = left;
        while ((uint64_t)got < want) {
            int r = vfs_read(v->file->node, (uint32_t)(foff + (uint64_t)got), (uint32_t)(want - (uint64_t)got),
                             k + got);
            if (r <= 0) break;
            got += r;
        }
        if ((uint64_t)got < want) {
            kfree(k);
            klog(LOG_WARN, "linux", "lecture du fichier impossible en 0x%x", foff);
            return -L_EIO;
        }
    }
    memset(k + got, 0, FILE_AROUND * L_PAGE - (uint64_t)got);
    for (uint64_t p = a; p < b; p += L_PAGE) {
        uintptr_t fr;
        if (vmm_query_pte_raw_in(root, p) != 0) continue;
        if (!(fr = pmm_alloc_frame())) { kfree(k); return p > pg ? 0 : -L_ENOMEM; }
        memcpy(mm_phys_to_hhdm(fr), k + (p - a), L_PAGE);
        if (put_frame(root, p, fr, bits)) { kfree(k); return -L_ENOMEM; }
        lp->mm_pages++;
    }
    kfree(k);
    return 0;
}

int lx_touch(struct linux_proc *lp, uint64_t addr, uint32_t access)
{
    uintptr_t root = vmm_active_root();
    uint64_t pg = addr & ~(L_PAGE - 1), pte, bits;
    struct lx_vma *v;
    int r = 0;

    mutex_lock(&lp->mm_lock);
    v = vma_find(lp, pg);
    if (!v || !(v->prot & access)) { mutex_unlock(&lp->mm_lock); return -L_EFAULT; }
    lp->mm_faults++;
    bits = lx_vm_bits(v->prot);
    pte = vmm_query_pte_raw_in(root, pg);
    if (pte & VMM_FLAG_PRESENT) {                              /* there, with older rights */
        if (!pte_allows(pte, access) && vmm_protect_present_range(pg, L_PAGE, bits)) r = -L_ENOMEM;
    } else if (v->file && v->file->memfd) {
        uint64_t i = (v->off + (pg - v->start)) / L_PAGE;
        uintptr_t fr = lx_memfd_frame(v->file, i);
        if (!fr) r = i >= v->file->nframes ? -L_EFAULT : -L_ENOMEM;
        else if (vmm_map_user_range(root, pg, fr, 1, bits)) r = -L_ENOMEM;
    } else if (v->file) {
        r = touch_file(lp, root, v, pg, bits);
    } else {
        r = touch_anon(lp, root, v, pg, bits);
    }
    mutex_unlock(&lp->mm_lock);
    return r;
}

int lx_prefault(uint64_t addr, uint64_t n, int write)
{
    struct linux_proc *lp = linux_proc_current();
    uintptr_t root;
    if (!n || !lp || !lp->vma) return 0;
    root = vmm_active_root();
    for (uint64_t p = addr & ~(L_PAGE - 1); p < addr + n; p += L_PAGE) {
        if (pte_allows(vmm_query_pte_raw_in(root, p), write ? PROT_WRITE_L : PROT_READ_L)) continue;
        if (p < USER_APP_BASE && p >= USER_ELF_BASE && !vma_find(lp, p)) continue;    /* a native-loaded image */
        int r = lx_touch(lp, p, write ? PROT_WRITE_L : PROT_READ_L | PROT_EXEC_L);
        if (r) return r;
    }
    return 0;
}

/* A page fault of the running Linux program at `addr` (vmm.c), interrupts on.
 * 1: the page is there, the instruction runs again. */
int linux_page_fault(uint64_t addr, uint64_t err, uint64_t rip)
{
    struct linux_proc *lp = linux_proc_current();
    uint32_t access = err & 2 ? PROT_WRITE_L : (err & 16 ? PROT_EXEC_L : PROT_READ_L);
    int r;
    if (!lp || !lp->vma || addr >= L_USER_TOP) return 0;
    r = lx_touch(lp, addr, access);
    if (r == 0) return 1;
    klog(LOG_WARN, "linux", "PID %u : acc\xc3\xa8s refus\xc3\xa9 en 0x%x (%s), instruction 0x%x%s",
         (uint64_t)task_current()->pid, addr, access == PROT_WRITE_L ? "\xc3\xa9" "criture" :
         access == PROT_EXEC_L ? "ex\xc3\xa9" "cution" : "lecture", rip,
         r == -L_ENOMEM ? ", plus de m\xc3\xa9moire" : "");
    return 0;
}

/* ---- the calls ------------------------------------------------------------ */

int lx_map_at(struct linux_proc *lp, uint64_t start, uint64_t end, uint32_t prot, struct lx_file *file,
              uint64_t off, uint64_t fend)
{
    struct lx_vma v = { start, end, off, fend, file, prot, 0 };
    int r;
    if (start >= end) return 0;
    mutex_lock(&lp->mm_lock);
    r = vma_clear(lp, start, end);
    if (!r) r = vma_put(lp, &v);
    mutex_unlock(&lp->mm_lock);
    return r;
}

/* The main stack: down to 8 MiB below the top task_exec made, whose pages stay. */
int lx_map_stack(struct linux_proc *lp)
{
    struct lx_vma v = { LINUX_STACK_LOW, USER_ELF_END, 0, 0, NULL, PROT_READ_L | PROT_WRITE_L, 0 };
    int r;
    mutex_lock(&lp->mm_lock);
    r = vma_put(lp, &v);
    mutex_unlock(&lp->mm_lock);
    return r;
}

int64_t lx_mmap(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                int64_t fd, uint64_t off)
{
    struct lx_vma v;
    struct lx_file *file = NULL;
    int64_t r;

    if (!lp || !lp->vma) return -L_ENOMEM;
    if (!len || (off & (L_PAGE - 1)) || len > L_USER_TOP) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!(flags & MAP_ANONYMOUS_L)) {
        struct linux_fd *f = fd < 0 ? NULL : lx_fd(lp, (uint64_t)fd);
        if (!f) return -L_EBADF;
        if (f->kind != LFD_FILE && f->kind != LFD_MEMFD) return -L_ENODEV;
        file = f->file;
    }
    mutex_lock(&lp->mm_lock);
    addr &= flags & (MAP_FIXED_L | MAP_FIXED_NOREPLACE_L) ? ~0ull : ~(L_PAGE - 1);
    if (flags & (MAP_FIXED_L | MAP_FIXED_NOREPLACE_L)) {
        r = -L_EINVAL;
        if (addr & (L_PAGE - 1)) goto out;
        r = -L_ENOMEM;
        if (!range_ok(addr, len)) goto out;
        if ((flags & MAP_FIXED_NOREPLACE_L) && !range_free(lp, addr, len)) { r = -L_EEXIST; goto out; }
        if (vma_clear(lp, addr, addr + len)) goto out;
    } else if (!addr || !range_ok(addr, len) || !range_free(lp, addr, len)) {
        r = -L_ENOMEM;
        if (!(addr = find_room(lp, len))) goto out;
    }
    v = (struct lx_vma){ addr, addr + len, off, 0, file, (uint32_t)prot & 7, (flags & MAP_SHARED_L) && file };
    if (file && !file->memfd) v.fend = file->node->size > off ? addr + (file->node->size - off) : addr;
    r = vma_put(lp, &v);
    if (!r) r = (int64_t)addr;
out:
    mutex_unlock(&lp->mm_lock);
    return r;
}

int64_t lx_munmap(struct linux_proc *lp, uint64_t addr, uint64_t len)
{
    int r;
    if (!lp || (addr & (L_PAGE - 1)) || !len) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!range_ok(addr, len)) return 0;               /* nothing of the program's there */
    mutex_lock(&lp->mm_lock);
    r = vma_clear(lp, addr, addr + len);
    mutex_unlock(&lp->mm_lock);
    return r;
}

int64_t lx_mprotect(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot)
{
    uintptr_t root = vmm_active_root();
    uint64_t end, p;
    uint32_t i, first;
    int64_t r = 0;

    if (!lp || (addr & (L_PAGE - 1))) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!len) return 0;
    if (!range_ok(addr, len)) return 0;               /* FarfaOS's windows keep their rights */
    end = addr + len;
    mutex_lock(&lp->mm_lock);
    if (vma_cut(lp, addr) || vma_cut(lp, end)) { r = -L_ENOMEM; goto out; }
    first = i = vma_at(lp, addr);
    for (p = addr; i < lp->nvma && lp->vma[i].start < end; i++) {
        if (lp->vma[i].start > p) r = -L_ENOMEM;      /* a hole: Linux changes the rest, and says so */
        lp->vma[i].prot = (uint32_t)prot & 7;
        p = lp->vma[i].end;
    }
    if (p < end) r = -L_ENOMEM;
    vma_join(lp, first, i);
    for (p = addr; p < end;) {                        /* the pages that are there */
        uint64_t q = vmm_next_used_in(root, p, end), n;
        if (q >= end) break;
        n = end - q > (2ull << 20) ? (2ull << 20) : end - q;
        (void)vmm_protect_present_range(q, n, lx_vm_bits(prot & 7));
        p = q + n;
    }
out:
    mutex_unlock(&lp->mm_lock);
    return r;
}

int64_t lx_madvise(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t advice)
{
    if (!lp || (addr & (L_PAGE - 1))) return -L_EINVAL;
    len = (len + L_PAGE - 1) & ~(L_PAGE - 1);
    switch (advice) {
    case 4:                                           /* DONTNEED: zeros (or the file) again */
        if (!len || !range_ok(addr, len)) return 0;
        mutex_lock(&lp->mm_lock);
        drop_pages(addr, addr + len);
        mutex_unlock(&lp->mm_lock);
        return 0;
    case 0: case 1: case 2: case 3:                   /* NORMAL RANDOM SEQUENTIAL WILLNEED */
    case 8:                                           /* FREE: may be kept */
    case 10: case 11: case 14: case 15: case 16: case 17: case 18: case 19:
        return 0;
    default:
        return -L_EINVAL;
    }
}

int64_t lx_mremap(struct linux_proc *lp, uint64_t old, uint64_t olen, uint64_t nlen, uint64_t flags, uint64_t to)
{
    struct lx_vma v, *o;
    uintptr_t root = vmm_active_root();
    uint64_t base;
    int64_t r;

    if (!lp || (old & (L_PAGE - 1)) || !nlen) return -L_EINVAL;
    olen = (olen + L_PAGE - 1) & ~(L_PAGE - 1);
    nlen = (nlen + L_PAGE - 1) & ~(L_PAGE - 1);
    if (!olen || (flags & 4)) return -L_EINVAL;       /* no DONTUNMAP */
    if (nlen == olen && !(flags & 2)) return (int64_t)old;
    if (nlen < olen && !(flags & 2)) {
        r = lx_munmap(lp, old + nlen, olen - nlen);
        return r ? r : (int64_t)old;
    }
    mutex_lock(&lp->mm_lock);
    r = -L_EFAULT;
    if (vma_cut(lp, old) || vma_cut(lp, old + olen)) { r = -L_ENOMEM; goto out; }
    o = vma_find(lp, old);
    if (!o || o->end < old + olen) goto out;
    v = *o;
    if (!(flags & 2) && range_free(lp, old + olen, nlen - olen) && range_ok(old, nlen)) {
        v.start = old + olen;
        v.end = old + nlen;
        v.off += olen;
        r = vma_put(lp, &v);
        if (!r) r = (int64_t)old;
        goto out;
    }
    r = -L_ENOMEM;
    if (!(flags & 1)) goto out;
    if (flags & 2) {
        if ((to & (L_PAGE - 1)) || !range_ok(to, nlen) || vma_clear(lp, to, to + nlen)) goto out;
        base = to;
    } else if (!(base = find_room(lp, nlen))) {
        goto out;
    }
    if (v.fend) v.fend = v.fend - old + base;
    v.start = base;
    v.end = base + nlen;
    if (vma_put(lp, &v)) goto out;
    for (uint64_t p = old; !(v.file && v.file->memfd) && p < old + (olen < nlen ? olen : nlen); p += L_PAGE) {
        uint64_t pte = vmm_query_pte_raw_in(root, p);
        uintptr_t fr;
        if (!(pte & VMM_FLAG_PRESENT)) continue;
        if (!(fr = pmm_alloc_frame())) goto out;
        memcpy(mm_phys_to_hhdm(fr), mm_phys_to_hhdm(pte & 0x000FFFFFFFFFF000ull), L_PAGE);
        if (put_frame(root, base + (p - old), fr, lx_vm_bits(v.prot))) goto out;
    }
    (void)vma_clear(lp, old, old + olen);
    r = (int64_t)base;
out:
    mutex_unlock(&lp->mm_lock);
    return r;
}

/* ---- /proc/self/maps ------------------------------------------------------ */

static uint32_t hex(char *o, uint64_t v, int digits)
{
    uint32_t n = 0;
    int shift = 60;
    while (shift > 0 && !(v >> shift) && shift / 4 >= digits) shift -= 4;
    for (; shift >= 0; shift -= 4) o[n++] = "0123456789abcdef"[(v >> shift) & 15];
    return n;
}

uint32_t lx_maps_text(struct linux_proc *lp, char *out, uint32_t cap)
{
    uint32_t n = 0;
    mutex_lock(&lp->mm_lock);
    for (uint32_t i = 0; i < lp->nvma && n + 128 < cap; i++) {
        const struct lx_vma *v = &lp->vma[i];
        n += hex(out + n, v->start, 8);
        out[n++] = '-';
        n += hex(out + n, v->end, 8);
        out[n++] = ' ';
        out[n++] = v->prot & 1 ? 'r' : '-';
        out[n++] = v->prot & 2 ? 'w' : '-';
        out[n++] = v->prot & 4 ? 'x' : '-';
        out[n++] = v->shared ? 's' : 'p';
        out[n++] = ' ';
        n += hex(out + n, v->file ? v->off : 0, 8);
        memcpy(out + n, " 00:00 0", 8);
        n += 8;
        if (v->start == LINUX_STACK_LOW) {
            memcpy(out + n, "                          [stack]", 33);
            n += 33;
        }
        out[n++] = '\n';
    }
    mutex_unlock(&lp->mm_lock);
    return n;
}
