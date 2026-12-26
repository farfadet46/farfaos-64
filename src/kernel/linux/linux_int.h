/* ============================================================================
 * linux_int.h -- what the files of the Linux layer share (src/kernel/linux)
 * ============================================================================ */
#pragma once

#include "kernel/linux/linux.h"
#include "kernel/types.h"
#include "kernel/sched/event.h"
#include "kernel/sched/mutex.h"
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
#define L_EPIPE   32
#define L_ENOTSOCK 88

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

/* The main stack ends where every program's does (0x900000) and goes down to here. */
#define LINUX_STACK_LOW     0x100000ull

#define LINUX_FD_MAX    512
#define LINUX_THR_MAX   64
#define LINUX_VMA_MAX   8192
#define LINUX_PATH_MAX  260

enum { LFD_NONE = 0, LFD_CONSOLE, LFD_FILE, LFD_DIR, LFD_NULL, LFD_RANDOM,
       LFD_PIPE, LFD_EVENTFD, LFD_EPOLL, LFD_SOCK, LFD_MEMFD, LFD_TEXT, LFD_INET, LFD_RESERVED };

/* The head of what descriptors share: pipes, sockets, eventfds, epolls. */
enum { OBJ_PIPE = 1, OBJ_EFD, OBJ_SOCK, OBJ_EPOLL, OBJ_INET };
struct lx_obj { int kind; int refs; uint32_t gen; };

/* An open file or a memfd, shared by the descriptors and the mappings that
 * name it. A memfd's pages are its own frames, made when first touched. */
struct lx_file {
    int              refs;
    struct vfs_node *node;          /* a file */
    int              memfd;
    uint64_t         size;          /* memfd */
    uint64_t         nframes;
    uintptr_t       *frames;
    char            *unlink_path;   /* deleted while open: removed at the last close */
};

/* A range of the program's address space: what may be there. The frames come
 * at the first touch (lx_fault). */
struct lx_vma {
    uint64_t        start, end;     /* page-aligned */
    uint64_t        off;            /* file offset of `start` */
    uint64_t        fend;           /* the file's bytes stop at this address; zeros after */
    struct lx_file *file;           /* NULL: anonymous */
    uint32_t        prot;           /* PROT_* */
    uint32_t        shared;
};

struct linux_fd {
    uint8_t          kind;
    uint8_t          cloexec;
    uint32_t         flags;         /* open flags as given */
    struct vfs_node *node;          /* LFD_FILE, LFD_DIR */
    struct lx_file  *file;          /* LFD_FILE (its node), LFD_MEMFD */
    void            *obj;           /* LFD_PIPE, EVENTFD, EPOLL, SOCK: shared by dup (linux_io.c) */
    void            *text;          /* LFD_TEXT: struct lx_text */
    uint8_t          end;           /* LFD_PIPE: 0 the read end, 1 the write end */
    uint64_t         off;           /* file: position; dir: next entry */
    char             path[LINUX_PATH_MAX];   /* the FarfaOS path */
};

#define LX_WAIT_OBJS 12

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
    int             io_nobj;        /* what it waits for: io_obj[0..n), or -1 for anything */
    const void     *io_obj[LX_WAIT_OBJS];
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
    struct linux_thr thr[LINUX_THR_MAX];
    struct linux_fd fd[LINUX_FD_MAX];
    spinlock_t      io_lock;        /* the io_wait of every thread, and the objects' state */
    void           *host_in, *host_out;   /* the ends FarfaOS holds of the program's 3 and 4 */
    struct linux_sigact sig[65];
    uint64_t        sigpend;        /* signals sent to the process */
    uint64_t        mmap_top;       /* next mmap ends here */
    mutex_t         mm_lock;        /* the ranges below, and the frames behind them */
    struct lx_vma  *vma;            /* sorted, LINUX_VMA_MAX of them */
    uint32_t        nvma;
    uint64_t        mm_faults, mm_pages;
    char           *cmdline;        /* argv, each ended by a NUL: /proc/self/cmdline */
    uint32_t        cmdline_len;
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
/* The same without bringing the page: under a spinlock, after lx_prefault. */
int lx_peek_user(void *dst, uint64_t src, uint64_t n);
void lx_sleep_ms(uint32_t ms);
uint64_t lx_getpid(void);
uint64_t lx_realtime_ns(void);
void lx_console_out(const char *s, uint64_t n);

