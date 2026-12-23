/* ============================================================================
 * fileops.c -- FarfaOS file operations: copy, move, delete, Corbeille.
 * See include/desktop/fileops.h.
 * ============================================================================ */

#include "desktop/fileops.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "libc/string.h"
#include "desktop/wm.h"

#define FO_DEPTH_MAX 32
#define FO_CHUNK     (64u * 1024u)
#define FO_IDX_MAX   (256u * 1024u)

static int s_recycle_full = -1;            /* the Corbeille holds something: last known, -1 unknown */

/* Bumped after every change on disk made here; the desktop re-reads its
 * folder when it moves. Any thread. */
static uint32_t s_change_seq;

static void changed(void)
{
    __atomic_add_fetch(&s_change_seq, 1, __ATOMIC_RELEASE);
    wm_mark_dirty();                     /* the desktop icons may have to change */
}

uint32_t fo_change_seq(void) { return __atomic_load_n(&s_change_seq, __ATOMIC_ACQUIRE); }

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int ieq(const char *a, const char *b)
{
    while (*a && lc(*a) == lc(*b)) { a++; b++; }
    return lc(*a) == lc(*b);
}

/* ------------------------------------------------------------------- paths */

int fo_join(const char *dir, const char *name, char *out)
{
    uint32_t dl = (uint32_t)strlen(dir), nl = (uint32_t)strlen(name);
    if (dl + nl + 2 > FO_PATH_MAX) { out[0] = 0; return -EINVAL; }
    memcpy(out, dir, dl);
    if (dl && out[dl - 1] != '\\') out[dl++] = '\\';
    memcpy(out + dl, name, nl + 1);
    return 0;
}

const char *fo_base(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '\\' && p[1]) b = p + 1;
    return b;
}

void fo_parent(const char *path, char *out)
{
    uint32_t l = (uint32_t)strlen(path);
    if (l >= FO_PATH_MAX) l = FO_PATH_MAX - 1;
    memcpy(out, path, l);
    out[l] = 0;
    if (l > 3 && out[l - 1] == '\\') out[--l] = 0;
    uint32_t slash = 0;
    for (uint32_t i = 0; i < l; i++) if (out[i] == '\\') slash = i;
    if (slash <= 2) { if (l >= 2) { out[2] = '\\'; out[3] = 0; } }
    else out[slash] = 0;
}

int fo_is_inside(const char *inner, const char *outer)
{
    uint32_t ol = (uint32_t)strlen(outer);
    while (ol > 3 && outer[ol - 1] == '\\') ol--;
    for (uint32_t i = 0; i < ol; i++)
        if (lc(inner[i]) != lc(outer[i])) return 0;
    return inner[ol] == 0 || inner[ol] == '\\' || outer[ol - 1] == '\\';
}

int fo_exists(const char *path)
{
    struct vfs_stat st;
    return vfs_stat(path, &st) == 0;
}

static int is_dir(const char *path)
{
    struct vfs_stat st;
    return vfs_stat(path, &st) == 0 && st.type == VFS_DIRECTORY;
}

int fo_valid_name(const char *name)
{
    if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    uint32_t n = 0;
    for (const char *p = name; *p; p++, n++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            return 0;
    }
    if (name[n - 1] == ' ' || name[n - 1] == '.') return 0;
    return n < VFS_MAX_NAME;
}

/* "12" */
static uint32_t put_num(char *o, uint32_t n)
{
    char t[12];
    uint32_t k = 0, len = 0;
    do { t[k++] = (char)('0' + n % 10); n /= 10; } while (n);
    while (k) o[len++] = t[--k];
    return len;
}

