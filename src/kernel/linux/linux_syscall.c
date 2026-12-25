/* ============================================================================
 * linux_syscall.c -- system calls of Linux programs (linux.h)
 *
 * The first set: what a static glibc program needs to start, print and end.
 * Each call answers as Linux would, with -errno for what is refused; a number
 * not handled here answers -ENOSYS and is logged once.
 * ============================================================================ */

#include "kernel/linux/linux.h"
#include "desktop/terminal.h"
#include "kernel/csprng.h"
#include "kernel/drivers/serial.h"
#include "kernel/elf.h"
#include "kernel/klog.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/vmm.h"
#include "kernel/msr.h"
#include "kernel/nt/zw.h"
#include "kernel/sched/event.h"
#include "kernel/sched/task.h"
#include "kernel/time.h"
#include "kernel/timer.h"

uint8_t g_linux_abi_active;

#define L_EPERM    1
#define L_ENOENT   2
#define L_EBADF    9
#define L_EAGAIN  11
#define L_ENOMEM  12
#define L_EFAULT  14
#define L_EINVAL  22
#define L_ENOTTY  25
#define L_ESPIPE  29
#define L_ERANGE  34
#define L_ENOSYS  38
#define L_ENODEV  19

#define PAGE      4096ull
#define USER_TOP  (1ull << 47)

/* ---- Which programs ------------------------------------------------------ */

#define ELFOSABI_GNU    3
#define PT_NOTE_TYPE    4
#define NT_GNU_ABI_TAG  1

static int note_is_gnu_abi(const uint8_t *data, uint64_t size, uint64_t off, uint64_t len)
{
    uint64_t end;

    if (off > size || len > size - off) return 0;
    end = off + len;
    while (off + 12 <= end) {
        uint32_t namesz, descsz, type;
        __builtin_memcpy(&namesz, data + off, 4);
        __builtin_memcpy(&descsz, data + off + 4, 4);
        __builtin_memcpy(&type, data + off + 8, 4);
        off += 12;
        if (namesz > end - off) return 0;
        if (namesz == 4 && type == NT_GNU_ABI_TAG && __builtin_memcmp(data + off, "GNU", 4) == 0)
            return 1;
        off += (namesz + 3u) & ~3u;
        if (descsz > end - off) return 0;
        off += (descsz + 3u) & ~3u;
    }
    return 0;
}

int linux_elf_is_linux(const uint8_t *data, uint64_t size)
{
    struct elf64_header h;
    uint16_t i;

    if (!data || size < sizeof h || data[0] != 0x7F || data[1] != 'E' || data[2] != 'L' || data[3] != 'F')
        return 0;
    __builtin_memcpy(&h, data, sizeof h);
    if (h.e_ident[7] == ELFOSABI_GNU) return 1;
    if (h.e_phentsize < sizeof(struct elf64_phdr) || h.e_phoff > size ||
        (uint64_t)h.e_phnum * h.e_phentsize > size - h.e_phoff)
        return 0;
    for (i = 0; i < h.e_phnum; i++) {
        struct elf64_phdr p;
        elf_phdr_read(data, &h, i, &p);
        if (p.p_type == PT_INTERP) return 1;
        if (p.p_type == PT_NOTE_TYPE && note_is_gnu_abi(data, size, p.p_offset, p.p_filesz)) return 1;
    }
    return 0;
}

void linux_exec_prepare(struct task *t, struct thread *thr0, const uint8_t *data, uint64_t size)
{
    struct elf64_header h;
    uint64_t top = 0;
    uint16_t i;

    t->linux_abi = 0;
    t->linux_brk_start = t->linux_brk = 0;
    if (thr0) thr0->fs_base = 0;
    if (!linux_elf_is_linux(data, size)) return;

    __builtin_memcpy(&h, data, sizeof h);
    for (i = 0; i < h.e_phnum; i++) {
        struct elf64_phdr p;
        elf_phdr_read(data, &h, i, &p);
        if (p.p_type == PT_LOAD && p.p_vaddr + p.p_memsz > top) top = p.p_vaddr + p.p_memsz;
    }
    t->linux_abi = 1;
    t->linux_brk_start = t->linux_brk = (top + PAGE - 1) & ~(PAGE - 1);
    klog(LOG_INFO, "linux", "programme Linux : PID %u, fin de l'image 0x%x", (uint64_t)t->pid, top);
}

void linux_abi_switch(struct task *pt, struct thread *pthr, struct task *nt, struct thread *nthr)
{
    int on = nt && nthr && nt->linux_abi && nt->pid != 0;

    if (pt && pthr && pt->linux_abi && !__atomic_load_n(&pt->exec_pending, __ATOMIC_ACQUIRE))
        pthr->fs_base = msr_read(MSR_IA32_FS_BASE);
    if (on)
        msr_write(MSR_IA32_FS_BASE, nthr->fs_base);
    else if (g_linux_abi_active)
        msr_write(MSR_IA32_FS_BASE, 0);
    g_linux_abi_active = (uint8_t)on;
}

