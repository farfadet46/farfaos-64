/* ============================================================================
 * fsshim.c -- libfarfa: the VFS calls the application code makes, on the
 * program's own file handles (FOP_FS_*). A struct vfs_node here is the
 * program's: size and type as the kernel told them at the open, and the
 * handle in fs_data. A drive root (vfs_get_drive_root) only names a drive.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "desktop/farfa_abi.h"
#include "libc/string.h"
#include "include/farfa_sys.h"

#define ROOT_TAG 0x524F4F54u       /* "ROOT" in inode: a drive root */

static struct vfs_node *node_new(long h, const struct farfa_node *fn)
{
    struct vfs_node *n = kmalloc_zeroed(sizeof *n);
    if (!n) { (void)FCALL1(FOP_FS_CLOSE, h); return NULL; }
    n->type = fn->type;
    n->size = fn->size;
    n->fs_data = (void *)(uintptr_t)(h + 1);
    n->ref_count = 1;
    return n;
}

static long handle_of(struct vfs_node *n)
{
    if (!n) return -1;
    if (n->inode == ROOT_TAG && !n->fs_data) {         /* a drive root: open it now */
        char path[4] = { n->name[0], ':', '\\', 0 };
        struct farfa_node fn;
        long h = FCALL3(FOP_FS_OPEN, path, VFS_O_READ, &fn);
        if (h < 0) return -1;
        n->fs_data = (void *)(uintptr_t)(h + 1);
    }
    return n->fs_data ? (long)(uintptr_t)n->fs_data - 1 : -1;
}

struct vfs_node *vfs_open(const char *path, uint32_t flags)
{
    struct farfa_node fn;
    long h;
    memset(&fn, 0, sizeof fn);
    h = FCALL3(FOP_FS_OPEN, path, flags, &fn);
    return h < 0 ? NULL : node_new(h, &fn);
}

struct vfs_node *vfs_open_listed(const char *path)
{
    struct farfa_node fn;
    long h;
    memset(&fn, 0, sizeof fn);
    h = FCALL2(FOP_FS_OPEN_LISTED, path, &fn);
    return h < 0 ? NULL : node_new(h, &fn);
}

int vfs_close(struct vfs_node *n)
{
    if (!n) return -1;
    if (n->inode == ROOT_TAG) return 0;                 /* drive roots stay */
    long h = handle_of(n);
    if (h >= 0) (void)FCALL1(FOP_FS_CLOSE, h);
    kfree(n);
    return 0;
}

int vfs_read(struct vfs_node *n, uint32_t off, uint32_t size, uint8_t *buf)
{
    long h = handle_of(n);
    return h < 0 ? -1 : (int)FCALL4(FOP_FS_READ, h, off, size, buf);
}

int vfs_write(struct vfs_node *n, uint32_t off, uint32_t size, const uint8_t *buf)
{
    long h = handle_of(n);
    int r = h < 0 ? -1 : (int)FCALL4(FOP_FS_WRITE, h, off, size, buf);
    if (r > 0 && (uint64_t)off + (uint64_t)r > n->size) n->size = (uint64_t)off + (uint64_t)r;
    return r;
}

int vfs_flush(struct vfs_node *n)
{
    long h = handle_of(n);
    return h < 0 ? -1 : (int)FCALL1(FOP_FS_FLUSH, h);
}

int vfs_readdir_entry(struct vfs_node *dir, uint32_t index, struct vfs_dirent *out)
{
    long h = handle_of(dir);
    return h < 0 ? VFS_DIR_ERROR : (int)FCALL3(FOP_FS_READDIR, h, index, out);
}

int vfs_stat(const char *path, struct vfs_stat *st)          { return (int)FCALL2(FOP_FS_STAT, path, st); }
int vfs_create(const char *path, uint8_t type)               { return (int)FCALL2(FOP_FS_CREATE, path, type); }
int vfs_mkdir_listed(const char *path)                       { return (int)FCALL1(FOP_FS_MKDIR_LISTED, path); }
int vfs_unlink(const char *path)                             { return (int)FCALL1(FOP_FS_UNLINK, path); }
int vfs_rename(const char *a, const char *b)                 { return (int)FCALL2(FOP_FS_RENAME, a, b); }
int vfs_is_mounted(char letter)                              { return (int)FCALL1(FOP_FS_MOUNTED, (unsigned char)letter); }
uint32_t vfs_mount_generation(void)                          { return (uint32_t)FCALL0(FOP_FS_MOUNT_GEN); }

int vfs_append_record(const char *path, const char *rotated, uint64_t rotate_bytes,
                      const uint8_t *rec, uint32_t len)
{
    struct farfa_append a = { .path = path, .rotated = rotated, .rotate_bytes = rotate_bytes,
                              .data = rec, .len = len };
    return (int)FCALL1(FOP_FS_APPEND_RECORD, &a);
}

static struct vfs_node s_roots[26];

struct vfs_node *vfs_get_drive_root(char letter)
{
    if (letter >= 'a' && letter <= 'z') letter = (char)(letter - 'a' + 'A');
    if (letter < 'A' || letter > 'Z' || !vfs_is_mounted(letter)) return NULL;
    struct vfs_node *n = &s_roots[letter - 'A'];
    n->name[0] = letter;
    n->name[1] = 0;
    n->type = VFS_DIRECTORY;
    n->inode = ROOT_TAG;
    return n;
}

static char root_letter(struct vfs_node *n)
{
    return n && n->inode == ROOT_TAG ? n->name[0] : 0;
}

int vfs_volume_info(struct vfs_node *n, struct vfs_volume_info *out, uint32_t want)
{
    char l = root_letter(n);
    return l ? (int)FCALL3(FOP_FS_VOLUME_INFO, (unsigned char)l, out, want) : -1;
}

int vfs_volume_label(struct vfs_node *n, char *out, uint32_t cap)
{
    char l = root_letter(n);
    return l ? (int)FCALL3(FOP_FS_VOLUME_LABEL, (unsigned char)l, out, cap) : -1;
}
