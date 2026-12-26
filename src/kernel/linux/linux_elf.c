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
 * Nothing is read but the headers: the segments are ranges of the files, whose
 * pages come when touched (linux_mm.c), so a program can be hundreds of MiB.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/elf.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "kernel/sched/task.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"

#define ET_EXEC_T  2
#define ET_DYN_T   3
#define EM_X86_64_T 62
#define PT_PHDR_T  6
#define MAX_SEG    (1ull << 32)        /* 4 GiB: no program needs more */

/* ---- what the next prepare reads -------------------------------------- */

static spinlock_t s_img_lock = SPINLOCK_INIT;
static struct linux_image s_img[4];

static void image_keep(const struct linux_image *im)
{
    uint64_t f;
    int slot = 0;
    struct linux_proc *old;
    spin_lock_irqsave(&s_img_lock, &f);
    for (int i = 0; i < 4; i++) {
        if (s_img[i].root == im->root || !s_img[i].root) { slot = i; break; }
        slot = (slot + 1) % 4;
    }
    old = s_img[slot].root ? s_img[slot].lp : NULL;
    s_img[slot] = *im;
    spin_unlock_irqrestore(&s_img_lock, f);
    if (old) linux_proc_free(old);                    /* an exec that never got to its program */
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

/* d holds the first `have` bytes of a file of `size`. */
static int read_info(const uint8_t *d, uint64_t have, uint64_t size, struct img_info *ii)
{
    struct elf64_header *h = &ii->h;
    int loads = 0;

    memset(ii, 0, sizeof *ii);
    if (have < sizeof *h || d[0] != 0x7F || d[1] != 'E' || d[2] != 'L' || d[3] != 'F') return -1;
    memcpy(h, d, sizeof *h);
    if (h->e_ident[4] != 2 || h->e_ident[5] != 1 || h->e_machine != EM_X86_64_T) return -1;
    if (h->e_type != ET_EXEC_T && h->e_type != ET_DYN_T) return -1;
    if (h->e_phentsize < sizeof(struct elf64_phdr) || h->e_phnum == 0 || h->e_phnum > 64 ||
        h->e_phoff > have || (uint64_t)h->e_phnum * h->e_phentsize > have - h->e_phoff)
        return -1;
    ii->lo = ~0ull;
    for (uint16_t i = 0; i < h->e_phnum; i++) {
        struct elf64_phdr p;
        elf_phdr_read(d, h, i, &p);
        if (p.p_type == PT_INTERP) {
            if (p.p_offset > have || p.p_filesz > have - p.p_offset || p.p_filesz < 2 || p.p_filesz > 255)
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
    if (!linux_elf_is_linux(data, size) || read_info(data, size, ~0ull, &ii) != 0) return 0;
    return ii.h.e_type == ET_DYN_T || ii.interp_len != 0;
}

int linux_elf_admit(const uint8_t *data, uint64_t size)
{
    struct img_info ii;
    if (read_info(data, size, ~0ull, &ii) != 0) return -1;
    if (ii.h.e_type == ET_EXEC_T && ii.lo < USER_APP_BASE) {
        klog(LOG_WARN, "linux", "programme Linux non PIE en 0x%x : recompilez-le en PIE", ii.lo);
        return -1;
    }
    return 0;
}

/* ---- mapping -------------------------------------------------------------- */

/* One image's PT_LOADs at bias: the file's pages, then zeros. */
static int map_image(struct linux_proc *lp, const uint8_t *d, const struct img_info *ii, uint64_t bias,
                     struct lx_file *file)
{
    const struct elf64_header *h = &ii->h;

    for (uint16_t i = 0; i < h->e_phnum; i++) {
        struct elf64_phdr p;
        uint32_t prot;
        uint64_t va, fend, fpages, end;
        elf_phdr_read(d, h, i, &p);
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        prot = (p.p_flags & PF_R ? 1 : 0) | (p.p_flags & PF_W ? 2 : 0) | (p.p_flags & PF_X ? 4 : 0);
        va = (p.p_vaddr & ~(L_PAGE - 1)) + bias;
        fend = p.p_vaddr + p.p_filesz + bias;
        fpages = p.p_filesz ? (fend + L_PAGE - 1) & ~(L_PAGE - 1) : va;
        end = ((p.p_vaddr + p.p_memsz + L_PAGE - 1) & ~(L_PAGE - 1)) + bias;
        if (lx_map_at(lp, va, fpages, prot, file, p.p_offset & ~(L_PAGE - 1), fend) ||
            lx_map_at(lp, fpages, end, prot, NULL, 0, 0))
            return -1;
    }
    return 0;
}

#define HEAD_BYTES 4096u

uint64_t linux_elf_load(const uint8_t *data, uint64_t size)
{
    uintptr_t root = vmm_active_root();
    struct task *t = task_current();
    struct img_info ii, ji;
    struct linux_image im;
    struct lx_file *prog = NULL, *interp = NULL;
    uint64_t bias, entry = 0;
    uint8_t *head = NULL;

    if (!t->linux_exec_path || !(prog = lx_file_open(t->linux_exec_path, VFS_O_READ))) {
        klog(LOG_WARN, "linux", "programme introuvable : %s", t->linux_exec_path ? t->linux_exec_path : "?");
        return 0;
    }
    memset(&im, 0, sizeof im);
    if (read_info(data, size, prog->node->size, &ii) != 0) goto out;
    if (ii.h.e_type == ET_EXEC_T && ii.lo < USER_APP_BASE) goto out;
    bias = ii.h.e_type == ET_DYN_T ? LINUX_PIE_BASE - ii.lo : 0;
    if (!(im.lp = linux_proc_new()) || map_image(im.lp, data, &ii, bias, prog) != 0) {
        klog(LOG_ERROR, "linux", "pas de m\xc3\xa9moire pour le programme");
        goto out;
    }
    im.root = root;
    im.phdr = ii.phdr_vaddr ? ii.phdr_vaddr + bias : 0;
    im.phnum = ii.h.e_phnum;
    im.phent = ii.h.e_phentsize;
    im.entry = ii.h.e_entry + bias;
    im.brk = ii.hi + bias;
    entry = im.entry;

    if (ii.interp_len) {
        char name[256], p[LINUX_PATH_MAX];
        entry = 0;
        memcpy(name, data + ii.interp_off, ii.interp_len);
        name[ii.interp_len] = 0;
        if (lx_path((struct linux_proc *)0, -100, name, p, sizeof p) != 0 ||
            !(interp = lx_file_open(p, VFS_O_READ))) {
            klog(LOG_WARN, "linux", "interpr\xc3\xa8te %s introuvable (%s)", name, p);
            goto out;
        }
        head = (uint8_t *)kmalloc(HEAD_BYTES);
        if (!head || vfs_read(interp->node, 0, HEAD_BYTES, head) != (int)HEAD_BYTES ||
            read_info(head, HEAD_BYTES, interp->node->size, &ji) != 0 || ji.h.e_type != ET_DYN_T ||
            map_image(im.lp, head, &ji, LINUX_INTERP_BASE - ji.lo, interp) != 0) {
            klog(LOG_ERROR, "linux", "interpr\xc3\xa8te %s refus\xc3\xa9", name);
            goto out;
        }
        im.base = LINUX_INTERP_BASE - ji.lo;
        entry = ji.h.e_entry + im.base;
        klog(LOG_INFO, "linux", "programme en 0x%x, %s en 0x%x", bias + ii.lo, name, im.base);
    }
    vmm_unmap_user_range(root, USER_IMAGE_END, 1);     /* the 16 KiB stack's guard: it grows now */
    if (lx_map_stack(im.lp) != 0) { entry = 0; goto out; }
    image_keep(&im);
    im.lp = NULL;
out:
    kfree(head);
    if (im.lp) linux_proc_free(im.lp);
    if (interp) lx_file_put(interp);
    lx_file_put(prog);
    return entry;
}
