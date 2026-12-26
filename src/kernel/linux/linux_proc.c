/* ============================================================================
 * linux_proc.c -- a Linux program's state, the texts of /proc and /sys, and
 *                 programs started by FarfaOS itself
 *
 * The files of /proc and /sys that programs read are texts made when opened
 * (lx_text_open). linux_host_start runs a program with FarfaOS at the other
 * end of two pipes, its descriptors 3 and 4: the Chromium application speaks
 * to the browser that way.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/env.h"
#include "kernel/exec.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/net/net.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"
#include "libc/string.h"

/* ---- the state ------------------------------------------------------------ */

struct linux_proc *linux_proc_new(void)
{
    struct linux_proc *lp = (struct linux_proc *)kmalloc_zeroed(sizeof *lp);
    if (!lp) return NULL;
    if (lx_mm_init(lp)) { kfree(lp); return NULL; }
    for (int k = 0; k < 3; k++) {
        lp->fd[k].kind = LFD_CONSOLE;
        lp->fd[k].flags = 2;
        strlcpy(lp->fd[k].path, "/dev/tty", sizeof lp->fd[k].path);
    }
    lx_threads_init(lp);
    lx_io_init(lp);
    lp->cwd[0] = '/';
    return lp;
}

/* ---- programs FarfaOS talks to -------------------------------------------- */

#define HOSTS 4
static struct { uint32_t pid; struct linux_proc *lp; uint32_t owner; uint64_t owner_born; } s_host[HOSTS];
static DEFINE_SPINLOCK(s_host_lock);

/* The program is being loaded: its pipes, when it was started for them. */
void lx_host_attach(struct linux_proc *lp, uint32_t pid)
{
    uint64_t f;
    int mine = 0;
    for (int i = 0; i < HOSTS; i++) mine |= s_host[i].pid == pid;
    if (!mine || lx_host_open(lp) != 0) return;
    strlcpy(lp->cwd, lp->exe, sizeof lp->cwd);            /* started in its own directory */
    for (uint32_t i = (uint32_t)strlen(lp->cwd); i-- > 1;) {
        char was = lp->cwd[i];
        lp->cwd[i] = 0;
        if (was == '/') break;
    }
    spin_lock_irqsave(&s_host_lock, &f);
    for (int i = 0; i < HOSTS; i++) if (s_host[i].pid == pid) s_host[i].lp = lp;
    spin_unlock_irqrestore(&s_host_lock, f);
}

void linux_proc_free(struct linux_proc *lp)
{
    uint64_t f;
    if (!lp) return;
    spin_lock_irqsave(&s_host_lock, &f);
    for (int i = 0; i < HOSTS; i++) if (s_host[i].lp == lp) { s_host[i].lp = NULL; s_host[i].pid = 0; }
    lx_host_close(lp);
    spin_unlock_irqrestore(&s_host_lock, f);
    lx_fds_close_all(lp);
    lx_mm_free(lp);
    kfree(lp->cmdline);
    kfree(lp);
}

struct host_start { char *path; char **argv; int argc; char **envp; int envc; };
static struct host_start s_start[HOSTS];

static void host_loader(void)
{
    struct task *t = task_current();
    struct host_start *hs = NULL;
    struct vfs_node *n;
    uint8_t *head;
    int rd = 0, rc = -1;

    for (int i = 0; i < HOSTS; i++) if (s_host[i].pid == t->pid) hs = &s_start[i];
    if (!hs) return;
    head = (uint8_t *)kmalloc(LINUX_HEAD_BYTES);
    n = vfs_open(hs->path, VFS_O_READ);
    if (n && head) rd = vfs_read(n, 0, LINUX_HEAD_BYTES, head);
    if (n) vfs_close(n);
    if (rd <= 0 || linux_exec_name(t, hs->path) != 0 ||
        task_set_argv(t, hs->argc, (const char *const *)hs->argv) != 0) {
        klog(LOG_WARN, "linux", "%s : lecture impossible", hs->path);
        kfree(head);
        return;
    }
    if (hs->envc && (t->linux_env = (char *)kmalloc(LINUX_ENV_BYTES)) != NULL) {
        for (int i = 0; i < hs->envc; i++) {
            uint32_t l = (uint32_t)strlen(hs->envp[i]) + 1;
            if (t->linux_env_len + l > LINUX_ENV_BYTES) break;
            memcpy(t->linux_env + t->linux_env_len, hs->envp[i], l);
            t->linux_env_len += l;
        }
    }
    {
        struct task_exec_staging st = { .release = task_exec_staging_kfree, .ptr = head };
        rc = task_exec(head, (uint64_t)rd, &st);
        task_exec_staging_release(&st);
    }
    if (rc < 0) {
        klog(LOG_ERROR, "linux", "%s ne d\xc3\xa9marre pas", hs->path);
        if (rc == TASK_EXEC_IMAGE_DESTROYED) task_exit(TASK_EXIT_EXEC_IMAGE_DESTROYED);
        return;
    }
    for (;;) __asm__ volatile("hlt");
}

