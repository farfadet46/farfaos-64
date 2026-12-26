/* ============================================================================
 * linux_elf.c -- loading a Linux program built as PIE or with an interpreter
 *
 * The native loader (elf.c) takes programs linked at a fixed address in one of
 * FarfaOS's windows, which a static glibc program can be. A program from a
 * Linux distribution is PIE and names its interpreter (ld-linux-x86-64.so.2),
 * which maps the libraries itself: this file places the program at
 * LINUX_PIE_BASE and the interpreter, read from C:\Linux, at
 * LINUX_INTERP_BASE, as Linux does without address randomisation, and keeps
 * what the auxiliary vector must say for linux_exec_prepare and task_exec.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/elf.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "kernel/nt/zw.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"

#define ET_EXEC_T  2
#define ET_DYN_T   3
#define EM_X86_64_T 62
#define PT_PHDR_T  6
#define MAX_SEG    (1ull << 32)        /* 4 GiB: no program needs more */
#define INTERP_MAX (16u << 20)

/* ---- what the next prepare reads -------------------------------------- */

static spinlock_t s_img_lock = SPINLOCK_INIT;
static struct linux_image s_img[4];

static void image_keep(const struct linux_image *im)
{
    uint64_t f;
    int slot = 0;
    spin_lock_irqsave(&s_img_lock, &f);
    for (int i = 0; i < 4; i++) {
        if (s_img[i].root == im->root || !s_img[i].root) { slot = i; break; }
        slot = (slot + 1) % 4;
    }
    s_img[slot] = *im;
    spin_unlock_irqrestore(&s_img_lock, f);
}

int linux_image_take(uintptr_t root, struct linux_image *out)
{
    uint64_t f;
    int found = 0;
    spin_lock_irqsave(&s_img_lock, &f);
    for (int i = 0; i < 4; i++)
        if (s_img[i].root == root && root) {
            *out = s_img[i];
            s_img[i].root = 0;
            found = 1;
            break;
        }
    spin_unlock_irqrestore(&s_img_lock, f);
    return found;
}

/* ---- headers -------------------------------------------------------------- */

struct img_info {
    struct elf64_header h;
    uint64_t lo, hi;            /* page-aligned span of the PT_LOADs (file addresses) */
    uint64_t interp_off, interp_len;
    uint64_t phdr_vaddr;        /* where the program headers are, file address; 0 unknown */
};

static int read_info(const uint8_t *d, uint64_t size, struct img_info *ii)
{
    struct elf64_header *h = &ii->h;
    int loads = 0;

    memset(ii, 0, sizeof *ii);
    if (size < sizeof *h || d[0] != 0x7F || d[1] != 'E' || d[2] != 'L' || d[3] != 'F') return -1;
    memcpy(h, d, sizeof *h);
    if (h->e_ident[4] != 2 || h->e_ident[5] != 1 || h->e_machine != EM_X86_64_T) return -1;
    if (h->e_type != ET_EXEC_T && h->e_type != ET_DYN_T) return -1;
    if (h->e_phentsize < sizeof(struct elf64_phdr) || h->e_phnum == 0 || h->e_phnum > 64 ||
        h->e_phoff > size || (uint64_t)h->e_phnum * h->e_phentsize > size - h->e_phoff)
        return -1;
    ii->lo = ~0ull;
    for (uint16_t i = 0; i < h->e_phnum; i++) {
        struct elf64_phdr p;
        elf_phdr_read(d, h, i, &p);
        if (p.p_type == PT_INTERP) {
            if (p.p_offset > size || p.p_filesz > size - p.p_offset || p.p_filesz < 2 || p.p_filesz > 255)
                return -1;
            ii->interp_off = p.p_offset;
            ii->interp_len = p.p_filesz;
        }
        if (p.p_type == PT_PHDR_T) ii->phdr_vaddr = p.p_vaddr;
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        if (p.p_filesz > p.p_memsz || p.p_memsz > MAX_SEG || p.p_vaddr > L_USER_TOP ||
            p.p_offset > size || p.p_filesz > size - p.p_offset ||
            (p.p_vaddr & (L_PAGE - 1)) != (p.p_offset & (L_PAGE - 1)))
            return -1;
        if ((p.p_vaddr & ~(L_PAGE - 1)) < ii->lo) ii->lo = p.p_vaddr & ~(L_PAGE - 1);
        if (((p.p_vaddr + p.p_memsz + L_PAGE - 1) & ~(L_PAGE - 1)) > ii->hi)
            ii->hi = (p.p_vaddr + p.p_memsz + L_PAGE - 1) & ~(L_PAGE - 1);
        if (!ii->phdr_vaddr && h->e_phoff >= p.p_offset && h->e_phoff < p.p_offset + p.p_filesz)
            ii->phdr_vaddr = p.p_vaddr + (h->e_phoff - p.p_offset);
        loads++;
    }
    if (!loads || ii->hi - ii->lo > MAX_SEG) return -1;
    return 0;
}

