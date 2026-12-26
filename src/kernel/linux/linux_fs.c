/* ============================================================================
 * linux_fs.c -- files of a Linux program (linux_int.h)
 *
 * The program's "/" is C:\Linux: /lib/x86_64-linux-gnu/libc.so.6 is
 * C:\Linux\lib\x86_64-linux-gnu\libc.so.6. A few names are not files:
 * /dev/null, /dev/zero, /dev/urandom (and /dev/random), /dev/tty (the
 * console), and /proc/self/exe for readlink. Descriptors 0, 1 and 2 are the
 * console. Each descriptor keeps the Linux path it was opened with.
 * ============================================================================ */

#include "linux_int.h"
#include "kernel/csprng.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

#define AT_FDCWD_L   (-100)
#define O_ACCMODE_L  3
#define O_CREAT_L    0x40
#define O_EXCL_L     0x80
#define O_TRUNC_L    0x200
#define O_APPEND_L   0x400
#define O_DIRECTORY_L 0x10000
#define O_CLOEXEC_L  0x80000

/* ---- paths ---------------------------------------------------------------- */

/* Normalise "/a/./b/../c" into out (starting with '/'). 0 or -errno. */
static int normalise(const char *in, char *out, uint32_t cap)
{
    uint32_t o = 0;
    const char *p = in;

    if (cap < 2) return -L_ENAMETOOLONG;
    out[o++] = '/';
    out[o] = 0;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != '/') p++;
        uint32_t n = (uint32_t)(p - s);
        if (n == 1 && s[0] == '.') continue;
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            while (o > 1 && out[o - 1] != '/') o--;
            if (o > 1) o--;
            out[o] = 0;
            continue;
        }
        if (o > 1) { if (o + 1 >= cap) return -L_ENAMETOOLONG; out[o++] = '/'; }
        if (o + n >= cap) return -L_ENAMETOOLONG;
        memcpy(out + o, s, n);
        o += n;
        out[o] = 0;
    }
    return 0;
}

/* The absolute Linux path of lpath, seen from dirfd. */
static int abs_path(struct linux_proc *lp, int64_t dirfd, const char *lpath, char *out, uint32_t cap)
{
    char t[LINUX_PATH_MAX * 2];
    const char *base = "/";

    if (lpath[0] == '/') return normalise(lpath, out, cap);
    if (dirfd == AT_FDCWD_L) {
        if (lp) base = lp->cwd;
    } else {
        if (!lp || dirfd < 0 || dirfd >= LINUX_FD_MAX || lp->fd[dirfd].kind != LFD_DIR) return -L_EBADF;
        base = lp->fd[dirfd].path;
    }
    t[0] = 0;
    strlcpy(t, base, sizeof t);
    strlcat(t, "/", sizeof t);
    if (strlcat(t, lpath, sizeof t) >= sizeof t) return -L_ENAMETOOLONG;
    return normalise(t, out, cap);
}

static int to_farfa(const char *abs, char *out, uint32_t cap)
{
    uint32_t o;
    strlcpy(out, LINUX_ROOT, cap);
    o = (uint32_t)strlen(out);
    if (abs[1] == 0) return 0;
    for (const char *p = abs; *p; p++) {
        if (o + 1 >= cap) return -L_ENAMETOOLONG;
        out[o++] = *p == '/' ? '\\' : *p;
    }
    out[o] = 0;
    return 0;
}

int lx_path(struct linux_proc *lp, int64_t dirfd, const char *lpath, char *out, uint32_t cap)
{
    char a[LINUX_PATH_MAX];
    int r = abs_path(lp, dirfd, lpath, a, sizeof a);
    return r ? r : to_farfa(a, out, cap);
}

/* ---- descriptors ---------------------------------------------------------- */

static struct linux_fd *fd_get(struct linux_proc *lp, uint64_t fd)
{
    if (!lp || fd >= LINUX_FD_MAX || lp->fd[fd].kind == LFD_NONE) return NULL;
    return &lp->fd[fd];
}

static int fd_new(struct linux_proc *lp, int from)
{
    for (int i = from; i < LINUX_FD_MAX; i++)
        if (lp->fd[i].kind == LFD_NONE) return i;
    return -L_EMFILE;
}