/* linux_fs.c */
/* The FarfaOS path of a Linux path, taken from dirfd (AT_FDCWD: the current
 * directory) when relative. 0 or -errno. */
int     lx_path(struct linux_proc *lp, int64_t dirfd, const char *lpath, char *out, uint32_t cap);
int64_t lx_openat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t flags);
int64_t lx_close(struct linux_proc *lp, uint64_t fd);
int64_t lx_read(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, int64_t at);
int64_t lx_write(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, int64_t at);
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
int64_t lx_mkdirat(struct linux_proc *lp, int64_t dirfd, uint64_t upath);
int64_t lx_unlinkat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t flags);
int64_t lx_renameat(struct linux_proc *lp, int64_t od, uint64_t from, int64_t nd, uint64_t to);
int64_t lx_ftruncate(struct linux_proc *lp, uint64_t fd, uint64_t size);
int64_t lx_fsync(struct linux_proc *lp, uint64_t fd);
int64_t lx_statfs(uint64_t buf);
int64_t lx_memfd_create(struct linux_proc *lp, uint64_t flags);
struct lx_file *lx_file_open(const char *path, uint32_t vflags);
void    lx_file_get(struct lx_file *f);
void    lx_file_put(struct lx_file *f);
int     lx_fd_new(struct linux_proc *lp, int from);     /* a slot, LFD_RESERVED, or -errno */
struct linux_fd *lx_fd(struct linux_proc *lp, uint64_t fd);
int     lx_abs_path(struct linux_proc *lp, int64_t dirfd, uint64_t upath, char *out, uint32_t cap);
void    lx_fds_close_all(struct linux_proc *lp);

/* linux_proc.c: texts made when opened */
struct lx_text { uint32_t len; char data[]; };
int     lx_text_known(const char *abs);
int     lx_text_open(struct linux_proc *lp, const char *abs, struct linux_fd *f);   /* 1 when it is one */

/* linux_inet.c: TCP and UDP */
int64_t lx_socket(struct linux_proc *lp, uint64_t domain, uint64_t type, uint64_t proto);
int64_t lx_connect(struct linux_proc *lp, uint64_t fd, uint64_t uaddr, uint64_t len);
int64_t lx_bind(struct linux_proc *lp, uint64_t fd, uint64_t uaddr, uint64_t len);
int64_t lx_getname(struct linux_proc *lp, uint64_t fd, uint64_t uaddr, uint64_t ulen, int peer);
int64_t lx_getsockopt(struct linux_proc *lp, uint64_t fd, uint64_t level, uint64_t opt, uint64_t val, uint64_t ulen);
int64_t lx_setsockopt(struct linux_proc *lp, uint64_t fd);
int64_t lx_shutdown(struct linux_proc *lp, uint64_t fd, uint64_t how);
int64_t lx_sendto(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags,
                  uint64_t uaddr, uint64_t alen);
int64_t lx_recvfrom(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags,
                    uint64_t uaddr, uint64_t ualen);
int64_t lx_inet_send_k(struct linux_proc *lp, struct linux_fd *f, const uint8_t *k, uint32_t n, uint64_t flags,
                       uint64_t uaddr, uint64_t alen);
int64_t lx_inet_recv_k(struct linux_proc *lp, struct linux_fd *f, uint8_t *k, uint32_t n, uint64_t flags,
                       uint8_t from[16], uint32_t *fromlen);
uint32_t lx_inet_ready(void *obj, uint32_t *gen);         /* POLL* bits; io_lock held */
void    lx_inet_free(void *obj);                          /* io_lock held: freed by lx_inet_reap */
void    lx_inet_reap(void);
uint32_t lx_inet_avail(void *obj);
int64_t lx_mmsg(struct linux_proc *lp, uint64_t fd, uint64_t vec, uint64_t n, uint64_t flags, int send);
/* Wait until `obj` changes, ms at most (-1: for ever). 0 or -EINTR. */
int     lx_wait_obj(struct linux_proc *lp, const void *obj, uint32_t gen, int64_t ms);