int fo_free_name(const char *dir, const char *name, int copy_suffix, char *out_name)
{
    /* split "stem.ext" (a leading dot is not an extension) */
    uint32_t nl = (uint32_t)strlen(name), stem = nl;
    if (nl >= VFS_MAX_NAME) return -EINVAL;
    for (uint32_t i = nl; i > 1; i--) if (name[i - 1] == '.') { stem = i - 1; break; }
    uint32_t el = nl - stem;
    if (el > 30) { stem = nl; el = 0; }
    uint32_t sl = stem > VFS_MAX_NAME - 50 ? VFS_MAX_NAME - 50 : stem;
    char path[FO_PATH_MAX];
    for (uint32_t k = 1; k < 1000; k++) {
        char cand[VFS_MAX_NAME];
        uint32_t o;
        if (k == 1 && !copy_suffix) {
            memcpy(cand, name, nl + 1);
        } else {
            memcpy(cand, name, sl); o = sl;
            if (copy_suffix) { memcpy(cand + o, " - Copie", 8); o += 8; }
            if (k >= 2) {
                cand[o++] = ' '; cand[o++] = '(';
                o += put_num(cand + o, k);
                cand[o++] = ')';
            }
            memcpy(cand + o, name + stem, el); o += el;
            cand[o] = 0;
        }
        if (fo_join(dir, cand, path)) return -EINVAL;
        if (!fo_exists(path)) { memcpy(out_name, cand, strlen(cand) + 1); return 0; }
    }
    return -EEXIST;
}

/* --------------------------------------------------------------- listings */

/* The names in a folder (heap array of VFS_MAX_NAME strings). */
static int list_names(const char *dir, char (**names)[VFS_MAX_NAME], uint32_t *count)
{
    *names = NULL; *count = 0;
    struct vfs_node *d = vfs_open_listed(dir);
    if (!d) return -ENOENT;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    uint32_t cap = 0;
    int rc = 0;
    if (!de) { vfs_close(d); return -ENOMEM; }
    for (uint32_t i = 0; i < 100000 && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) continue;
        if (*count == cap) {
            uint32_t nc = cap ? cap * 2 : 16;
            char (*nn)[VFS_MAX_NAME] = kmalloc(nc * VFS_MAX_NAME);
            if (!nn) { rc = -ENOMEM; break; }
            if (*count) memcpy(nn, *names, *count * VFS_MAX_NAME);
            kfree(*names);
            *names = nn;
            cap = nc;
        }
        memcpy((*names)[(*count)++], de->name, VFS_MAX_NAME);
    }
    kfree(de);
    vfs_close(d);
    if (rc) { kfree(*names); *names = NULL; *count = 0; }
    return rc;
}

/* ------------------------------------------------------------------ copy */

static int copy_file(const char *src, const char *dst, fo_progress_t *pr)
{
    struct vfs_node *in = vfs_open(src, VFS_O_READ);
    if (!in) return -ENOENT;
    if (vfs_create(dst, VFS_FILE) < 0) { vfs_close(in); return -EIO; }
    struct vfs_node *out = vfs_open(dst, VFS_O_WRITE);
    if (!out) { vfs_close(in); vfs_unlink(dst); return -EIO; }
    uint8_t *buf = kmalloc(FO_CHUNK);
    int rc = 0;
    if (!buf) rc = -ENOMEM;
    uint32_t off = 0;
    while (!rc) {
        if (pr && pr->cancel) { rc = -ECANCELED; break; }
        int n = vfs_read(in, off, FO_CHUNK, buf);
        if (n < 0) { rc = -EIO; break; }
        if (n == 0) break;
        int w = vfs_write(out, off, (uint32_t)n, buf);
        if (w != n) { rc = -EIO; break; }
        off += (uint32_t)n;
        if (pr) pr->bytes += (uint32_t)n;
        if (off >= 0xFFF00000u) { rc = -EFBIG; break; }
    }
    kfree(buf);
    vfs_flush(out);
    vfs_close(out);
    vfs_close(in);
    if (rc) vfs_unlink(dst);
    else if (pr) pr->items++;
    return rc;
}