int lx_fd_is_console(struct linux_proc *lp, uint64_t fd)
{
    struct linux_fd *f = fd_get(lp, fd);
    return f && f->kind == LFD_CONSOLE;
}

static void fd_drop(struct linux_proc *lp, struct linux_fd *f)
{
    if ((f->kind == LFD_FILE || f->kind == LFD_DIR) && f->node) vfs_close(f->node);
    if (f->obj) lx_obj_unref(lp, f);
    memset(f, 0, sizeof *f);
}

void lx_fds_close_all(struct linux_proc *lp)
{
    for (int i = 0; i < LINUX_FD_MAX; i++)
        if (lp->fd[i].kind != LFD_NONE) fd_drop(lp, &lp->fd[i]);
}

static int special(const char *abs)
{
    if (!strcmp(abs, "/dev/null")) return LFD_NULL;
    if (!strcmp(abs, "/dev/zero")) return LFD_NULL;          /* reads as empty; good enough here */
    if (!strcmp(abs, "/dev/urandom") || !strcmp(abs, "/dev/random")) return LFD_RANDOM;
    if (!strcmp(abs, "/dev/tty") || !strcmp(abs, "/dev/console") || !strcmp(abs, "/dev/stdout") ||
        !strcmp(abs, "/dev/stderr"))
        return LFD_CONSOLE;
    return LFD_NONE;
}

int64_t lx_openat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t flags)
{
    char lpath[LINUX_PATH_MAX], a[LINUX_PATH_MAX], p[LINUX_PATH_MAX];
    struct vfs_stat st;
    int r, fd, kind;
    uint32_t vf = 0;

    if (!lp) return -L_ENOMEM;
    if ((r = lx_get_str(lpath, upath, sizeof lpath)) != 0) return r;
    if (!lpath[0]) return -L_ENOENT;
    if ((r = abs_path(lp, dirfd, lpath, a, sizeof a)) != 0) return r;
    if ((fd = fd_new(lp, 0)) < 0) return fd;
    kind = special(a);
    if (kind != LFD_NONE) {
        lp->fd[fd].kind = (uint8_t)kind;
        goto done;
    }
    if (!strncmp(a, "/proc", 5) || !strncmp(a, "/sys", 4) || !strncmp(a, "/dev", 4)) return -L_ENOENT;
    if ((r = to_farfa(a, p, sizeof p)) != 0) return r;

    if (vfs_stat(p, &st) == 0 && st.type == VFS_DIRECTORY) {
        if ((flags & O_ACCMODE_L) != 0) return -L_EISDIR;
        lp->fd[fd].node = vfs_open_listed(p);
        if (!lp->fd[fd].node) return -L_ENOENT;
        lp->fd[fd].kind = LFD_DIR;
        goto done;
    }
    if (flags & O_DIRECTORY_L) return vfs_stat(p, &st) == 0 ? -L_ENOTDIR : -L_ENOENT;
    switch (flags & O_ACCMODE_L) {
    case 0:  vf = VFS_O_READ; break;
    case 1:  vf = VFS_O_WRITE; break;
    default: vf = VFS_O_READ | VFS_O_WRITE; break;
    }
    if (flags & O_CREAT_L) vf |= VFS_O_CREATE;
    if (flags & O_EXCL_L) vf |= VFS_O_EXCL;
    if (flags & O_TRUNC_L) vf |= VFS_O_TRUNC;
    if (flags & O_APPEND_L) vf |= VFS_O_APPEND;
    lp->fd[fd].node = vfs_open(p, vf);
    if (!lp->fd[fd].node) {
        if (flags & O_CREAT_L) return vfs_stat(p, &st) == 0 ? -L_EEXIST : -L_EACCES;
        return -L_ENOENT;
    }
    lp->fd[fd].kind = LFD_FILE;
    if (flags & O_APPEND_L) lp->fd[fd].off = lp->fd[fd].node->size;
done:
    lp->fd[fd].flags = (uint32_t)flags;
    lp->fd[fd].cloexec = (flags & O_CLOEXEC_L) != 0;
    strlcpy(lp->fd[fd].path, a, sizeof lp->fd[fd].path);
    return fd;
}

