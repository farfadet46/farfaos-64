/* ============================================================================
 * linux_syscall.c -- system calls of Linux programs (linux.h)
 *
 * What a glibc program needs to start, with its libraries or without, to read
 * and write files, print and end: the files are linux_fs.c's, the memory
 * linux_mm.c's, the loading linux_elf.c's. Each call answers as Linux would,
 * with -errno for what is refused; a number not handled here answers -ENOSYS
 * and is logged.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/mm/heap.h"
#include "libc/string.h"
#include "desktop/terminal.h"
#include "kernel/cpu_security.h"
#include "kernel/csprng.h"
#include "kernel/drivers/serial.h"
#include "kernel/elf.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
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

#define PAGE      L_PAGE
#define USER_TOP  L_USER_TOP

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

static void exe_path(struct task *t, char *out, uint32_t cap)
{
    const char *a = t->linux_exec_path ? t->linux_exec_path :
                    t->argc > 0 && t->argv && t->argv[0] ? t->argv[0] : "";
    uint32_t o = 0, root = (uint32_t)strlen(LINUX_ROOT);
    out[0] = 0;
    if (!strncmp(a, "C:", 2) || !strncmp(a, "c:", 2)) {
        int under = 1;
        for (uint32_t i = 0; i < root; i++) {
            char x = a[i], y = LINUX_ROOT[i];
            if (x >= 'a' && x <= 'z') x = (char)(x - 32);
            if (y >= 'a' && y <= 'z') y = (char)(y - 32);
            if (x != y) { under = 0; break; }
        }
        if (under && (a[root] == '\\' || !a[root])) a += root;
        else a += 2;
    }
    if (a[0] != '\\' && a[0] != '/' && o + 1 < cap) out[o++] = '/';
    for (; *a && o + 1 < cap; a++) out[o++] = *a == '\\' ? '/' : *a;
    out[o] = 0;
}

void linux_task_free(struct task *t)
{
    struct linux_proc *lp = (struct linux_proc *)t->linux_proc;
    t->linux_proc = (void *)0;
    kfree(t->linux_exec_path);
    t->linux_exec_path = (char *)0;
    linux_proc_free(lp);
}

int linux_exec_name(struct task *t, const char *path)
{
    uint32_t n = (uint32_t)strlen(path) + 1;
    char *p = (char *)kmalloc(n);
    if (!p) return -1;
    memcpy(p, path, n);
    kfree(t->linux_exec_path);
    t->linux_exec_path = p;
    return 0;
}

/* argv, each string and its NUL: /proc/self/cmdline. */
static void keep_cmdline(struct task *t, struct linux_proc *lp)
{
    uint32_t n = 0;
    for (int i = 0; i < t->argc; i++) n += (uint32_t)strlen(t->argv[i]) + 1;
    if (!n || !(lp->cmdline = (char *)kmalloc(n))) return;
    for (int i = 0; i < t->argc; i++) {
        uint32_t l = (uint32_t)strlen(t->argv[i]) + 1;
        memcpy(lp->cmdline + lp->cmdline_len, t->argv[i], l);
        lp->cmdline_len += l;
    }
}

struct linux_proc *linux_proc_current(void)
{
    struct task *t = task_current();
    return t ? (struct linux_proc *)t->linux_proc : (struct linux_proc *)0;
}

