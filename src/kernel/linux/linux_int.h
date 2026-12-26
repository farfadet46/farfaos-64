/* ============================================================================
 * linux_int.h -- what the files of the Linux layer share (src/kernel/linux)
 * ============================================================================ */
#pragma once

#include "kernel/linux/linux.h"
#include "kernel/types.h"
#include "kernel/sched/event.h"
#include "kernel/sched/spinlock.h"

struct vfs_node;

#define L_EPERM    1
#define L_ENOENT   2
#define L_EIO      5
#define L_EBADF    9
#define L_EAGAIN  11
#define L_ENOMEM  12
#define L_EACCES  13
#define L_EFAULT  14
#define L_EEXIST  17
#define L_ENOTDIR 20
#define L_EISDIR  21
#define L_EINVAL  22
#define L_EMFILE  24
#define L_ENOTTY  25
#define L_ESPIPE  29
#define L_EROFS   30
#define L_ERANGE  34
#define L_ENOSYS  38
#define L_ENODEV  19
#define L_ENAMETOOLONG 36

#define L_PAGE     4096ull
#define L_USER_TOP (1ull << 47)

/* Where a Linux program's pieces go. Its files live under C:\Linux, which is
 * its "/". A program built as PIE, and its interpreter, are placed like on
 * Linux without address randomisation; mmap hands out space below them. */
#define LINUX_ROOT          "C:\\Linux"
#define LINUX_PIE_BASE      0x555555400000ull
#define LINUX_INTERP_BASE   0x7ff000000000ull
#define LINUX_MMAP_TOP      0x7fe000000000ull
#define LINUX_MMAP_FLOOR    0x100000000000ull

#define LINUX_FD_MAX    64
#define LINUX_PATH_MAX  260

enum { LFD_NONE = 0, LFD_CONSOLE, LFD_FILE, LFD_DIR, LFD_NULL, LFD_RANDOM,
       LFD_PIPE, LFD_EVENTFD, LFD_EPOLL, LFD_SOCK };

struct linux_fd {
    uint8_t          kind;
    uint8_t          cloexec;
    uint32_t         flags;         /* open flags as given */
    struct vfs_node *node;          /* LFD_FILE */
    void            *obj;           /* LFD_PIPE, EVENTFD, EPOLL, SOCK: shared by dup (linux_io.c) */
    uint8_t          end;           /* LFD_PIPE: 0 the read end, 1 the write end */
    uint64_t         off;           /* file: position; dir: next entry */
    char             path[LINUX_PATH_MAX];   /* the FarfaOS path */
};

/* What Linux keeps for each thread of the task, by its index (struct thread
 * id): clear_child_tid and the futex the thread waits on. */
struct linux_thr {
    uint64_t        ctid;           /* set_tid_address / CLONE_CHILD_CLEARTID */
    uint64_t        fx_key;         /* the futex word waited on */
    uint32_t        fx_bits;        /* FUTEX_WAIT_BITSET's mask */
    volatile int    fx_wait;        /* 1 while queued; a wake clears it */
    event_t         fx_ev;
    volatile int    io_wait;        /* 1 while waiting for a pipe, an eventfd, poll or epoll */
    event_t         io_ev;
    uint64_t        sigmask;        /* blocked signals (bit n-1 for signal n) */
    uint64_t        sigpend;        /* signals sent to this thread */
    uint64_t        susp_old;       /* rt_sigsuspend: the mask to give back after the handler */
    int             susp;
};

struct linux_sigact {
    uint64_t handler, flags, restorer, mask;
};

struct linux_proc {
    spinlock_t      fx_lock;        /* the futex queue: the fx_* of every thread */
    struct linux_thr thr[64];
    struct linux_fd fd[LINUX_FD_MAX];
    spinlock_t      io_lock;        /* the io_wait of every thread, and the objects' state */
    struct linux_sigact sig[65];
    uint64_t        sigpend;        /* signals sent to the process */
    uint64_t        mmap_top;       /* next mmap ends here */
    char            cwd[LINUX_PATH_MAX];     /* Linux path, "/..." */
    char            exe[LINUX_PATH_MAX];     /* Linux path of the program */
};

/* The calling task's state, made at exec; NULL for a static program that has
 * not asked for files yet is impossible: linux_exec_prepare makes it. */
struct linux_proc *linux_proc_current(void);

/* linux_syscall.c */
int lx_put_user(uint64_t dst, const void *src, uint64_t n);
int lx_get_user(void *dst, uint64_t src, uint64_t n);
/* A string from the program: 0, -L_EFAULT, or -L_ENAMETOOLONG. */
int lx_get_str(char *dst, uint64_t src, uint32_t cap);
void lx_console_out(const char *s, uint64_t n);

/* linux_fs.c */
/* The FarfaOS path of a Linux path, taken from dirfd (AT_FDCWD: the current
 * directory) when relative. 0 or -errno. */