/* linux_mm.c */
int     lx_mm_init(struct linux_proc *lp);
void    lx_mm_free(struct linux_proc *lp);
int64_t lx_mmap(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                int64_t fd, uint64_t off);
int64_t lx_munmap(struct linux_proc *lp, uint64_t addr, uint64_t len);
int64_t lx_mprotect(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t prot);
int64_t lx_madvise(struct linux_proc *lp, uint64_t addr, uint64_t len, uint64_t advice);
int64_t lx_mremap(struct linux_proc *lp, uint64_t old, uint64_t olen, uint64_t nlen, uint64_t flags, uint64_t to);
/* Put a range in the table, over whatever was there (a program being loaded). */
int     lx_map_at(struct linux_proc *lp, uint64_t start, uint64_t end, uint32_t prot, struct lx_file *file,
                  uint64_t off, uint64_t fend);
int     lx_map_stack(struct linux_proc *lp);
/* The page of addr, for an access of PROT_* kind. 0 or -errno. */
int     lx_touch(struct linux_proc *lp, uint64_t addr, uint32_t access);
/* Every page of [addr, addr + n) ready for the kernel to read or write. */
int     lx_prefault(uint64_t addr, uint64_t n, int write);
uint64_t lx_vm_bits(uint64_t prot);
int64_t lx_memfd_resize(struct lx_file *f, uint64_t size);
/* The frame of a memfd's page, made when absent; 0 with no memory. */
uintptr_t lx_memfd_frame(struct lx_file *f, uint64_t index);
uint32_t lx_maps_text(struct linux_proc *lp, char *out, uint32_t cap);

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
/* Wake those waiting for obj. */
void    lx_io_notify_obj(struct linux_proc *lp, const void *obj);
int64_t lx_io_send(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len, uint64_t flags);
int64_t lx_io_recv(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len, uint64_t flags);
uint32_t lx_io_avail(struct linux_fd *f);
int64_t lx_io_read(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len);
int64_t lx_io_write(struct linux_proc *lp, struct linux_fd *f, uint64_t buf, uint64_t len);
void    lx_fd_set_obj(struct linux_fd *f, int kind, void *object, int end, uint64_t flags, const char *path);
int64_t lx_sendmsg(struct linux_proc *lp, uint64_t fd, uint64_t umsg, uint64_t flags);
int64_t lx_recvmsg(struct linux_proc *lp, uint64_t fd, uint64_t umsg, uint64_t flags);
int64_t lx_sock_shutdown(struct linux_proc *lp, struct linux_fd *f, uint64_t how);
int     lx_host_open(struct linux_proc *lp);
void    lx_host_close(struct linux_proc *lp);             /* both ends: the program ends */
int     lx_host_send(struct linux_proc *lp, const uint8_t *k, uint32_t n);   /* what fits; -EPIPE */
int     lx_host_recv(struct linux_proc *lp, uint8_t *k, uint32_t n);         /* what is there; -EPIPE at the end */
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
    struct linux_proc *lp;  /* the program's state, made with its address space */
    uintptr_t root;         /* the address space it was loaded into */
    uint64_t  phdr, phnum, phent;
    uint64_t  entry;        /* the program's own entry (AT_ENTRY) */
    uint64_t  base;         /* the interpreter's base (AT_BASE), 0 without one */
    uint64_t  brk;          /* first byte after the program */
};
struct linux_proc *linux_proc_new(void);
void linux_proc_free(struct linux_proc *lp);
/* The image loaded last into `root`, taken (once). 1 if there was one. */
/* Give the program the pipes of linux_host_start, when it was started by it. */
void lx_host_attach(struct linux_proc *lp, uint32_t pid);
int linux_image_take(uintptr_t root, struct linux_image *out);