int64_t lx_close(struct linux_proc *lp, uint64_t fd)
{
    struct linux_fd *f = fd_get(lp, fd);
    if (!f) return -L_EBADF;
    fd_drop(lp, f);
    return 0;
}

int64_t lx_read(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len, int64_t at)
{
    struct linux_fd *f = fd_get(lp, fd);
    uint8_t *k;
    uint64_t done = 0, off;

    if (!f) return -L_EBADF;
    if (!len) return 0;
    switch (f->kind) {
    case LFD_CONSOLE: return 0;                   /* the console has no input for programs yet */
    case LFD_NULL:    return 0;
    case LFD_DIR:     return -L_EISDIR;
    case LFD_PIPE: case LFD_EVENTFD: case LFD_EPOLL: case LFD_SOCK:
        return lx_io_read(lp, f, buf, len);
    case LFD_RANDOM: {
        uint8_t r[256];
        while (done < len) {
            uint64_t n = len - done > sizeof r ? sizeof r : len - done;
            csprng_fill(r, n);
            if (lx_put_user(buf + done, r, n)) return done ? (int64_t)done : -L_EFAULT;
            done += n;
        }
        return (int64_t)done;
    }
    default: break;
    }
    off = at >= 0 ? (uint64_t)at : f->off;
    if (off >= f->node->size) return 0;
    if (len > f->node->size - off) len = f->node->size - off;
    k = (uint8_t *)kmalloc(16384);
    if (!k) return -L_ENOMEM;
    while (done < len) {
        uint32_t n = (uint32_t)(len - done > 16384 ? 16384 : len - done);
        int got = vfs_read(f->node, (uint32_t)(off + done), n, k);
        if (got <= 0) break;
        if (lx_put_user(buf + done, k, (uint64_t)got)) { kfree(k); return done ? (int64_t)done : -L_EFAULT; }
        done += (uint64_t)got;
    }
    kfree(k);
    if (at < 0) f->off += done;
    return (int64_t)done;
}

int lx_fd_read_into(struct linux_proc *lp, uint64_t fd, uint64_t off, uint64_t dst, uint64_t n)
{
    struct linux_fd *f = fd_get(lp, fd);
    uint8_t *k;
    uint64_t done = 0;

    if (!f || f->kind != LFD_FILE) return -L_EBADF;
    if (off >= f->node->size) return 0;
    if (n > f->node->size - off) n = f->node->size - off;
    k = (uint8_t *)kmalloc(65536);
    if (!k) return -L_ENOMEM;
    while (done < n) {
        uint32_t c = (uint32_t)(n - done > 65536 ? 65536 : n - done);
        int got = vfs_read(f->node, (uint32_t)(off + done), c, k);
        if (got <= 0) break;
        if (lx_put_user(dst + done, k, (uint64_t)got)) { kfree(k); return -L_EFAULT; }
        done += (uint64_t)got;                       /* a short read: go on from there */
    }
    kfree(k);
    return 0;
}

int64_t lx_write(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len)
{
    struct linux_fd *f = fd_get(lp, fd);
    uint8_t k[512];
    uint64_t done = 0;

    if (!f) return -L_EBADF;
    if (f->kind == LFD_NULL || f->kind == LFD_RANDOM) return (int64_t)len;
    if (f->kind >= LFD_PIPE) return lx_io_write(lp, f, buf, len);
    if (f->kind == LFD_DIR) return -L_EISDIR;
    if (f->kind == LFD_FILE && (f->flags & O_ACCMODE_L) == 0) return -L_EBADF;
    while (done < len) {
        uint64_t n = len - done > sizeof k ? sizeof k : len - done;
        if (lx_get_user(k, buf + done, n)) return done ? (int64_t)done : -L_EFAULT;
        if (f->kind == LFD_CONSOLE) {
            lx_console_out((const char *)k, n);
        } else {
            if (f->flags & O_APPEND_L) f->off = f->node->size;
            int w = vfs_write(f->node, (uint32_t)f->off, (uint32_t)n, k);
            if (w <= 0) return done ? (int64_t)done : -L_EIO;
            f->off += (uint64_t)w;
            if ((uint64_t)w < n) { done += (uint64_t)w; break; }
        }
        done += n;
    }
    return (int64_t)done;
}