static int copy_tree(const char *src, const char *dst, fo_progress_t *pr, int depth)
{
    if (depth > FO_DEPTH_MAX) return -ELOOP;
    if (!is_dir(src)) return copy_file(src, dst, pr);
    if (vfs_mkdir_listed(dst)) return -EIO;
    if (pr) pr->items++;
    char (*names)[VFS_MAX_NAME];
    uint32_t n;
    int rc = list_names(src, &names, &n);
    if (rc) return rc;
    char *a = kmalloc(FO_PATH_MAX), *b = kmalloc(FO_PATH_MAX);
    if (!a || !b) rc = -ENOMEM;
    for (uint32_t i = 0; !rc && i < n; i++) {
        if (pr && pr->cancel) { rc = -ECANCELED; break; }
        if (fo_join(src, names[i], a) || fo_join(dst, names[i], b)) { rc = -EINVAL; break; }
        rc = copy_tree(a, b, pr, depth + 1);
    }
    kfree(a); kfree(b); kfree(names);
    return rc;
}

static int fo_copy_into_impl(const char *src, const char *dst_dir, char *made_name, fo_progress_t *pr)
{
    if (!fo_exists(src)) return -ENOENT;
    if (fo_is_inside(dst_dir, src)) return -EINVAL;              /* a folder into itself */
    char parent[FO_PATH_MAX], name[VFS_MAX_NAME], dst[FO_PATH_MAX];
    fo_parent(src, parent);
    int same = ieq(parent, dst_dir);
    if (fo_free_name(dst_dir, fo_base(src), same, name)) return -EEXIST;
    if (fo_join(dst_dir, name, dst)) return -EINVAL;
    int rc = copy_tree(src, dst, pr, 0);
    if (rc && rc != -ECANCELED) klog(LOG_WARN, "fileops", "copy '%s' -> '%s' failed (%d)", src, dst, (int64_t)rc);
    if (made_name) memcpy(made_name, name, strlen(name) + 1);
    return rc;
}

/* ---------------------------------------------------------------- delete */

static int delete_tree(const char *path, fo_progress_t *pr, int depth)
{
    if (depth > FO_DEPTH_MAX) return -ELOOP;
    if (is_dir(path)) {
        char (*names)[VFS_MAX_NAME];
        uint32_t n;
        int rc = list_names(path, &names, &n);
        if (rc) return rc;
        char *a = kmalloc(FO_PATH_MAX);
        if (!a) rc = -ENOMEM;
        for (uint32_t i = 0; !rc && i < n; i++) {
            if (pr && pr->cancel) { rc = -ECANCELED; break; }
            if (fo_join(path, names[i], a)) { rc = -EINVAL; break; }
            rc = delete_tree(a, pr, depth + 1);
        }
        kfree(a); kfree(names);
        if (rc) return rc;
    }
    if (vfs_unlink(path) < 0) return -EIO;
    if (pr) pr->items++;
    return 0;
}

static int fo_delete_impl(const char *path, fo_progress_t *pr)
{
    if (strlen(path) <= 3) return -EINVAL;                       /* never a drive root */
    if (!fo_exists(path)) return -ENOENT;
    return delete_tree(path, pr, 0);
}

/* ------------------------------------------------------------ move, rename */

/* Move src to the free path dst. The disk renames within one folder only, so
 * a move to another folder is a copy, then the deletion of the original. */
static int move_path(const char *src, const char *dst, fo_progress_t *pr)
{
    char ps[FO_PATH_MAX], pd[FO_PATH_MAX];
    fo_parent(src, ps);
    fo_parent(dst, pd);
    if (ieq(ps, pd) && vfs_rename(src, dst) == 0) {
        if (pr) pr->items++;
        return 0;
    }
    int rc = copy_tree(src, dst, pr, 0);
    if (rc) {
        if (fo_exists(dst)) (void)delete_tree(dst, NULL, 0);     /* no half copy left behind */
        return rc;
    }
    return delete_tree(src, NULL, 0);
}

