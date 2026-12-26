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

enum { LFD_NONE = 0, LFD_CONSOLE, LFD_FILE, LFD_DIR, LFD_NULL, LFD_RANDOM };

struct linux_fd {
    uint8_t          kind;
    uint8_t          cloexec;
    uint32_t         flags;         /* open flags as given */
    struct vfs_node *node;          /* LFD_FILE */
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
};

struct linux_proc {
    spinlock_t      fx_lock;        /* the futex queue: the fx_* of every thread */
    struct linux_thr thr[64];
    struct linux_fd fd[LINUX_FD_MAX];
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