int64_t lx_lseek(struct linux_proc *lp, uint64_t fd, int64_t off, uint64_t whence)
{
    struct linux_fd *f = fd_get(lp, fd);
    int64_t base;
    if (!f) return -L_EBADF;
    if (f->kind != LFD_FILE && f->kind != LFD_DIR) return -L_ESPIPE;
    if (whence == 0) base = 0;
    else if (whence == 1) base = (int64_t)f->off;
    else if (whence == 2 && f->kind == LFD_FILE) base = (int64_t)f->node->size;
    else return -L_EINVAL;
    if (base + off < 0) return -L_EINVAL;
    f->off = (uint64_t)(base + off);
    return (int64_t)f->off;
}

/* ---- metadata ------------------------------------------------------------- */

static int put_stat(uint64_t buf, uint32_t mode, uint64_t size, uint64_t ino, uint64_t mtime)
{
    uint8_t st[144];
    uint64_t one = 1, blk = 4096, blocks = (size + 511) / 512;
    memset(st, 0, sizeof st);
    memcpy(st + 0, &one, 8);                  /* st_dev */
    memcpy(st + 8, &ino, 8);
    memcpy(st + 16, &one, 8);                 /* st_nlink */
    memcpy(st + 24, &mode, 4);
    memcpy(st + 48, &size, 8);
    memcpy(st + 56, &blk, 8);
    memcpy(st + 64, &blocks, 8);
    memcpy(st + 72, &mtime, 8);
    memcpy(st + 88, &mtime, 8);
    memcpy(st + 104, &mtime, 8);
    return lx_put_user(buf, st, sizeof st);
}

/* A file's inode number: the same for every open of one path, as ld.so
 * compares them to tell a library it has already loaded. */
static uint64_t ino_of(const char *abs)
{
    uint64_t h = 1469598103934665603ull;
    for (const char *p = abs; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ull; }
    return (h >> 1) | 16;
}

#define S_IFCHR_L 0020000u
#define S_IFDIR_L 0040000u
#define S_IFREG_L 0100000u

static int stat_path(const char *abs, uint64_t buf)
{
    char p[LINUX_PATH_MAX];
    struct vfs_stat st;
    int kind = special(abs);
    if (kind != LFD_NONE) return put_stat(buf, S_IFCHR_L | 0666u, 0, 2, 0);
    if (to_farfa(abs, p, sizeof p) != 0) return -L_ENAMETOOLONG;
    if (vfs_stat(p, &st) != 0) return -L_ENOENT;
    return put_stat(buf, st.type == VFS_DIRECTORY ? S_IFDIR_L | 0755u : S_IFREG_L | 0755u, st.size,
                    ino_of(abs), st.mtime);
}

int64_t lx_fstat(struct linux_proc *lp, uint64_t fd, uint64_t buf)
{
    struct linux_fd *f = fd_get(lp, fd);
    if (!f) return -L_EBADF;
    switch (f->kind) {
    case LFD_CONSOLE: return put_stat(buf, S_IFCHR_L | 0620u, 0, 1, 0);
    case LFD_NULL:
    case LFD_RANDOM:  return put_stat(buf, S_IFCHR_L | 0666u, 0, 2, 0);
    case LFD_DIR:     return put_stat(buf, S_IFDIR_L | 0755u, 4096, ino_of(f->path), 0);
    case LFD_PIPE:    return put_stat(buf, 0010000u | 0600u, 0, 100 + fd, 0);      /* S_IFIFO */
    case LFD_SOCK:    return put_stat(buf, 0140000u | 0777u, 0, 200 + fd, 0);      /* S_IFSOCK */
    case LFD_EVENTFD:
    case LFD_EPOLL:   return put_stat(buf, 0600u, 0, 300 + fd, 0);
    default:          return put_stat(buf, S_IFREG_L | 0755u, f->node->size, ino_of(f->path), 0);
    }
}

#define AT_EMPTY_PATH_L 0x1000