static int fo_move_into_impl(const char *src, const char *dst_dir, fo_progress_t *pr)
{
    if (!fo_exists(src)) return -ENOENT;
    if (fo_is_inside(dst_dir, src)) return -EINVAL;
    char parent[FO_PATH_MAX], name[VFS_MAX_NAME], dst[FO_PATH_MAX];
    fo_parent(src, parent);
    if (ieq(parent, dst_dir)) return 0;                          /* already there */
    if (fo_free_name(dst_dir, fo_base(src), 0, name)) return -EEXIST;
    if (fo_join(dst_dir, name, dst)) return -EINVAL;
    return move_path(src, dst, pr);
}

static int fo_rename_impl(const char *path, const char *new_name)
{
    if (!fo_valid_name(new_name)) return -EINVAL;
    char parent[FO_PATH_MAX], dst[FO_PATH_MAX];
    fo_parent(path, parent);
    if (fo_join(parent, new_name, dst)) return -EINVAL;
    if (!strcmp(fo_base(path), new_name)) return 0;
    /* a change of case only is the same name to the disk */
    if (!ieq(fo_base(path), new_name) && fo_exists(dst)) return -EEXIST;
    return vfs_rename(path, dst) == 0 ? 0 : -EIO;
}

static int fo_new_folder_impl(const char *dir, char *out_name)
{
    char path[FO_PATH_MAX];
    if (fo_free_name(dir, "Nouveau dossier", 0, out_name)) return -EEXIST;
    if (fo_join(dir, out_name, path)) return -EINVAL;
    return vfs_mkdir_listed(path) ? -EIO : 0;
}

/* --------------------------------------------------------------- Corbeille */