int linux_elf_wants(const uint8_t *data, uint64_t size)
{
    struct img_info ii;
    if (!linux_elf_is_linux(data, size) || read_info(data, size, &ii) != 0) return 0;
    return ii.h.e_type == ET_DYN_T || ii.interp_len != 0;
}

int linux_elf_admit(const uint8_t *data, uint64_t size)
{
    struct img_info ii;
    if (read_info(data, size, &ii) != 0) return -1;
    if (ii.h.e_type == ET_EXEC_T && ii.lo < USER_APP_BASE) {
        klog(LOG_WARN, "linux", "programme Linux non PIE en 0x%x : recompilez-le en PIE", ii.lo);
        return -1;
    }
    return 0;
}

/* ---- mapping -------------------------------------------------------------- */

/* Map one image's PT_LOADs at bias, as mmap would (whole file pages, zero after
 * the file bytes), then give each segment its protection. */
static int map_image(uintptr_t root, const uint8_t *d, const struct img_info *ii, uint64_t bias)
{
    const struct elf64_header *h = &ii->h;

    for (uint16_t i = 0; i < h->e_phnum; i++) {
        struct elf64_phdr p;
        elf_phdr_read(d, h, i, &p);
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        uint64_t va = (p.p_vaddr & ~(L_PAGE - 1)) + bias;
        uint64_t end = ((p.p_vaddr + p.p_memsz + L_PAGE - 1) & ~(L_PAGE - 1)) + bias;
        for (uint64_t pg = va; pg < end; pg += L_PAGE) {
            if (vmm_query_pte_raw_in(root, pg) & VMM_FLAG_PRESENT) {
                (void)vmm_protect_present_range(pg, L_PAGE, VMM_USER_RW);   /* writable while filled */
                continue;
            }
            if (vmm_fill_user_pages(root, pg, pg + L_PAGE, VMM_USER_RW, NULL, NULL) != 0) return -1;
        }
        uint64_t head = p.p_vaddr & (L_PAGE - 1);
        uint64_t foff = p.p_offset - head, flen = p.p_filesz + head;
        if (lx_put_user(va, d + foff, flen) != 0) return -1;
        /* the rest of the last file page is zero (the page was zeroed, or a
         * previous segment's bytes it shares are replaced by this one's) */
        uint64_t tail_end = (p.p_vaddr + p.p_filesz + L_PAGE - 1) & ~(L_PAGE - 1);
        if (p.p_memsz > p.p_filesz && tail_end > p.p_vaddr + p.p_filesz) {
            static const uint8_t z[256];
            uint64_t at = p.p_vaddr + p.p_filesz + bias, n = tail_end + bias - at;
            while (n) {
                uint64_t k = n > sizeof z ? sizeof z : n;
                if (lx_put_user(at, z, k) != 0) return -1;
                at += k; n -= k;
            }
        }
    }
    for (uint16_t i = 0; i < h->e_phnum; i++) {
        struct elf64_phdr p;
        elf_phdr_read(d, h, i, &p);
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        uint64_t prot = (p.p_flags & PF_R ? 1 : 0) | (p.p_flags & PF_W ? 2 : 0) | (p.p_flags & PF_X ? 4 : 0);
        uint64_t va = (p.p_vaddr & ~(L_PAGE - 1)) + bias;
        uint64_t end = ((p.p_vaddr + p.p_memsz + L_PAGE - 1) & ~(L_PAGE - 1)) + bias;
        (void)vmm_protect_present_range(va, end - va, lx_vm_bits(prot ? prot : 1));
    }
    return 0;
}