int64_t lx_fstatat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t buf, uint64_t flags)
{
    char lpath[LINUX_PATH_MAX], a[LINUX_PATH_MAX];
    int r = lx_get_str(lpath, upath, sizeof lpath);
    if (r) return r;
    if (!lpath[0]) {
        if (!(flags & AT_EMPTY_PATH_L)) return -L_ENOENT;
        if (dirfd == AT_FDCWD_L) return stat_path(lp ? lp->cwd : "/", buf);
        return lx_fstat(lp, (uint64_t)dirfd, buf);
    }
    if ((r = abs_path(lp, dirfd, lpath, a, sizeof a)) != 0) return r;
    return stat_path(a, buf);
}

int64_t lx_access(struct linux_proc *lp, int64_t dirfd, uint64_t upath)
{
    char lpath[LINUX_PATH_MAX], a[LINUX_PATH_MAX], p[LINUX_PATH_MAX];
    struct vfs_stat st;
    int r = lx_get_str(lpath, upath, sizeof lpath);
    if (r) return r;
    if ((r = abs_path(lp, dirfd, lpath, a, sizeof a)) != 0) return r;
    if (special(a) != LFD_NONE) return 0;
    if ((r = to_farfa(a, p, sizeof p)) != 0) return r;
    return vfs_stat(p, &st) == 0 ? 0 : -L_ENOENT;
}

int64_t lx_getdents64(struct linux_proc *lp, uint64_t fd, uint64_t buf, uint64_t len)
{
    struct linux_fd *f = fd_get(lp, fd);
    struct vfs_dirent *de;
    uint8_t rec[300];
    uint64_t out = 0;

    if (!f) return -L_EBADF;
    if (f->kind != LFD_DIR) return -L_ENOTDIR;
    de = (struct vfs_dirent *)kmalloc(sizeof *de);
    if (!de) return -L_ENOMEM;
    for (;;) {
        const char *name;
        if (f->off == 0) name = ".";
        else if (f->off == 1) name = "..";
        else {
            if (vfs_readdir_entry(f->node, (uint32_t)(f->off - 2), de) != VFS_DIR_ENTRY) break;
            if (de->no_file || !strcmp(de->name, ".") || !strcmp(de->name, "..")) { f->off++; continue; }
            name = de->name;
        }
        uint32_t nl = (uint32_t)strlen(name);
        if (nl > 255) nl = 255;
        uint16_t reclen = (uint16_t)((19 + nl + 1 + 7) & ~7u);
        if (out + reclen > len) break;
        uint64_t ino = f->off + 10, next = f->off + 1;
        uint8_t type = f->off < 2 ? 4 : (de->type == VFS_DIRECTORY ? 4 : 8);   /* DT_DIR, DT_REG */
        memset(rec, 0, reclen);
        memcpy(rec, &ino, 8);
        memcpy(rec + 8, &next, 8);
        memcpy(rec + 16, &reclen, 2);
        rec[18] = type;
        memcpy(rec + 19, name, nl);
        if (lx_put_user(buf + out, rec, reclen)) { kfree(de); return -L_EFAULT; }
        out += reclen;
        f->off++;
    }
    kfree(de);
    if (!out && len < 32) return -L_EINVAL;
    return (int64_t)out;
}

int64_t lx_readlinkat(struct linux_proc *lp, int64_t dirfd, uint64_t upath, uint64_t buf, uint64_t len)
{
    char lpath[LINUX_PATH_MAX], a[LINUX_PATH_MAX];
    int r = lx_get_str(lpath, upath, sizeof lpath);
    if (r) return r;
    if ((r = abs_path(lp, dirfd, lpath, a, sizeof a)) != 0) return r;
    if (lp && (!strcmp(a, "/proc/self/exe") || !strncmp(a, "/proc/self/fd/", 14))) {
        const char *t = lp->exe;
        if (a[11] == 'f') {
            uint64_t n = 0;
            for (const char *q = a + 14; *q >= '0' && *q <= '9'; q++) n = n * 10 + (uint64_t)(*q - '0');
            struct linux_fd *f = fd_get(lp, n);
            if (!f) return -L_ENOENT;
            t = f->path[0] ? f->path : "/dev/tty";
        }
        uint64_t n = strlen(t);
        if (!t[0]) return -L_ENOENT;
        if (n > len) n = len;
        return lx_put_user(buf, t, n) ? -L_EFAULT : (int64_t)n;
    }
    return -L_EINVAL;                                     /* no symbolic links here */
}