/* The index file, whole, NUL-terminated (heap), or NULL when there is none. */
static char *read_index(uint32_t *len)
{
    *len = 0;
    struct vfs_stat st;
    if (vfs_stat(FO_RECYCLE_IDX, &st) || st.size > FO_IDX_MAX) return NULL;
    struct vfs_node *f = vfs_open(FO_RECYCLE_IDX, VFS_O_READ);
    if (!f) return NULL;
    char *buf = kmalloc((uint32_t)st.size + 1);
    if (!buf) { vfs_close(f); return NULL; }
    uint32_t got = 0;
    while (got < st.size) {
        int n = vfs_read(f, got, (uint32_t)st.size - got, (uint8_t *)buf + got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    vfs_close(f);
    buf[got] = 0;
    *len = got;
    return buf;
}

static int write_index(const char *data, uint32_t len)
{
    if (!len) { vfs_unlink(FO_RECYCLE_IDX); return 0; }
    if (!fo_exists(FO_RECYCLE_IDX) && vfs_create(FO_RECYCLE_IDX, VFS_FILE) < 0) return -EIO;
    struct vfs_node *f = vfs_open(FO_RECYCLE_IDX, VFS_O_WRITE | VFS_O_TRUNC);
    if (!f) return -EIO;
    int w = vfs_write(f, 0, len, (const uint8_t *)data);
    vfs_flush(f);
    vfs_close(f);
    return w == (int)len ? 0 : -EIO;
}

/* Find the line for `name`: start and end offsets (end past the '\n'). */
static int find_line(const char *idx, const char *name, uint32_t *start, uint32_t *end,
                     char *origin, uint32_t cap)
{
    uint32_t nl = (uint32_t)strlen(name);
    const char *p = idx;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        const char *tab = p;
        while (tab < e && *tab != '\t') tab++;
        if (tab < e && (uint32_t)(tab - p) == nl && !strncmp(p, name, nl)) {
            *start = (uint32_t)(p - idx);
            *end = (uint32_t)(e - idx) + (*e ? 1 : 0);
            if (origin) {
                uint32_t ol = (uint32_t)(e - tab - 1);
                if (ol >= cap) ol = cap - 1;
                memcpy(origin, tab + 1, ol);
                origin[ol] = 0;
            }
            return 1;
        }
        p = *e ? e + 1 : e;
    }
    return 0;
}

int fo_recycle_origin(const char *name, char *out, uint32_t cap)
{
    uint32_t len, s, e;
    char *idx = read_index(&len);
    int ok = idx && find_line(idx, name, &s, &e, out, cap);
    kfree(idx);
    return ok ? 0 : -ENOENT;
}

static int fo_recycle_impl(const char *path, fo_progress_t *pr)
{
    if (strlen(path) <= 3) return -EINVAL;
    if (lc(path[0]) != 'c') return fo_delete(path, pr);         /* another drive: deleted */
    if (fo_is_inside(path, FO_RECYCLE)) return fo_delete(path, pr);
    if (fo_is_inside(FO_RECYCLE, path)) return -EINVAL;         /* a folder holding the Corbeille */
    (void)vfs_mkdir_listed(FO_RECYCLE);
    char name[VFS_MAX_NAME], dst[FO_PATH_MAX];
    if (fo_free_name(FO_RECYCLE, fo_base(path), 0, name)) return -EEXIST;
    if (fo_join(FO_RECYCLE, name, dst)) return -EINVAL;
    int mrc = move_path(path, dst, pr);
    if (mrc) return mrc;
    s_recycle_full = 1;
    /* "name<TAB>original path\n" */
    char rec[VFS_MAX_NAME + FO_PATH_MAX + 4];
    uint32_t nl = (uint32_t)strlen(name), pl = (uint32_t)strlen(path), o = 0;
    memcpy(rec, name, nl); o = nl;
    rec[o++] = '\t';
    memcpy(rec + o, path, pl); o += pl;
    rec[o++] = '\n';
    if (vfs_append_record(FO_RECYCLE_IDX, NULL, 0, (const uint8_t *)rec, o) < 0)
        klog(LOG_WARN, "fileops", "Corbeille: cannot note where '%s' came from", path);
    return 0;
}

static int make_dirs(const char *dir)
{
    if (strlen(dir) <= 3 || is_dir(dir)) return 0;
    char parent[FO_PATH_MAX];
    fo_parent(dir, parent);
    if (make_dirs(parent)) return -EIO;
    return vfs_mkdir_listed(dir) ? -EIO : 0;
}

static int fo_restore_impl(const char *name, fo_progress_t *pr)
{
    char src[FO_PATH_MAX], origin[FO_PATH_MAX], dir[FO_PATH_MAX], nm[VFS_MAX_NAME], dst[FO_PATH_MAX];
    if (fo_join(FO_RECYCLE, name, src)) return -EINVAL;
    if (!fo_exists(src)) return -ENOENT;
    uint32_t len, s = 0, e = 0;
    char *idx = read_index(&len);
    if (!idx || !find_line(idx, name, &s, &e, origin, sizeof origin)) {
        kfree(idx);
        return -ENOENT;                                        /* nobody knows where it was */
    }
    fo_parent(origin, dir);
    int rc = make_dirs(dir);
    if (!rc && fo_free_name(dir, fo_base(origin), 0, nm)) rc = -EEXIST;
    if (!rc && fo_join(dir, nm, dst)) rc = -EINVAL;
    if (!rc) rc = move_path(src, dst, NULL);
    if (!rc) {
        memmove(idx + s, idx + e, len - e + 1);
        write_index(idx, len - (e - s));
        if (pr) pr->items++;
        s_recycle_full = -1;
    }
    kfree(idx);
    return rc;
}

static int fo_empty_recycle_impl(fo_progress_t *pr)
{
    char (*names)[VFS_MAX_NAME];
    uint32_t n;
    int rc = list_names(FO_RECYCLE, &names, &n);
    if (rc) return rc == -ENOENT ? 0 : rc;
    char *a = kmalloc(FO_PATH_MAX);
    if (!a) rc = -ENOMEM;
    for (uint32_t i = 0; !rc && i < n; i++) {
        if (ieq(names[i], fo_base(FO_RECYCLE_IDX))) continue;
        if (fo_join(FO_RECYCLE, names[i], a)) continue;
        rc = delete_tree(a, pr, 0);
    }
    kfree(a); kfree(names);
    if (!rc) vfs_unlink(FO_RECYCLE_IDX);
    s_recycle_full = -1;
    return rc;
}

int fo_recycle_full_cached(void)
{
    if (s_recycle_full < 0) (void)fo_recycle_has_items();
    return s_recycle_full > 0;
}

int fo_recycle_has_items(void)
{
    char (*names)[VFS_MAX_NAME];
    uint32_t n;
    if (list_names(FO_RECYCLE, &names, &n)) { s_recycle_full = 0; return 0; }
    int any = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!ieq(names[i], fo_base(FO_RECYCLE_IDX))) { any = 1; break; }
    kfree(names);
    s_recycle_full = any;
    return any;
}