/* ---- Helpers ------------------------------------------------------------- */

static int put_user(uint64_t dst, const void *src, uint64_t n)
{
    if (!dst || dst >= USER_TOP || n > USER_TOP - dst) return -L_EFAULT;
    return try_copy_to_user((void *)(uintptr_t)dst, src, n) == 0 ? 0 : -L_EFAULT;
}

static int get_user(void *dst, uint64_t src, uint64_t n)
{
    if (!src || src >= USER_TOP || n > USER_TOP - src) return -L_EFAULT;
    return try_copy_from_user(dst, (const void *)(uintptr_t)src, n) == 0 ? 0 : -L_EFAULT;
}

static void console_out(const char *s, uint64_t n)
{
    int term = terminal_is_open();
    for (uint64_t i = 0; i < n; i++) {
        if (term) terminal_putchar(s[i]);
        serial_putchar(s[i]);
    }
}

static int64_t do_write(uint64_t fd, uint64_t buf, uint64_t len)
{
    char k[256];
    uint64_t done = 0;

    if (fd != 1 && fd != 2) return -L_EBADF;
    while (done < len) {
        uint64_t n = len - done > sizeof k ? sizeof k : len - done;
        if (get_user(k, buf + done, n) != 0) return done ? (int64_t)done : -L_EFAULT;
        console_out(k, n);
        done += n;
    }
    return (int64_t)done;
}

static int64_t do_writev(uint64_t fd, uint64_t iov, uint64_t cnt)
{
    int64_t total = 0;

    if (cnt > 1024) return -L_EINVAL;
    for (uint64_t i = 0; i < cnt; i++) {
        uint64_t v[2];
        int64_t r;
        if (get_user(v, iov + i * 16, 16) != 0) return total ? total : -L_EFAULT;
        r = do_write(fd, v[0], v[1]);
        if (r < 0) return total ? total : r;
        total += r;
    }
    return total;
}

static int map_pages(uint64_t from, uint64_t to)
{
    uintptr_t root = vmm_active_root();
    for (uint64_t p = from; p < to; p += PAGE) {
        if (vmm_query_pte_raw_in(root, p) & VMM_FLAG_PRESENT) continue;
        if (vmm_fill_user_pages(root, p, p + PAGE, VMM_USER_RW, NULL, NULL) != 0) return -1;
    }
    return 0;
}

static int64_t do_brk(struct task *t, uint64_t want)
{
    uint64_t limit = t->linux_brk_start < USER_APP_BASE ? USER_IMAGE_END : USER_APP_END;
    uint64_t old_end = (t->linux_brk + PAGE - 1) & ~(PAGE - 1);
    uint64_t new_end;

    if (want < t->linux_brk_start || want > limit) return (int64_t)t->linux_brk;
    new_end = (want + PAGE - 1) & ~(PAGE - 1);
    if (new_end > old_end && map_pages(old_end, new_end) != 0) return (int64_t)t->linux_brk;
    t->linux_brk = want;
    return (int64_t)want;
}

static uint64_t vm_prot(uint64_t prot)
{
    uint64_t b = VMM_FLAG_PRESENT;
    if (prot & 2) b |= VMM_FLAG_WRITABLE;
    if (!(prot & 4)) b |= VMM_FLAG_NX;
    return b;
}

#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define MAP_FIXED_NOREPLACE 0x100000

static int64_t do_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd)
{
    uintptr_t base = 0;
    uint64_t pages;
    int r;

    (void)fd;
    if (!len) return -L_EINVAL;
    if (!(flags & MAP_ANONYMOUS)) return -L_ENODEV;   /* files come later */
    pages = (len + PAGE - 1) / PAGE;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (addr & (PAGE - 1)) return -L_EINVAL;
        base = (uintptr_t)addr;
    }
    r = user_vm_reserve(vmm_active_root(), &base, pages, prot != 0, vm_prot(prot ? prot : 1), 0);
    if (r != 0) return -L_ENOMEM;
    return (int64_t)base;
}

static int64_t do_munmap(uint64_t addr, uint64_t len)
{
    uint64_t pages = (len + PAGE - 1) / PAGE;
    if (addr & (PAGE - 1)) return -L_EINVAL;
    if (addr < USER_VM_BASE || addr >= USER_VM_LIMIT) return 0;
    (void)user_vm_release(vmm_active_root(), (uintptr_t)addr, &pages);
    return 0;
}