int64_t lx_getcwd(struct linux_proc *lp, uint64_t buf, uint64_t len)
{
    const char *c = lp ? lp->cwd : "/";
    uint64_t n = strlen(c) + 1;
    if (len < n) return -L_ERANGE;
    return lx_put_user(buf, c, n) ? -L_EFAULT : (int64_t)n;
}

int64_t lx_chdir(struct linux_proc *lp, uint64_t upath)
{
    char lpath[LINUX_PATH_MAX], a[LINUX_PATH_MAX], p[LINUX_PATH_MAX];
    struct vfs_stat st;
    int r = lx_get_str(lpath, upath, sizeof lpath);
    if (r) return r;
    if (!lp) return -L_ENOMEM;
    if ((r = abs_path(lp, AT_FDCWD_L, lpath, a, sizeof a)) != 0) return r;
    if ((r = to_farfa(a, p, sizeof p)) != 0) return r;
    if (vfs_stat(p, &st) != 0) return -L_ENOENT;
    if (st.type != VFS_DIRECTORY) return -L_ENOTDIR;
    strlcpy(lp->cwd, a, sizeof lp->cwd);
    return 0;
}

int64_t lx_dup(struct linux_proc *lp, uint64_t fd, int64_t to, int exact)
{
    struct linux_fd *f = fd_get(lp, fd);
    int n;
    if (!f) return -L_EBADF;
    if (exact) {
        if (to < 0 || to >= LINUX_FD_MAX) return -L_EBADF;
        if ((uint64_t)to == fd) return to;
        if (lp->fd[to].kind != LFD_NONE) fd_drop(lp, &lp->fd[to]);
        n = (int)to;
    } else {
        n = fd_new(lp, to > 0 ? (int)to : 0);
        if (n < 0) return n;
    }
    lp->fd[n] = *f;
    lp->fd[n].cloexec = 0;
    if (f->obj) { lx_obj_ref(&lp->fd[n]); return n; }
    if ((f->kind == LFD_FILE || f->kind == LFD_DIR)) {
        /* a node of its own, so that each close is one */
        char p[LINUX_PATH_MAX];
        if (to_farfa(f->path, p, sizeof p) != 0) { memset(&lp->fd[n], 0, sizeof lp->fd[n]); return -L_ENOMEM; }
        lp->fd[n].node = f->kind == LFD_DIR ? vfs_open_listed(p) : vfs_open(p, VFS_O_READ);
        if (!lp->fd[n].node) { memset(&lp->fd[n], 0, sizeof lp->fd[n]); return -L_EIO; }
    }
    return n;
}

#define F_DUPFD_L 0
#define F_GETFD_L 1
#define F_SETFD_L 2
#define F_GETFL_L 3
#define F_SETFL_L 4
#define F_DUPFD_CLOEXEC_L 1030

int64_t lx_fcntl(struct linux_proc *lp, uint64_t fd, uint64_t cmd, uint64_t arg)
{
    struct linux_fd *f = fd_get(lp, fd);
    if (!f) return -L_EBADF;
    switch (cmd) {
    case F_DUPFD_L:
    case F_DUPFD_CLOEXEC_L: {
        int64_t n = lx_dup(lp, fd, (int64_t)arg, 0);
        if (n >= 0 && cmd == F_DUPFD_CLOEXEC_L) lp->fd[n].cloexec = 1;
        return n;
    }
    case F_GETFD_L: return f->cloexec ? 1 : 0;
    case F_SETFD_L: f->cloexec = (arg & 1) != 0; return 0;
    case F_GETFL_L: return (int64_t)(f->flags & ~(uint32_t)O_CLOEXEC_L);
    case F_SETFL_L:                                       /* O_NONBLOCK, O_APPEND can change */
        f->flags = (f->flags & ~(uint32_t)(O_NONBLOCK_L | O_APPEND_L)) |
                   ((uint32_t)arg & (O_NONBLOCK_L | O_APPEND_L));
        return 0;
    default:        return -L_EINVAL;
    }
}