const char *fo_volume_label_shown(const char *label)
{
    if (ieq(label, "BLACKBOX")) return "Journaux syst\xc3\xa8me";
    return label;
}

static int fo_new_file_impl(const char *dir, const char *name, const char *content, char *out_name)
{
    char path[FO_PATH_MAX];
    if (fo_free_name(dir, name, 0, out_name)) return -EEXIST;
    if (fo_join(dir, out_name, path)) return -EINVAL;
    if (vfs_create(path, VFS_FILE) < 0) return -EIO;
    uint32_t n = content ? (uint32_t)strlen(content) : 0;
    if (n) {
        struct vfs_node *f = vfs_open(path, VFS_O_WRITE);
        if (!f) return -EIO;
        int w = vfs_write(f, 0, n, (const uint8_t *)content);
        vfs_flush(f);
        vfs_close(f);
        if (w != (int)n) return -EIO;
    }
    return 0;
}

int fo_new_file_bytes(const char *dir, const char *name, const void *data, uint32_t n, char *out_name)
{
    char path[FO_PATH_MAX];
    int rc = 0;
    if (fo_free_name(dir, name, 0, out_name)) return -EEXIST;
    if (fo_join(dir, out_name, path)) return -EINVAL;
    if (vfs_create(path, VFS_FILE) < 0) return -EIO;
    if (n) {
        struct vfs_node *f = vfs_open(path, VFS_O_WRITE);
        if (!f) return -EIO;
        for (uint32_t off = 0; off < n && !rc; ) {
            uint32_t chunk = n - off > (1u << 20) ? (1u << 20) : n - off;
            int w = vfs_write(f, off, chunk, (const uint8_t *)data + off);
            if (w != (int)chunk) rc = w < 0 ? w : -ENOSPC;
            off += chunk;
        }
        vfs_flush(f);
        vfs_close(f);
        if (rc) (void)vfs_unlink(path);
    }
    changed();
    return rc;
}

int fo_copy_into(const char *src, const char *dst_dir, char *made_name, fo_progress_t *pr)
{
    int rc = fo_copy_into_impl(src, dst_dir, made_name, pr);
    changed();
    return rc;
}

int fo_move_into(const char *src, const char *dst_dir, fo_progress_t *pr)
{
    int rc = fo_move_into_impl(src, dst_dir, pr);
    changed();
    return rc;
}

int fo_delete(const char *path, fo_progress_t *pr)
{
    int rc = fo_delete_impl(path, pr);
    changed();
    return rc;
}

int fo_rename(const char *path, const char *new_name)
{
    int rc = fo_rename_impl(path, new_name);
    changed();
    return rc;
}

int fo_new_folder(const char *dir, char *out_name)
{
    int rc = fo_new_folder_impl(dir, out_name);
    changed();
    return rc;
}

int fo_recycle(const char *path, fo_progress_t *pr)
{
    int rc = fo_recycle_impl(path, pr);
    changed();
    return rc;
}

int fo_restore(const char *name, fo_progress_t *pr)
{
    int rc = fo_restore_impl(name, pr);
    changed();
    return rc;
}

int fo_empty_recycle(fo_progress_t *pr)
{
    int rc = fo_empty_recycle_impl(pr);
    changed();
    return rc;
}

int fo_new_file(const char *dir, const char *name, const char *content, char *out_name)
{
    int rc = fo_new_file_impl(dir, name, content, out_name);
    changed();
    return rc;
}