static int64_t do_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
    uint64_t pages = (len + PAGE - 1) / PAGE, old;
    uintptr_t root = vmm_active_root();

    if (addr & (PAGE - 1)) return -L_EINVAL;
    if (addr < USER_VM_BASE || addr >= USER_VM_LIMIT || !pages) return 0;   /* the image: kept as loaded */
    if (prot == 0) return 0;
    if (user_vm_protect(root, (uintptr_t)addr, pages, vm_prot(prot), &old) != 0 &&
        user_vm_commit(root, (uintptr_t)addr, pages, vm_prot(prot)) != 0)
        return -L_ENOMEM;
    return 0;
}

static void set_field(char *f, const char *s)
{
    int i = 0;
    for (; s[i] && i < 64; i++) f[i] = s[i];
    f[i] = 0;
}

static int64_t do_uname(uint64_t buf)
{
    char u[6][65];
    __builtin_memset(u, 0, sizeof u);
    set_field(u[0], "Linux");
    set_field(u[1], "farfaos");
    set_field(u[2], "6.1.0-farfaos");
    set_field(u[3], "#1 FarfaOS 64");
    set_field(u[4], "x86_64");
    set_field(u[5], "(none)");
    return put_user(buf, u, sizeof u);
}

static int64_t do_fstat(uint64_t fd, uint64_t buf)
{
    uint8_t st[144];
    uint32_t mode = 0020000u | 0620u;                       /* a terminal */
    uint64_t blk = 1024;

    if (fd > 2) return -L_EBADF;
    __builtin_memset(st, 0, sizeof st);
    __builtin_memcpy(st + 24, &mode, 4);
    __builtin_memcpy(st + 56, &blk, 8);
    return put_user(buf, st, sizeof st);
}

static int64_t do_clock(uint64_t clk, uint64_t ts)
{
    uint64_t ns = uptime_ns(), v[2];
    if (clk == 0 || clk == 5 || clk == 8 || clk == 11) {          /* REALTIME and its kin */
        v[0] = (uint64_t)time_now();
        v[1] = ns % NSEC_PER_SEC;
    } else {
        v[0] = ns / NSEC_PER_SEC;
        v[1] = ns % NSEC_PER_SEC;
    }
    return ts ? put_user(ts, v, 16) : 0;
}

static int64_t do_sleep(uint64_t req)
{
    static event_t s_never = EVENT_INIT("linux_sleep", EVENT_AUTO_RESET, 0);
    uint64_t v[2], ms;

    if (get_user(v, req, 16) != 0) return -L_EFAULT;
    if (v[1] >= NSEC_PER_SEC) return -L_EINVAL;
    ms = v[0] * 1000u + (v[1] + 999999u) / 1000000u;
    if (ms > 0x7FFFFFFFu) ms = 0x7FFFFFFFu;
    if (ms) (void)event_wait_timeout(&s_never, (uint32_t)ms);
    return 0;
}

static int64_t do_rlimit(uint64_t res, uint64_t old)
{
    uint64_t v[2] = { ~0ull, ~0ull };
    if (res == 3) v[0] = 8ull << 20;                     /* RLIMIT_STACK */
    if (res == 7) { v[0] = 1024; v[1] = 4096; }         /* RLIMIT_NOFILE */
    return old ? put_user(old, v, 16) : 0;
}

static int64_t do_random(uint64_t buf, uint64_t len)
{
    uint8_t k[256];
    uint64_t done = 0;
    if (len > 1u << 20) len = 1u << 20;
    while (done < len) {
        uint64_t n = len - done > sizeof k ? sizeof k : len - done;
        csprng_fill(k, n);
        if (put_user(buf + done, k, n) != 0) return done ? (int64_t)done : -L_EFAULT;
        done += n;
    }
    return (int64_t)done;
}

static int64_t do_zero(uint64_t dst, uint64_t n)
{
    uint8_t z[64];
    __builtin_memset(z, 0, sizeof z);
    return dst ? put_user(dst, z, n > sizeof z ? sizeof z : n) : 0;
}

static int64_t do_ioctl(uint64_t fd, uint64_t req, uint64_t arg)
{
    if (fd > 2) return -L_EBADF;
    if (req == 0x5401) return do_zero(arg, 36);               /* TCGETS: a terminal */
    if (req == 0x5413) {                                      /* TIOCGWINSZ */
        uint16_t ws[4] = { 25, 80, 0, 0 };
        return put_user(arg, ws, sizeof ws);
    }
    return -L_ENOTTY;
}

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

static int64_t do_arch_prctl(uint64_t code, uint64_t addr)
{
    struct thread *thr = thread_current();
    if (code == ARCH_SET_FS) {
        if (addr >= USER_TOP) return -L_EPERM;
        thr->fs_base = addr;
        msr_write(MSR_IA32_FS_BASE, addr);
        return 0;
    }
    if (code == ARCH_GET_FS) return put_user(addr, &thr->fs_base, 8);
    return -L_EINVAL;                                          /* GS is the kernel's */
}