static void start_free(struct host_start *hs)
{
    for (int i = 0; i < hs->argc; i++) kfree(hs->argv[i]);
    for (int i = 0; i < hs->envc; i++) kfree(hs->envp[i]);
    kfree(hs->argv);
    kfree(hs->envp);
    kfree(hs->path);
    memset(hs, 0, sizeof *hs);
}

static char *dup_str(const char *s)
{
    uint32_t n = (uint32_t)strlen(s) + 1;
    char *d = (char *)kmalloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

int linux_host_start(const char *path, int argc, const char *const *argv, int envc, const char *const *envp,
                     uint32_t owner)
{
    struct host_start *hs;
    uint64_t f;
    int slot = -1, pid;

    spin_lock_irqsave(&s_host_lock, &f);
    for (int i = 0; i < HOSTS; i++) {
        struct task *t = s_host[i].pid && s_host[i].pid != ~0u ? task_get_by_pid(s_host[i].pid) : NULL;
        if (!s_host[i].pid || (s_host[i].pid != ~0u && (!t || t->state == TASK_DEAD))) {
            slot = i;
            s_host[i].pid = ~0u;                          /* taken */
            s_host[i].lp = NULL;
            break;
        }
    }
    spin_unlock_irqrestore(&s_host_lock, f);
    if (slot < 0) return -1;
    hs = &s_start[slot];
    start_free(hs);                                       /* the one before */
    hs->path = dup_str(path);
    hs->argv = (char **)kmalloc_zeroed((uint32_t)(argc + 1) * sizeof(char *));
    hs->envp = (char **)kmalloc_zeroed((uint32_t)(envc + 1) * sizeof(char *));
    pid = hs->path && hs->argv && hs->envp ? 0 : -1;
    for (int i = 0; !pid && i < argc; i++, hs->argc++) if (!(hs->argv[i] = dup_str(argv[i]))) { pid = -1; break; }
    for (int i = 0; !pid && i < envc; i++, hs->envc++) if (!(hs->envp[i] = dup_str(envp[i]))) { pid = -1; break; }
    if (!pid) pid = task_create_suspended(host_loader, "chromium");
    if (pid <= 0) {
        start_free(hs);
        s_host[slot].pid = 0;
        return -1;
    }
    {
        struct task *t = task_get_by_pid((uint32_t)pid);
        if (t) t->nt_auto_reap = 1;
    }
    {
        struct task *o = task_get_by_pid(owner);
        s_host[slot].owner = owner;
        s_host[slot].owner_born = o ? o->create_time_ns : 0;
    }
    __atomic_store_n(&s_host[slot].pid, (uint32_t)pid, __ATOMIC_RELEASE);
    task_resume_initial((uint32_t)pid);
    return pid;
}

/* -1: the program has ended; 0: nothing now. */
static int host_io(uint32_t pid, uint8_t *k, uint32_t n, int send)
{
    uint64_t f;
    int r = -1;
    spin_lock_irqsave(&s_host_lock, &f);
    for (int i = 0; i < HOSTS; i++) {
        if (s_host[i].pid != pid) continue;
        if (s_host[i].lp) {
            r = send ? lx_host_send(s_host[i].lp, k, n) : lx_host_recv(s_host[i].lp, k, n);
            if (r < 0) r = -1;
        } else {
            struct task *t = task_get_by_pid(pid);
            r = t && t->state != TASK_DEAD ? 0 : -1;      /* still being loaded */
        }
        break;
    }
    spin_unlock_irqrestore(&s_host_lock, f);
    return r;
}

int linux_host_send(uint32_t pid, const void *k, uint32_t n) { return host_io(pid, (uint8_t *)(uintptr_t)k, n, 1); }
int linux_host_recv(uint32_t pid, void *k, uint32_t n) { return host_io(pid, (uint8_t *)k, n, 0); }

void linux_host_stop(uint32_t pid)
{
    struct task *t;
    int mine = 0;
    for (int i = 0; i < HOSTS; i++) mine |= s_host[i].pid == pid;
    t = mine ? task_get_by_pid(pid) : NULL;
    if (t && t->state != TASK_DEAD) task_terminate_remote(t, 0);
}

void linux_host_watch(void)
{
    for (int i = 0; i < HOSTS; i++) {
        uint32_t pid = __atomic_load_n(&s_host[i].pid, __ATOMIC_ACQUIRE);
        struct task *o;
        if (!pid || pid == ~0u) continue;
        o = task_get_by_pid(s_host[i].owner);
        if (!o || o->state == TASK_DEAD || o->create_time_ns != s_host[i].owner_born) linux_host_stop(pid);
    }
}

/* ---- the texts ------------------------------------------------------------ */

#define TEXT_MAX (256u * 1024u)

/* Which text a path names: 0 none. */
enum { T_NONE = 0, T_CMDLINE, T_STAT, T_STATM, T_STATUS, T_MAPS, T_COMM, T_ENVIRON, T_CPUINFO, T_MEMINFO, T_PSTAT,
       T_WATCHES, T_CPUS, T_RESOLV, T_UPTIME, T_LOADAVG, T_VERSION, T_FREQ, T_OOM, T_OSREL, T_CGROUP, T_MOUNTS,
       T_THP, T_MACHINE };

static int text_of(const char *a)
{
    static const struct { const char *path; int t; } k[] = {
        { "/proc/cpuinfo", T_CPUINFO }, { "/proc/meminfo", T_MEMINFO }, { "/proc/stat", T_PSTAT },
        { "/proc/uptime", T_UPTIME }, { "/proc/loadavg", T_LOADAVG }, { "/proc/version", T_VERSION },
        { "/proc/mounts", T_MOUNTS },
        { "/proc/sys/fs/inotify/max_user_watches", T_WATCHES },
        { "/proc/sys/kernel/osrelease", T_OSREL },
        { "/sys/devices/system/cpu/possible", T_CPUS }, { "/sys/devices/system/cpu/online", T_CPUS },
        { "/sys/devices/system/cpu/present", T_CPUS },
        { "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", T_FREQ },
        { "/sys/kernel/mm/transparent_hugepage/enabled", T_THP },
        { "/etc/resolv.conf", T_RESOLV }, { "/etc/machine-id", T_MACHINE },
    };
    static const struct { const char *name; int t; } p[] = {
        { "cmdline", T_CMDLINE }, { "stat", T_STAT }, { "statm", T_STATM }, { "status", T_STATUS },
        { "maps", T_MAPS }, { "comm", T_COMM }, { "environ", T_ENVIRON }, { "oom_score_adj", T_OOM },
        { "cgroup", T_CGROUP }, { "mounts", T_MOUNTS },
    };
    uint64_t pid = 0;
    if (a[0] != '/' || (a[1] != 'p' && a[1] != 's' && a[1] != 'e')) return T_NONE;
    for (uint32_t i = 0; i < sizeof k / sizeof k[0]; i++) if (!strcmp(a, k[i].path)) return k[i].t;
    if (strncmp(a, "/proc/", 6)) return T_NONE;
    a += 6;
    if (!strncmp(a, "self/", 5)) a += 5;
    else {
        while (*a >= '0' && *a <= '9') pid = pid * 10 + (uint64_t)(*a++ - '0');
        if (*a++ != '/' || pid != lx_getpid()) return T_NONE;
    }
    if (!strncmp(a, "task/", 5)) {                         /* a thread's: the process's answer */
        a += 5;
        while (*a >= '0' && *a <= '9') a++;
        if (*a++ != '/') return T_NONE;
    }
    for (uint32_t i = 0; i < sizeof p / sizeof p[0]; i++) if (!strcmp(a, p[i].name)) return p[i].t;
    return T_NONE;
}

int lx_text_known(const char *abs) { return text_of(abs) != T_NONE; }

static const char *base_name(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '/') b = p + 1;
    return b;
}