void linux_exec_prepare(struct task *t, struct thread *thr0, const uint8_t *data, uint64_t size)
{
    struct elf64_header h;
    struct linux_image im;
    struct linux_proc *lp;
    uint64_t top = 0;
    uint16_t i;
    int have = linux_image_take(vmm_active_root(), &im);
    char *name = t->linux_exec_path;

    t->linux_exec_path = (char *)0;                      /* linux_task_free frees the old program's */
    linux_task_free(t);
    t->linux_exec_path = name;
    t->linux_abi = 0;
    t->linux_brk_start = t->linux_brk = 0;
    memset(&t->linux_img, 0, sizeof t->linux_img);
    if (thr0) thr0->fs_base = 0;
    if (!linux_elf_is_linux(data, size)) { linux_task_free(t); return; }

    lp = have ? im.lp : linux_proc_new();
    if (lp) {
        exe_path(t, lp->exe, sizeof lp->exe);
        keep_cmdline(t, lp);
        lx_host_attach(lp, t->pid);
        t->linux_proc = lp;
    }
    if (have) {
        top = im.brk;
        t->linux_img.phdr = im.phdr;
        t->linux_img.phnum = im.phnum;
        t->linux_img.phent = im.phent;
        t->linux_img.entry = im.entry;
        t->linux_img.base = im.base;
        t->linux_img.valid = 1;
    } else {
        __builtin_memcpy(&h, data, sizeof h);
        for (i = 0; i < h.e_phnum; i++) {
            struct elf64_phdr p;
            elf_phdr_read(data, &h, i, &p);
            if (p.p_type == PT_LOAD && p.p_vaddr + p.p_memsz > top) top = p.p_vaddr + p.p_memsz;
        }
    }
    t->linux_abi = 1;
    t->linux_brk_start = t->linux_brk = (top + PAGE - 1) & ~(PAGE - 1);
    klog(LOG_INFO, "linux", "programme Linux : PID %u, %s, fin de l'image 0x%x", (uint64_t)t->pid,
         lp ? lp->exe : "?", top);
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

/* The whole lower half is the program's (try_copy_*_user stop at 2 GiB, the
 * NT layer's limit): the same guarded copies, checked against 128 TiB. */
int lx_put_user(uint64_t dst, const void *src, uint64_t n)
{
    uint64_t left;
    if (!n) return 0;
    if (!dst || dst >= USER_TOP || n > USER_TOP - dst || lx_prefault(dst, n, 1)) return -L_EFAULT;
    KERNEL_ACCESS_USER_BEGIN();
    left = __uaccess_copy_to((void *)(uintptr_t)dst, src, n);
    KERNEL_ACCESS_USER_END();
    return left ? -L_EFAULT : 0;
}

int lx_get_user(void *dst, uint64_t src, uint64_t n)
{
    if (n && src && src < USER_TOP && n <= USER_TOP - src && lx_prefault(src, n, 0)) return -L_EFAULT;
    return lx_peek_user(dst, src, n);
}

int lx_peek_user(void *dst, uint64_t src, uint64_t n)
{
    uint64_t left;
    if (!n) return 0;
    if (!src || src >= USER_TOP || n > USER_TOP - src) return -L_EFAULT;
    KERNEL_ACCESS_USER_BEGIN();
    left = __uaccess_copy_from(dst, (const void *)(uintptr_t)src, n);
    KERNEL_ACCESS_USER_END();
    return left ? -L_EFAULT : 0;
}

int lx_get_str(char *dst, uint64_t src, uint32_t cap)
{
    for (uint32_t i = 0; i < cap; i++) {
        if (lx_get_user(&dst[i], src + i, 1)) return -L_EFAULT;
        if (!dst[i]) return 0;
    }
    dst[cap - 1] = 0;
    return -L_ENAMETOOLONG;
}

void lx_console_out(const char *s, uint64_t n)
{
    int term = terminal_is_open();
    for (uint64_t i = 0; i < n; i++) {
        if (term) terminal_putchar(s[i]);
        serial_putchar(s[i]);
    }
}

#define put_user lx_put_user
#define get_user lx_get_user

static int64_t do_rw_vec(struct linux_proc *lp, uint64_t fd, uint64_t iov, uint64_t cnt, int wr, int64_t at)
{
    int64_t total = 0;

    if (cnt > 1024) return -L_EINVAL;
    for (uint64_t i = 0; i < cnt; i++) {
        uint64_t v[2];
        int64_t r;
        if (get_user(v, iov + i * 16, 16) != 0) return total ? total : -L_EFAULT;
        if (!v[1]) continue;
        r = wr ? lx_write(lp, fd, v[0], v[1], at < 0 ? -1 : at + total) :
                 lx_read(lp, fd, v[0], v[1], at < 0 ? -1 : at + total);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint64_t)r < v[1]) break;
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
    uint64_t limit = t->linux_brk_start < USER_APP_BASE ? USER_IMAGE_END :
                     t->linux_brk_start < USER_APP_END ? USER_APP_END : t->linux_brk_start + (1ull << 30);
    uint64_t old_end = (t->linux_brk + PAGE - 1) & ~(PAGE - 1);
    uint64_t new_end;

    if (want < t->linux_brk_start || want > limit) return (int64_t)t->linux_brk;
    new_end = (want + PAGE - 1) & ~(PAGE - 1);
    if (t->linux_brk_start >= USER_APP_END) {             /* a PIE program: a range like the others */
        struct linux_proc *lp = (struct linux_proc *)t->linux_proc;
        if (!lp) return (int64_t)t->linux_brk;
        if (new_end > old_end && lx_map_at(lp, old_end, new_end, 3, NULL, 0, 0)) return (int64_t)t->linux_brk;
        if (new_end < old_end) (void)lx_munmap(lp, new_end, old_end - new_end);
        t->linux_brk = want;
        return (int64_t)want;
    }
    if (new_end > old_end && map_pages(old_end, new_end) != 0) return (int64_t)t->linux_brk;
    t->linux_brk = want;
    return (int64_t)want;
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

uint64_t lx_getpid(void) { return task_current()->pid; }

/* The date, moving as the uptime does: the clock chip counts whole seconds. */
uint64_t lx_realtime_ns(void)
{
    static uint64_t s_off;
    uint64_t up = uptime_ns(), date = (uint64_t)time_now() * NSEC_PER_SEC;
    uint64_t off = __atomic_load_n(&s_off, __ATOMIC_RELAXED);
    if (!off || off + up > date + 2 * NSEC_PER_SEC || off + up + 2 * NSEC_PER_SEC < date) {   /* set anew */
        off = date - up;
        __atomic_store_n(&s_off, off, __ATOMIC_RELAXED);
    }
    return off + up;
}

static int64_t do_clock(uint64_t clk, uint64_t ts)
{
    uint64_t ns = uptime_ns(), v[2];
    if (clk == 0 || clk == 5 || clk == 8 || clk == 11) ns = lx_realtime_ns();     /* REALTIME and its kin */
    v[0] = ns / NSEC_PER_SEC;
    v[1] = ns % NSEC_PER_SEC;
    return ts ? put_user(ts, v, 16) : 0;
}

void lx_sleep_ms(uint32_t ms)
{
    static event_t s_never = EVENT_INIT("linux_sleep", EVENT_AUTO_RESET, 0);
    if (ms) (void)event_wait_timeout(&s_never, ms);
}

/* abs: until that time on the clock `clk`. */
static int64_t do_sleep(uint64_t req, int abs, uint64_t clk)
{
    uint64_t v[2], ns;

    if (get_user(v, req, 16) != 0) return -L_EFAULT;
    if (v[1] >= NSEC_PER_SEC) return -L_EINVAL;
    ns = v[0] > 0xFFFFFFFFFull ? ~0ull >> 1 : v[0] * NSEC_PER_SEC + v[1];
    if (abs) {
        uint64_t now = clk == 0 ? lx_realtime_ns() : uptime_ns();
        ns = ns > now ? ns - now : 0;
    }
    ns = (ns + 999999u) / 1000000u;
    lx_sleep_ms(ns > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)ns);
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

static int64_t do_ioctl(struct linux_proc *lp, uint64_t fd, uint64_t req, uint64_t arg)
{
    struct linux_fd *f = lx_fd(lp, fd);
    if (!f) return -L_EBADF;
    if (req == 0x541B && (f->kind == LFD_INET || f->kind == LFD_PIPE || f->kind == LFD_SOCK)) {   /* FIONREAD */
        uint32_t n = f->kind == LFD_INET ? lx_inet_avail(f->obj) : lx_io_avail(f);
        return put_user(arg, &n, 4);
    }
    if (req == 0x5421) {                                      /* FIONBIO */
        int32_t on;
        if (get_user(&on, arg, 4)) return -L_EFAULT;
        f->flags = on ? f->flags | O_NONBLOCK_L : f->flags & ~(uint32_t)O_NONBLOCK_L;
        return 0;
    }
    if (!lx_fd_is_console(lp, fd)) return -L_ENOTTY;
    if (req == 0x5401) return do_zero(arg, 36);               /* TCGETS: a terminal */
    if (req == 0x5413) {                                      /* TIOCGWINSZ */
        uint16_t ws[4] = { 25, 80, 0, 0 };
        return put_user(arg, ws, sizeof ws);
    }
    return -L_ENOTTY;
}

static int64_t do_prctl(uint64_t op, uint64_t arg)
{
    switch (op) {
    case 16: {                                                /* PR_GET_NAME */
        char n[16];
        struct linux_proc *lp = linux_proc_current();
        const char *b = lp ? lp->exe : "";
        for (const char *p = b; *p; p++) if (*p == '/') b = p + 1;
        memset(n, 0, sizeof n);
        strlcpy(n, b, sizeof n);
        return put_user(arg, n, 16);
    }
    case 1: case 4: case 15: case 38: case 0x59616d61: return 0;   /* PDEATHSIG DUMPABLE NAME NO_NEW_PRIVS PTRACER */
    case 3: return 1;                                         /* GET_DUMPABLE */
    default: return -L_EINVAL;
    }
}

static int64_t do_sysinfo(uint64_t buf)
{
    uint64_t v[14];
    memset(v, 0, sizeof v);                                   /* struct sysinfo, 112 bytes */
    v[0] = uptime_ns() / NSEC_PER_SEC;
    v[4] = pmm_get_total_frames() * PAGE;
    v[5] = pmm_get_free_frames() * PAGE;
    v[10] = 50;                                               /* procs, a 16-bit field */
    v[13] = 1;                                                /* mem_unit */
    return put_user(buf, v, sizeof v) ? -L_EFAULT : 0;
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

#define AT_FDCWD_L (-100)
#define L_EOPNOTSUPP 95

static int64_t dispatch(struct linux_regs *r);

int64_t linux_syscall(struct linux_regs *r)
{
    struct linux_proc *lp = (struct linux_proc *)task_current()->linux_proc;
    r->rax = (uint64_t)dispatch(r);
    if (lp) lx_signal_deliver(lp, r);                    /* may send the program to a handler */
    return (int64_t)r->rax;
}

static int64_t dispatch(struct linux_regs *r)
{
    struct task *t = task_current();
    struct linux_proc *lp = (struct linux_proc *)t->linux_proc;
    uint64_t a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8, f = r->r9;

    switch (r->rax) {
    case 0:   return lx_read(lp, a, b, c, -1);
    case 1:   return lx_write(lp, a, b, c, -1);
    case 2:   return lx_openat(lp, AT_FDCWD_L, a, b);                  /* open */
    case 3:   return lx_close(lp, a);
    case 4:   return lx_fstatat(lp, AT_FDCWD_L, a, b, 0);              /* stat */
    case 5:   return lx_fstat(lp, a, b);
    case 6:   return lx_fstatat(lp, AT_FDCWD_L, a, b, 0);              /* lstat: no links here */
    case 8:   return lx_lseek(lp, a, (int64_t)b, c);
    case 9:   return lx_mmap(lp, a, b, c, d, (int64_t)e, f);
    case 10:  return lx_mprotect(lp, a, b, c);
    case 11:  return lx_munmap(lp, a, b);
    case 12:  return do_brk(t, a);
    case 7:   { int64_t ms = (int64_t)(int32_t)c; return lx_poll(lp, a, b, ms < 0 ? -1 : ms); }
    case 13:  return lx_sigaction(lp, a, b, c, d);
    case 14:  return lx_sigprocmask(lp, a, b, c, d);
    case 15:  return lx_sigreturn(lp, r);
    case 22:  return lx_pipe2(lp, a, 0);
    case 23: {                                                   /* select */
        int64_t ms, e2 = lx_time_ms(e, 1, &ms);
        return e2 ? e2 : lx_select(lp, a, b, c, d, ms);
    }
    case 34:  return lx_sigsuspend(lp, 0, 8);                    /* pause */
    case 53:  return lx_socketpair(lp, a, b, c, d);
    case 127: return lx_sigpending(lp, a, b);
    case 130: return lx_sigsuspend(lp, a, b);
    case 213: return lx_epoll_create(lp, 0);
    case 232: case 281: case 441: {                             /* epoll_wait, epoll_pwait(2) */
        int64_t ms = (int64_t)(int32_t)d;
        if (r->rax == 441) { int64_t e2 = lx_time_ms(d, 0, &ms); if (e2) return e2; }
        return lx_epoll_wait(lp, a, b, c, ms < 0 ? -1 : ms);
    }
    case 233: return lx_epoll_ctl(lp, a, b, c, d);
    case 270: {                                                  /* pselect6 */
        int64_t ms, e2 = lx_time_ms(e, 0, &ms);
        return e2 ? e2 : lx_select(lp, a, b, c, d, ms);
    }
    case 271: {                                                  /* ppoll */
        int64_t ms, e2 = lx_time_ms(c, 0, &ms);
        return e2 ? e2 : lx_poll(lp, a, b, ms);
    }
    case 284: return lx_eventfd2(lp, a, 0);
    case 290: return lx_eventfd2(lp, a, b);
    case 291: return lx_epoll_create(lp, a);
    case 293: return lx_pipe2(lp, a, b);
    case 16:  return do_ioctl(lp, a, b, c);
    case 17:  return lx_read(lp, a, b, c, (int64_t)d);                 /* pread64 */
    case 19:  return do_rw_vec(lp, a, b, c, 0, -1);                    /* readv */
    case 20:  return do_rw_vec(lp, a, b, c, 1, -1);                    /* writev */
    case 21:  return lx_access(lp, AT_FDCWD_L, a);
    case 18:  return lx_write(lp, a, b, c, (int64_t)d);                /* pwrite64 */
    case 24:  yield(); return 0;                                 /* sched_yield */
    case 25:  return lx_mremap(lp, a, b, c, d, e);
    case 28:  return lx_madvise(lp, a, b, c);
    case 41:  return lx_socket(lp, a, b, c);
    case 42:  return lx_connect(lp, a, b, c);
    case 44:  return lx_sendto(lp, a, b, c, d, e, f);
    case 45:  return lx_recvfrom(lp, a, b, c, d, e, f);
    case 46:  return lx_sendmsg(lp, a, b, c);
    case 47:  return lx_recvmsg(lp, a, b, c);
    case 48:  return lx_shutdown(lp, a, b);
    case 49:  return lx_bind(lp, a, b, c);
    case 51:  return lx_getname(lp, a, b, c, 0);
    case 52:  return lx_getname(lp, a, b, c, 1);
    case 54:  return lx_setsockopt(lp, a);
    case 55:  return lx_getsockopt(lp, a, b, c, d, e);
    case 299: return lx_mmsg(lp, a, b, c, d, 0);
    case 307: return lx_mmsg(lp, a, b, c, d, 1);
    case 74: case 75: case 306: return lx_fsync(lp, a);          /* fsync, fdatasync, syncfs */
    case 73:  return lx_fd(lp, a) ? 0 : -L_EBADF;                /* flock */
    case 76: {                                                   /* truncate */
        int64_t fd2 = lx_openat(lp, AT_FDCWD_L, a, 1), r2;
        if (fd2 < 0) return fd2;
        r2 = lx_ftruncate(lp, (uint64_t)fd2, b);
        (void)lx_close(lp, (uint64_t)fd2);
        return r2;
    }
    case 77:  return lx_ftruncate(lp, a, b);
    case 82:  return lx_renameat(lp, AT_FDCWD_L, a, AT_FDCWD_L, b);
    case 264: case 316: return lx_renameat(lp, (int64_t)a, b, (int64_t)c, d);
    case 83:  return lx_mkdirat(lp, AT_FDCWD_L, a);
    case 258: return lx_mkdirat(lp, (int64_t)a, b);
    case 84:  return lx_unlinkat(lp, AT_FDCWD_L, a, 0x200);      /* rmdir */
    case 87:  return lx_unlinkat(lp, AT_FDCWD_L, a, 0);
    case 263: return lx_unlinkat(lp, (int64_t)a, b, c);
    case 86: case 88: case 265: case 266: return -L_EPERM;       /* no links */
    case 90: case 92: case 94: return lx_access(lp, AT_FDCWD_L, a);   /* chmod, chown: no rights here */
    case 91: case 93: return lx_fd(lp, a) ? 0 : -L_EBADF;        /* fchmod, fchown */
    case 95:  return 0x12;                                       /* umask */
    case 98:  return do_zero(b, 64) ? -L_EFAULT : 0;             /* getrusage */
    case 99:  return do_sysinfo(a);
    case 137: { int64_t r2 = lx_access(lp, AT_FDCWD_L, a); return r2 ? r2 : lx_statfs(b); }
    case 138: return lx_fd(lp, a) ? lx_statfs(b) : -L_EBADF;
    case 132: case 235: case 280: return 0;                      /* utime, utimes, utimensat: the dates stay */
    case 140: return 20;                                         /* getpriority: nice 0 */
    case 141: case 142: case 144: case 203: return 0;            /* priority, scheduler, affinity: FarfaOS's */
    case 143: { int32_t z = 0; return put_user(b, &z, 4) ? -L_EFAULT : 0; }   /* sched_getparam */
    case 145: return 0;                                          /* sched_getscheduler: SCHED_OTHER */
    case 146: case 147: return 0;
    case 111: case 112: case 121: case 124: return (int64_t)t->pid;   /* process group, session */
    case 115: return 0;                                          /* getgroups: none */
    case 118: case 120: {                                        /* getresuid, getresgid */
        uint32_t z = 0;
        return put_user(a, &z, 4) || put_user(b, &z, 4) || put_user(c, &z, 4) ? -L_EFAULT : 0;
    }
    case 157: return do_prctl(a, b);
    case 187: return 0;                                          /* readahead */
    case 221: return 0;                                          /* fadvise64 */
    case 285: return -L_EOPNOTSUPP;                              /* fallocate: glibc writes instead */
    case 296: return do_rw_vec(lp, a, b, c, 1, (int64_t)d);           /* pwritev */
    case 309: {                                                  /* getcpu */
        uint32_t z = 0;
        if (a) (void)put_user(a, &z, 4);
        if (b) (void)put_user(b, &z, 4);
        return 0;
    }
    case 319: return lx_memfd_create(lp, b);
    case 253: case 254: case 255: case 294: return -L_ENOSYS;    /* inotify: files are not watched */
    case 324: return -L_ENOSYS;                                  /* membarrier */
    case 283: case 286: case 287: return -L_ENOSYS;              /* timerfd */
    case 317: return -L_EINVAL;                                  /* seccomp */
    case 444: case 445: case 446: return -L_ENOSYS;              /* landlock */
    case 57: case 58: case 59: return -L_ENOSYS;                 /* fork, vfork, execve: one process */
    case 32:  return lx_dup(lp, a, 0, 0);
    case 33:  return lx_dup(lp, a, (int64_t)b, 1);                     /* dup2 */
    case 35:  return do_sleep(a, 0, 1);
    case 39:  return (int64_t)t->pid;                            /* getpid */
    case 186: return lx_gettid();
    case 56:  return lx_clone(r);
    case 435: return -L_ENOSYS;                                  /* clone3: glibc falls back on clone */
    case 110: return 1;                                          /* getppid */
    case 60:  lx_exit_thread(lp, (int32_t)(a & 0xFF)); return 0;     /* exit: this thread */
    case 231: task_exit((int32_t)(a & 0xFF)); return 0;           /* exit_group */
    case 62:  return lx_kill(lp, (int64_t)(int32_t)a, b);
    case 200: return lx_tgkill(lp, (int64_t)t->pid, (int64_t)(int32_t)a, b);   /* tkill */
    case 234: return lx_tgkill(lp, (int64_t)(int32_t)a, (int64_t)(int32_t)b, c);
    case 63:  return do_uname(a);
    case 72:  return lx_fcntl(lp, a, b, c);
    case 79:  return lx_getcwd(lp, a, b);
    case 80:  return lx_chdir(lp, a);
    case 89:  return lx_readlinkat(lp, AT_FDCWD_L, a, b, c);           /* readlink */
    case 96: {                                                   /* gettimeofday */
        uint64_t ns = lx_realtime_ns(), v[2] = { ns / NSEC_PER_SEC, (ns % NSEC_PER_SEC) / 1000u };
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
    case 202: return lx_futex(lp, a, b, c, d, e, f);
    case 204: {                                                  /* sched_getaffinity */
        uint64_t m = 1;
        if (b < 8) return -L_EINVAL;
        return put_user(c, &m, 8) ? -L_EFAULT : 8;
    }
    case 217: return lx_getdents64(lp, a, b, c);
    case 218: return lx_set_tid_address(lp, a);
    case 228: return do_clock(a, b);
    case 229: { uint64_t v[2] = { 0, 1 }; return b ? put_user(b, v, 16) : 0; }   /* clock_getres */
    case 230: return do_sleep(c, (b & 1) != 0, a);                                /* clock_nanosleep */
    case 257: return lx_openat(lp, (int64_t)a, b, c);
    case 262: return lx_fstatat(lp, (int64_t)a, b, c, d);              /* newfstatat */
    case 267: return lx_readlinkat(lp, (int64_t)a, b, c, d);
    case 269: case 439: return lx_access(lp, (int64_t)a, b);           /* faccessat(2) */
    case 273: return 0;                                          /* set_robust_list */
    case 292: return lx_dup(lp, a, (int64_t)b, 1);                     /* dup3 */
    case 295: return do_rw_vec(lp, a, b, c, 0, (int64_t)d);           /* preadv */
    case 302: return do_rlimit(b, d);                            /* prlimit64 */
    case 318: return do_random(a, b);                            /* getrandom */
    case 332: return -L_ENOSYS;                                  /* statx: glibc falls back */
    case 334: return -L_ENOSYS;                                  /* rseq: glibc does without */
    default:
        unknown(r->rax);
        return -L_ENOSYS;
    }
}