/* The interpreter's file: its name under C:\Linux, read whole into frames. */
static uint8_t *read_interp(const char *lpath, uint64_t *size, uint64_t *pages)
{
    char p[LINUX_PATH_MAX];
    struct vfs_node *f;
    uint8_t *buf;
    uintptr_t phys;

    if (lx_path((struct linux_proc *)0, -100, lpath, p, sizeof p) != 0) return NULL;
    f = vfs_open(p, VFS_O_READ);
    if (!f) {
        klog(LOG_WARN, "linux", "interpr\xc3\xa8te %s introuvable (%s)", lpath, p);
        return NULL;
    }
    *size = f->size;
    if (!*size || *size > INTERP_MAX) { vfs_close(f); return NULL; }
    *pages = (*size + L_PAGE - 1) / L_PAGE;
    phys = pmm_alloc_contiguous(*pages);
    if (!phys) { vfs_close(f); return NULL; }
    buf = (uint8_t *)mm_phys_to_hhdm(phys);
    if (vfs_read(f, 0, (uint32_t)*size, buf) != (int)*size) {
        vfs_close(f);
        pmm_free_contiguous(phys, *pages);
        return NULL;
    }
    vfs_close(f);
    return buf;
}

/* The main stack takes the whole image window (1 MiB), its guard at the
 * bottom: the window holds no image here, and 16 KiB is short for ld.so and
 * the programs it starts. */
static void grow_stack(uintptr_t root)
{
    vmm_unmap_user_range(root, USER_IMAGE_END, 1);                       /* the old guard */
    (void)vmm_fill_user_pages(root, USER_IMAGE_END, USER_MAIN_STACK_BASE, VMM_USER_RW | VMM_FLAG_NX, NULL, NULL);
    vmm_unmap_user_range(root, USER_ELF_BASE, 1);                        /* the new one */
}

uint64_t linux_elf_load(const uint8_t *data, uint64_t size)
{
    uintptr_t root = vmm_active_root();
    struct img_info ii, ji;
    struct linux_image im;
    uint64_t bias, entry;

    if (read_info(data, size, &ii) != 0) return 0;
    bias = ii.h.e_type == ET_DYN_T ? LINUX_PIE_BASE - ii.lo : 0;
    if (ii.h.e_type == ET_EXEC_T && ii.lo < USER_APP_BASE) return 0;
    if (map_image(root, data, &ii, bias) != 0) {
        klog(LOG_ERROR, "linux", "pas de m\xc3\xa9moire pour le programme");
        return 0;
    }
    memset(&im, 0, sizeof im);
    im.root = root;
    im.phdr = ii.phdr_vaddr ? ii.phdr_vaddr + bias : 0;
    im.phnum = ii.h.e_phnum;
    im.phent = ii.h.e_phentsize;
    im.entry = ii.h.e_entry + bias;
    im.brk = ii.hi + bias;
    entry = im.entry;

    if (ii.interp_len) {
        char name[256];
        uint64_t isize = 0, ipages = 0;
        uint8_t *ibuf;
        memcpy(name, data + ii.interp_off, ii.interp_len);
        name[ii.interp_len] = 0;
        name[255] = 0;
        ibuf = read_interp(name, &isize, &ipages);
        if (!ibuf) return 0;
        if (read_info(ibuf, isize, &ji) != 0 || ji.h.e_type != ET_DYN_T ||
            map_image(root, ibuf, &ji, LINUX_INTERP_BASE - ji.lo) != 0) {
            klog(LOG_ERROR, "linux", "interpr\xc3\xa8te %s refus\xc3\xa9", name);
            pmm_free_contiguous(mm_hhdm_to_phys(ibuf), ipages);
            return 0;
        }
        im.base = LINUX_INTERP_BASE - ji.lo;
        entry = ji.h.e_entry + im.base;
        pmm_free_contiguous(mm_hhdm_to_phys(ibuf), ipages);
        klog(LOG_INFO, "linux", "programme en 0x%x, %s en 0x%x", bias + ii.lo, name, im.base);
    }
    grow_stack(root);
    image_keep(&im);
    return entry;
}