int     lx_path(struct linux_proc *lp, int64_t dirfd, const char *lpath, char *out, uint32_t cap);
int64_t lx_openat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t flags);
int64_t lx_close(struct linux_proc *lp, uint64_t fd);
int64_t lx_read(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, int64_t at);
int64_t lx_write(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len);
int64_t lx_lseek(struct linux_proc *lp, uint64_t fd, int64_t off, uint64_t whence);
int64_t lx_fstat(struct linux_proc *lp, uint64_t fd, uint64_t buf);
int64_t lx_fstatat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t buf, uint64_t flags);
int64_t lx_access(struct linux_proc *lp, int64_t dirfd, uint64_t upath);
int64_t lx_getdents64(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len);
int64_t lx_readlinkat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t buf, uint64_t len);
int64_t lx_getcwd(struct linux_proc *lp, uint64_t buf, uint64_t len);
int64_t lx_chdir(struct linux_proc *lp, uint64_t upath);
int64_t lx_dup(struct linux_proc *lp, uint64_t fd, int64_t to, int exact);
int64_t lx_fcntl(struct linux_proc *lp, uint64_t fd, uint64_t cmd, uint64_t arg);
int     lx_fd_is_console(struct linux_proc *lp, uint64_t fd);
/* A file's bytes [off, off + n) into the program's memory at dst (pages there
 * are writable). The bytes past the end of the file are left as they are. */
int     lx_fd_read_into(struct linux_proc *lp, uint64_t fd, uint64_t off, uint64_t dst, uint64_t n);
void    lx_fds_close_all(struct linux_proc *lp);

/* linux_mm.c */
int64_t lx_mmap(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                int64_t fd, uint64_t off);
int64_t lx_munmap(struct linux_proc *lp, uint64_t addr, uint64_t len);
int64_t lx_mprotect(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot);
uint64_t lx_vm_bits(uint64_t prot);

/* linux_thread.c */
int64_t lx_clone(struct linux_regs *r);
int64_t lx_futex(struct linux_proc *lp, uint64_t uaddr, uint64_t op, uint64_t val, uint64_t timeout,
                 uint64_t uaddr2, uint64_t val3);
int64_t lx_set_tid_address(struct linux_proc *lp, uint64_t ctid);
int64_t lx_gettid(void);
/* exit(2): a thread other than the first ends alone; the first ends the task. */
void    lx_exit_thread(struct linux_proc *lp, int32_t code);
void    lx_threads_init(struct linux_proc *lp);

/* linux_io.c */
#define O_NONBLOCK_L 0x800
void    lx_io_init(struct linux_proc *lp);
void    lx_obj_ref(struct linux_fd *f);
void    lx_obj_unref(struct linux_proc *lp, struct linux_fd *f);
/* Wake every thread of the process waiting for I/O (a state changed). */
void    lx_io_notify(struct linux_proc *lp);
int64_t lx_io_read(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len);
int64_t lx_io_write(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len);
int64_t lx_pipe2(struct linux_proc *lp, uint64_t ufds, uint64_t flags);
int64_t lx_eventfd2(struct linux_proc *lp, uint64_t init, uint64_t flags);
int64_t lx_socketpair(struct linux_proc *lp, uint64_t domain, uint64_t type, uint64_t proto, uint64_t usv);
int64_t lx_epoll_create(struct linux_proc *lp, uint64_t flags);
int64_t lx_epoll_ctl(struct linux_proc *lp, uint64_t epfd, uint64_t op, uint64_t fd, uint64_t uev);
int64_t lx_epoll_wait(struct linux_proc *lp, uint64_t epfd, uint64_t uevs, uint64_t max, int64_t ms);
int64_t lx_poll(struct linux_proc *lp, uint64_t ufds, uint64_t n, int64_t ms);
int64_t lx_select(struct linux_proc *lp, uint64_t n, uint64_t rd, uint64_t wr, uint64_t ex, int64_t ms);
/* ms from a timespec (NULL: -1, for ever) or a timeval (us: 1). */
int64_t lx_time_ms(uint64_t uts, int us, int64_t *ms);

/* linux_signal.c */
int64_t lx_sigaction(struct linux_proc *lp, uint64_t sig, uint64_t act, uint64_t oact, uint64_t size);
int64_t lx_sigprocmask(struct linux_proc *lp, uint64_t how, uint64_t set, uint64_t oset, uint64_t size);
int64_t lx_kill(struct linux_proc *lp, int64_t pid, uint64_t sig);
int64_t lx_tgkill(struct linux_proc *lp, int64_t tgid, int64_t tid, uint64_t sig);
int64_t lx_sigpending(struct linux_proc *lp, uint64_t set, uint64_t size);
int64_t lx_sigreturn(struct linux_proc *lp, struct linux_regs *r);
int64_t lx_sigsuspend(struct linux_proc *lp, uint64_t set, uint64_t size);
/* A signal the calling thread would take now: 1 (the wait it is in ends with EINTR). */
int     lx_signal_waiting(struct linux_proc *lp);
/* On the way back to the program: run the handler of a pending signal, or
 * its default action. r->rax holds the call's result. */
void    lx_signal_deliver(struct linux_proc *lp, struct linux_regs *r);
#define L_EINTR_V 4
int     lx_thread_index(void);

/* linux_elf.c */
struct linux_image {
    uintptr_t root;         /* the address space it was loaded into */
    uint64_t  phdr, phnum, phent;
    uint64_t  entry;        /* the program's own entry (AT_ENTRY) */
    uint64_t  base;         /* the interpreter's base (AT_BASE), 0 without one */
    uint64_t  brk;          /* first byte after the program */
};
/* The image loaded last into `root`, taken (once). 1 if there was one. */
int linux_image_take(uintptr_t root, struct linux_image *out);