int lx_text_open(struct linux_proc *lp, const char *abs, struct linux_fd *f)
{
    int t = text_of(abs);
    struct lx_text *x;
    struct task *me = task_current();
    uint32_t cap = t == T_MAPS ? TEXT_MAX : 4096;
    uint64_t total = pmm_get_total_frames() * 4, free = pmm_get_free_frames() * 4;
    uint64_t pages = lp->mm_pages, pid = lx_getpid(), sec = uptime_ns() / 1000000000ull;
    char *o;
    int n = 0;

    if (t == T_NONE || !(x = (struct lx_text *)kmalloc(sizeof *x + cap))) return 0;
    o = x->data;
    switch (t) {
    case T_CMDLINE:
        n = (int)(lp->cmdline_len < cap ? lp->cmdline_len : cap);
        memcpy(o, lp->cmdline, (uint32_t)n);
        break;
    case T_STAT:
        n = snprintf(o, cap, "%lu (%s) R 1 %lu %lu 0 -1 4194304 %lu 0 0 0 %lu 0 0 0 20 0 %u 0 0 %lu %lu "
                     "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                     pid, base_name(lp->exe), pid, pid, lp->mm_faults, sec * 10, me->num_threads, pages * 8192, pages);
        break;
    case T_STATM:
        n = snprintf(o, cap, "%lu %lu 0 0 0 %lu 0\n", pages * 2, pages, pages);
        break;
    case T_STATUS:
        n = snprintf(o, cap, "Name:\t%s\nUmask:\t0022\nState:\tR (running)\nTgid:\t%lu\nPid:\t%lu\nPPid:\t1\n"
                     "TracerPid:\t0\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nVmPeak:\t%lu kB\nVmSize:\t%lu kB\n"
                     "VmHWM:\t%lu kB\nVmRSS:\t%lu kB\nRssAnon:\t%lu kB\nRssFile:\t0 kB\nRssShmem:\t0 kB\n"
                     "VmSwap:\t0 kB\nThreads:\t%u\n",
                     base_name(lp->exe), pid, pid, pages * 8, pages * 8, pages * 4, pages * 4, pages * 4,
                     me->num_threads);
        break;
    case T_MAPS: n = (int)lx_maps_text(lp, o, cap); break;
    case T_COMM: n = snprintf(o, cap, "%s\n", base_name(lp->exe)); break;
    case T_ENVIRON: break;
    case T_OOM: n = snprintf(o, cap, "0\n"); break;
    case T_CGROUP: n = snprintf(o, cap, "0::/\n"); break;
    case T_MOUNTS: n = snprintf(o, cap, "/dev/farfa / ext4 rw 0 0\n"); break;
    case T_CPUINFO:
        n = snprintf(o, cap, "processor\t: 0\nvendor_id\t: GenuineIntel\ncpu family\t: 6\nmodel\t\t: 85\n"
                     "model name\t: FarfaOS\nstepping\t: 1\ncpu MHz\t\t: 2000.000\ncache size\t: 4096 KB\n"
                     "physical id\t: 0\nsiblings\t: 1\ncore id\t\t: 0\ncpu cores\t: 1\nflags\t\t: fpu tsc msr cx8 sep "
                     "cmov mmx fxsr sse sse2 syscall nx lm\nbogomips\t: 4000.00\n\n");
        break;
    case T_MEMINFO:
        n = snprintf(o, cap, "MemTotal:       %lu kB\nMemFree:        %lu kB\nMemAvailable:   %lu kB\n"
                     "Buffers:        0 kB\nCached:         0 kB\nSwapCached:     0 kB\nActive:         0 kB\n"
                     "Inactive:       0 kB\nSwapTotal:      0 kB\nSwapFree:       0 kB\nDirty:          0 kB\n"
                     "Shmem:          0 kB\nSReclaimable:   0 kB\n", total, free, free);
        break;
    case T_PSTAT:
        n = snprintf(o, cap, "cpu  %lu 0 0 %lu 0 0 0 0 0 0\ncpu0 %lu 0 0 %lu 0 0 0 0 0 0\nbtime %lu\n", sec * 10,
                     sec * 90, sec * 10, sec * 90, lx_realtime_ns() / 1000000000ull - sec);
        break;
    case T_UPTIME: n = snprintf(o, cap, "%lu.00 0.00\n", sec); break;
    case T_LOADAVG: n = snprintf(o, cap, "0.10 0.10 0.10 1/50 %lu\n", pid); break;
    case T_VERSION: n = snprintf(o, cap, "Linux version 6.1.0-farfaos\n"); break;
    case T_OSREL: n = snprintf(o, cap, "6.1.0-farfaos\n"); break;
    case T_WATCHES: n = snprintf(o, cap, "0\n"); break;
    case T_CPUS: n = snprintf(o, cap, "0\n"); break;
    case T_FREQ: n = snprintf(o, cap, "2000000\n"); break;
    case T_THP: n = snprintf(o, cap, "always madvise [never]\n"); break;
    case T_MACHINE: n = snprintf(o, cap, "46617266614f53363446617266614f53\n"); break;
    case T_RESOLV: {
        uint32_t ip = net_cfg.dns ? net_cfg.dns : net_cfg.gateway;
        n = snprintf(o, cap, "nameserver %u.%u.%u.%u\n", ip & 255, ip >> 8 & 255, ip >> 16 & 255, ip >> 24);
        break;
    }
    default: break;
    }
    x->len = n < 0 ? 0 : (uint32_t)n < cap ? (uint32_t)n : cap - 1;
    f->text = x;
    return 1;
}