static void unknown(uint64_t nr)
{
    static uint32_t s_told;
    if (s_told++ < 32)
        klog(LOG_WARN, "linux", "appel %u non pris en charge (PID %u)", nr, (uint64_t)task_current()->pid);
}

/* ---- The call ------------------------------------------------------------ */

int64_t linux_syscall(struct linux_regs *r)
{
    struct task *t = task_current();
    uint64_t a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8;

    (void)e;
    switch (r->rax) {
    case 0:   return a <= 2 ? 0 : -L_EBADF;                   /* read: end of input for now */
    case 1:   return do_write(a, b, c);
    case 2:   return -L_ENOENT;                                  /* open */
    case 3:   return a <= 2 ? 0 : -L_EBADF;                      /* close */
    case 4: case 6: return -L_ENOENT;                            /* stat, lstat */
    case 5:   return do_fstat(a, b);
    case 8:   return -L_ESPIPE;                                  /* lseek */
    case 9:   return do_mmap(a, b, c, d, e);
    case 10:  return do_mprotect(a, b, c);
    case 11:  return do_munmap(a, b);
    case 12:  return do_brk(t, a);
    case 13:  return do_zero(d ? c : 0, 32);                     /* rt_sigaction: old action, none */
    case 14:  return do_zero(c, 8);                              /* rt_sigprocmask */
    case 16:  return do_ioctl(a, b, c);
    case 20:  return do_writev(a, b, c);
    case 21:  return -L_ENOENT;                                  /* access */
    case 24:  return 0;                                          /* sched_yield */
    case 25:  return -L_ENOMEM;                                  /* mremap */
    case 28:  return 0;                                          /* madvise */
    case 35:  return do_sleep(a);
    case 39: case 186: return (int64_t)t->pid;                  /* getpid, gettid */
    case 110: return 1;                                          /* getppid */
    case 60: case 231:                                           /* exit, exit_group */
        task_exit((int32_t)(a & 0xFF));
        return 0;
    case 62: case 200: case 234:                                 /* kill, tkill, tgkill: to itself */
        task_exit(128 + (int32_t)(r->rax == 234 ? c : b));
        return 0;
    case 63:  return do_uname(a);
    case 72:  return 0;                                          /* fcntl */
    case 79:                                                     /* getcwd */
        if (b < 2) return -L_ERANGE;
        return put_user(a, "/", 2) ? -L_EFAULT : 2;
    case 89: case 267: return -L_ENOENT;                         /* readlink(at) */
    case 96: {                                                   /* gettimeofday */
        uint64_t ns = uptime_ns(), v[2] = { (uint64_t)time_now(), (ns % NSEC_PER_SEC) / 1000u };
        return a ? put_user(a, v, 16) : 0;
    }
    case 97:  return do_rlimit(a, b);                            /* getrlimit */
    case 102: case 104: case 107: case 108: return 0;            /* uid, gid: root */
    case 131: return do_zero(b, 24);                             /* sigaltstack */
    case 158: return do_arch_prctl(a, b);
    case 201: {                                                  /* time */
        uint64_t now = (uint64_t)time_now();
        if (a && put_user(a, &now, 8)) return -L_EFAULT;
        return (int64_t)now;
    }
    case 202: {                                                  /* futex: one thread, nobody to wait for */
        uint32_t op = (uint32_t)b & 0x7F;
        if (op == 1 || op == 10) return 0;                       /* WAKE, WAKE_BITSET */
        return -L_EAGAIN;
    }
    case 204: {                                                  /* sched_getaffinity */
        uint64_t m = 1;
        if (b < 8) return -L_EINVAL;
        return put_user(c, &m, 8) ? -L_EFAULT : 8;
    }
    case 218: return (int64_t)t->pid;                            /* set_tid_address */
    case 228: return do_clock(a, b);
    case 229: { uint64_t v[2] = { 0, 1 }; return b ? put_user(b, v, 16) : 0; }   /* clock_getres */
    case 230: return do_sleep(c);                                /* clock_nanosleep */
    case 257: return -L_ENOENT;                                  /* openat */
    case 262:                                                    /* newfstatat */
        if (d & 0x1000) return do_fstat(a, c);                   /* AT_EMPTY_PATH */
        return -L_ENOENT;
    case 269: case 439: return -L_ENOENT;                        /* faccessat(2) */
    case 273: return 0;                                          /* set_robust_list */
    case 302: return do_rlimit(b, d);                            /* prlimit64 */
    case 318: return do_random(a, b);                            /* getrandom */
    case 334: return -L_ENOSYS;                                  /* rseq: glibc does without */
    default:
        unknown(r->rax);
        return -L_ENOSYS;
    }
}
