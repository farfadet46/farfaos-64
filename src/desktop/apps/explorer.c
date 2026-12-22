/* ============================================================================
 * explorer.c -- FarfaOS File Explorer ("Explorateur de fichiers")
 *
 * Toolbar (back, forward, up, refresh, editable address), a command bar
 * (Nouveau dossier, Couper, Copier, Coller, Renommer, Supprimer; in the
 * Corbeille: Restaurer, Vider la corbeille), a side panel (Ce PC, user
 * folders, drives), the folder listing (name, size, type, folders first) and
 * a status bar. Right-click opens a menu; F2 or a slow second click renames
 * in place. Copies, moves and deletions run on a worker thread (fileops.c);
 * every Explorer window showing a changed folder reloads it.
 *
 * Mouse: click selects, Ctrl+click adds or removes, Shift+click selects a
 * range, double-click opens.
 * Keyboard: arrows (Shift to extend), Page Up/Down, Home/End, Enter,
 * Backspace (up), Alt+Left/Right (history), F5, F2, Delete (to the
 * Corbeille), Shift+Delete (for good), Ctrl+A/C/X/V, Ctrl+Shift+N (new
 * folder), Ctrl+L (address bar).
 * The path "" is "Ce PC": the list of mounted drives.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/fileops.h"
#include "desktop/wm.h"
#include "desktop/desktop.h"
#include "desktop/clipboard.h"
#include "desktop/lua_host.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "kernel/input.h"
#include "libc/string.h"

#define EX_PATH_MAX   512
#define EX_HIST       16
#define EX_TOOL_H     44
#define EX_CMD_H      42
#define EX_TOP        (EX_TOOL_H + EX_CMD_H)
#define EX_SIDE_W     190
#define EX_HEAD_H     28
#define EX_ROW_H      28
#define EX_STATUS_H   26
#define EX_ENTRY_MAX  4096

struct ex_entry {
    char     name[VFS_MAX_NAME];
    uint8_t  type;                /* VFS_FILE / VFS_DIRECTORY, 0x80 = drive */
    uint8_t  selected;
    uint64_t size;
    char    *origin;              /* Corbeille: where it came from (heap), or NULL */
};

enum {
    CMD_NONE = -1, CMD_NEWDIR = 1, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_RENAME, CMD_DELETE,
    CMD_DELETE_FOR_GOOD, CMD_RESTORE, CMD_EMPTY, CMD_OPEN, CMD_PROPS, CMD_REFRESH, CMD_SELALL,
    CMD_WALLPAPER, CMD_COPYPATH, CMD_NEWMENU, CMD_NEWTXT, CMD_NEWHTML, CMD_EDIT,
};

enum { OP_COPY, OP_MOVE, OP_RECYCLE, OP_DELETE, OP_RESTORE, OP_EMPTY, OP_PROPS };
enum { DLG_DELETE = 1, DLG_EMPTY, DLG_PROPS };

struct explorer;

struct ex_job {
    struct explorer *x;
    int              op;
    uint32_t         n;
    char           (*paths)[FO_PATH_MAX];
    char             dst[FO_PATH_MAX];
    fo_progress_t    pr;
    volatile int     done;
    int              handoff;         /* the worker and a closed window: the second one frees */
    int              failed;          /* items that could not be handled */
    int              first_err;
    uint64_t         p_bytes;         /* OP_PROPS: recursive totals */
    uint32_t         p_files, p_dirs;
    int              p_multi;         /* OP_PROPS: several items selected */
};

struct explorer {
    int              h;
    int              refs;            /* the window + a running job */
    int              closed;
    char             path[EX_PATH_MAX];
    struct ex_entry *ent;
    uint32_t         n, cap;
    int              sel;             /* focused row (and Shift anchor's partner) */
    int              anchor;
    int32_t          scroll;          /* first pixel row of the list shown */
    char             back[EX_HIST][EX_PATH_MAX];
    int              nback;
    char             fwd[EX_HIST][EX_PATH_MAX];
    int              nfwd;
    app_field_t      addr;
    char             status[200];
    int              hover_btn;       /* toolbar button under the pointer, -1 none */
    int              hover_cmd;       /* command bar button, -1 none */
    int              hover_side;
    int              hover_row;
    uint8_t          prev_buttons;
    uint64_t         last_click_ms;
    int              last_click_row;
    int              drag_thumb;      /* scrollbar drag */
    int32_t          drag_off;
    int              addr_was_focused;
    int              addr_drag;
    int              load_failed;
    int              recycle_full;
    uint32_t         seen_gen;        /* s_fs_gen when last loaded */
    /* rename in place */
    int              ren;             /* row being renamed, -1 none */
    app_field_t      ren_field;
    uint64_t         ren_armed_ms;    /* a second click on the selected row renames */
    /* menus and dialogs */
    app_menu_t       menu;
    app_dialog_t     dlg;
    int              dlg_for_good;    /* DLG_DELETE: permanent */
    struct ex_job   *job;
    uint64_t         job_paint_ms;
};

#define DRIVE_FLAG 0x80

/* What every Explorer window shares: the clipboard, and a counter bumped
 * after each change so other windows reload. Compositor thread only. */
static struct {
    uint32_t n;
    int      cut;
    char   (*p)[FO_PATH_MAX];
} s_clip;
static uint32_t s_fs_gen;

/* ---------------------------------------------------------------- helpers */

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int name_cmp(const char *a, const char *b)
{
    while (*a && lc(*a) == lc(*b)) { a++; b++; }
    return (unsigned char)lc(*a) - (unsigned char)lc(*b);
}

static const char *display_name(const struct explorer *x, const struct ex_entry *e);
static const struct explorer *s_sort_x;     /* the folder being sorted (compositor thread only) */

/* Folders first, then by the name shown (French names for user folders). */
static int ent_less(const struct ex_entry *a, const struct ex_entry *b)
{
    int da = a->type != VFS_FILE, db = b->type != VFS_FILE;
    if (da != db) return da > db;
    return name_cmp(display_name(s_sort_x, a), display_name(s_sort_x, b)) < 0;
}

static void sort_entries(struct ex_entry *e, uint32_t n)
{
    struct ex_entry tmp;
    for (uint32_t gap = n / 2; gap > 0; gap /= 2)            /* Shell sort */
        for (uint32_t i = gap; i < n; i++) {
            memcpy(&tmp, &e[i], sizeof tmp);
            uint32_t j = i;
            while (j >= gap && ent_less(&tmp, &e[j - gap])) {
                memcpy(&e[j], &e[j - gap], sizeof tmp);
                j -= gap;
            }
            memcpy(&e[j], &tmp, sizeof tmp);
        }
}

static const char *ext_of(const char *name)
{
    const char *dot = NULL;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    return dot ? dot + 1 : "";
}

static int ext_is(const char *name, const char *list)
{
    const char *e = ext_of(name);
    uint32_t el = (uint32_t)strlen(e);
    if (!el) return 0;
    while (*list) {
        const char *w = list;
        uint32_t wl = 0;
        while (w[wl] && w[wl] != ' ') wl++;
        if (wl == el) {
            uint32_t i = 0;
            while (i < el && lc(e[i]) == w[i]) i++;
            if (i == el) return 1;
        }
        list = w + wl;
        while (*list == ' ') list++;
    }
    return 0;
}

#define EXT_WEB   "htm html xhtml"
#define EXT_TEXT  "txt md log ini cfg conf json xml csv c h asm py sh bat lua"
#define EXT_IMAGE "png jpg jpeg bmp gif tga ico"
#define EXT_PROG  "exe dll sys efi"

static int is_recycle(const char *path) { return !name_cmp(path, FO_RECYCLE) || !name_cmp(path, FO_RECYCLE "\\"); }

static system_icon_t icon_for(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return ICON_DESKTOP_COMPUTER;
    if (e->type == VFS_DIRECTORY) {
        if (!name_cmp(x->path, "C:\\") && !name_cmp(e->name, "Recycle"))
            return x->recycle_full ? ICON_RECYCLE_BIN_FULL : ICON_RECYCLE_BIN_EMPTY;
        return ICON_FOLDER_CLOSED;
    }
    if (ext_is(e->name, EXT_PROG)) return ICON_EXE_DEFAULT;
    if (ext_is(e->name, "fapp")) return ICON_EXE_DEFAULT;
    if (ext_is(e->name, EXT_TEXT) || ext_is(e->name, EXT_WEB)) return ICON_TEXT_FILE;
    return ICON_FILE_DEFAULT;
}

static const char *type_label(const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return "Disque";
    if (e->type == VFS_DIRECTORY) return "Dossier";
    if (ext_is(e->name, EXT_WEB)) return "Page web";
    if (ext_is(e->name, "lua")) return "Programme Lua";
    if (ext_is(e->name, "fapp")) return "Paquet d'application";
    if (ext_is(e->name, EXT_TEXT)) return "Texte";
    if (ext_is(e->name, EXT_IMAGE)) return "Image";
    if (ext_is(e->name, "exe")) return "Application";
    if (ext_is(e->name, "dll sys")) return "Biblioth\xc3\xa8que";
    return "Fichier";
}

static void fmt_size(uint64_t b, char *out)
{
    static const char *u[] = { "o", "Ko", "Mo", "Go", "To" };
    int i = 0;
    uint64_t whole = b, frac = 0;
    while (whole >= 1024 && i < 4) { frac = (whole % 1024) * 10 / 1024; whole /= 1024; i++; }
    char t[24];
    int n = 0;
    do { t[n++] = (char)('0' + whole % 10); whole /= 10; } while (whole);
    int o = 0;
    while (n) out[o++] = t[--n];
    if (i > 0 && o < 3) { out[o++] = ','; out[o++] = (char)('0' + frac); }
    out[o++] = ' ';
    for (const char *p = u[i]; *p; p++) out[o++] = *p;
    out[o] = 0;
}

static void fmt_count(uint32_t n, const char *one, const char *many, char *out)
{
    char t[12];
    int k = 0, o = 0;
    do { t[k++] = (char)('0' + n % 10); n /= 10; } while (n);
    while (k) out[o++] = t[--k];
    out[o++] = ' ';
    const char *w = (out[0] == '0' || (out[0] == '1' && o == 2)) ? one : many;
    while (*w) out[o++] = *w++;
    out[o] = 0;
}

/* Bounded string building: append s at *o in out (cap). */
static void cat(char *out, uint32_t cap, uint32_t *o, const char *s)
{
    while (*s && *o + 1 < cap) out[(*o)++] = *s++;
    out[*o] = 0;
}

static void set_status(struct explorer *x, const char *s)
{
    uint32_t n = (uint32_t)strlen(s);
    if (n >= sizeof x->status) n = sizeof x->status - 1;
    memcpy(x->status, s, n);
    x->status[n] = 0;
}

/* The user folders keep their Windows names on disk; FarfaOS shows them in
 * French, like Windows does. Display only: paths use the real names. */
static const struct { const char *dir, *real, *shown; } shown_names[] = {
    { "C:\\Users\\Default", "Desktop",    "Bureau" },
    { "C:\\Users\\Default", "Downloads",  "T\xc3\xa9l\xc3\xa9" "chargements" },
    { "C:\\Users\\Default", "Pictures",   "Images" },
    { "C:\\Users\\Default", "Music",      "Musique" },
    { "C:\\Users\\Default", "Videos",     "Vid\xc3\xa9os" },
    { "C:\\Users\\Default", "3D Objects", "Mod\xc3\xa8les 3D" },
    { "C:\\",                "Recycle",    "Corbeille" },
    { "C:\\",                "Users",      "Utilisateurs" },
    { "C:\\",                "Program Files", "Programmes" },
};

static const char *display_name(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type != VFS_DIRECTORY) return e->name;
    for (unsigned i = 0; i < sizeof shown_names / sizeof shown_names[0]; i++)
        if (!name_cmp(x->path, shown_names[i].dir) && !name_cmp(e->name, shown_names[i].real))
            return shown_names[i].shown;
    return e->name;
}

/* A system folder shown under another name: not renamed or deleted here. */
static int is_protected(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return 1;
    if (display_name(x, e) != e->name) return 1;
    if (!name_cmp(x->path, "C:\\") &&
        (!name_cmp(e->name, "Impossible") || !name_cmp(e->name, "EFI") || !name_cmp(e->name, "System")))
        return 1;
    if (!name_cmp(x->path, "C:\\Users") && !name_cmp(e->name, "Default")) return 1;
    return 0;
}

/* ---------------------------------------------------------------- loading */

static void free_entries(struct explorer *x)
{
    for (uint32_t i = 0; i < x->n; i++) { kfree(x->ent[i].origin); x->ent[i].origin = NULL; }
    x->n = 0;
}

static int push(struct explorer *x, const char *name, uint8_t type, uint64_t size)
{
    if (x->n >= EX_ENTRY_MAX) return -1;
    if (x->n == x->cap) {
        uint32_t nc = x->cap ? x->cap * 2 : 64;
        struct ex_entry *ne = kmalloc(nc * sizeof *ne);
        if (!ne) return -1;
        if (x->n) memcpy(ne, x->ent, x->n * sizeof *ne);
        kfree(x->ent);
        x->ent = ne;
        x->cap = nc;
    }
    struct ex_entry *e = &x->ent[x->n++];
    uint32_t l = (uint32_t)strlen(name);
    if (l >= sizeof e->name) l = sizeof e->name - 1;
    memcpy(e->name, name, l);
    e->name[l] = 0;
    e->type = type;
    e->size = size;
    e->selected = 0;
    e->origin = NULL;
    return 0;
}

static uint32_t sel_count(const struct explorer *x)
{
    uint32_t c = 0;
    for (uint32_t i = 0; i < x->n; i++) c += x->ent[i].selected;
    return c;
}

static void select_only(struct explorer *x, int i)
{
    for (uint32_t k = 0; k < x->n; k++) x->ent[k].selected = 0;
    x->sel = i;
    x->anchor = i;
    if (i >= 0 && (uint32_t)i < x->n) x->ent[i].selected = 1;
}

static void select_range(struct explorer *x, int a, int b)
{
    if (a > b) { int t = a; a = b; b = t; }
    for (uint32_t k = 0; k < x->n; k++) x->ent[k].selected = (int)k >= a && (int)k <= b;
}

static void folder_summary(struct explorer *x)
{
    char st[160];
    uint32_t nd = 0;
    for (uint32_t i = 0; i < x->n; i++) if (x->ent[i].type == VFS_DIRECTORY) nd++;
    char a[48], b[48];
    fmt_count(nd, "dossier", "dossiers", a);
    fmt_count(x->n - nd, "fichier", "fichiers", b);
    uint32_t o = 0;
    st[0] = 0;
    cat(st, sizeof st, &o, a);
    cat(st, sizeof st, &o, ", ");
    cat(st, sizeof st, &o, b);
    set_status(x, st);
}

/* The status line for the selection. */
static void selection_status(struct explorer *x)
{
    uint32_t c = sel_count(x);
    if (!c) { folder_summary(x); return; }
    char st[200];
    uint32_t o = 0;
    st[0] = 0;
    if (c == 1 && x->sel >= 0 && x->ent[x->sel].selected) {
        struct ex_entry *e = &x->ent[x->sel];
        cat(st, sizeof st, &o, display_name(x, e));
        if (e->type == VFS_FILE) {
            char sz[24];
            fmt_size(e->size, sz);
            cat(st, sizeof st, &o, " - ");
            cat(st, sizeof st, &o, sz);
        }
        if (e->origin) {
            cat(st, sizeof st, &o, " - vient de ");
            cat(st, sizeof st, &o, e->origin);
        }
    } else {
        char a[48];
        uint64_t total = 0;
            fmt_count(c, "élément sélectionné",
                      "éléments sélectionnés", a);
        cat(st, sizeof st, &o, a);
            for (uint32_t i = 0; i < x->n; i++)
                if (x->ent[i].selected && x->ent[i].type == VFS_FILE)
                    total += x->ent[i].size;
        if (total) {
            char sz[24];
            fmt_size(total, sz);
            cat(st, sizeof st, &o, " - ");
            cat(st, sizeof st, &o, sz);
        }
    }
    set_status(x, st);
}

static void set_title(struct explorer *x)
{
    if (!x->path[0]) { wm_set_title(x->h, "Ce PC - Explorateur de fichiers"); return; }
    const char *last = x->path;
    for (const char *p = x->path; *p; p++) if (*p == '\\' && p[1]) last = p + 1;
    for (unsigned i = 0; i < sizeof shown_names / sizeof shown_names[0]; i++) {
        uint32_t dl = (uint32_t)strlen(shown_names[i].dir);
        uint32_t pl = (uint32_t)(last - x->path);
        uint32_t par = pl > 3 ? pl - 1 : pl;
        if (par == dl && !strncmp(x->path, shown_names[i].dir, dl) && !name_cmp(last, shown_names[i].real)) {
            last = shown_names[i].shown;
            break;
        }
    }
    char title[WM_TITLE_MAX];
    uint32_t tl = (uint32_t)strlen(last);
    if (tl > 30) tl = 30;
    memcpy(title, last, tl);
    memcpy(title + tl, " - Explorateur", 15);
    wm_set_title(x->h, title);
}

/* Read the folder again. `focus`: a name to select afterwards (or NULL). */
static void load_focus(struct explorer *x, const char *focus)
{
    free_entries(x);
    x->sel = -1; x->anchor = -1; x->hover_row = -1; x->load_failed = 0; x->ren = -1;
    x->seen_gen = s_fs_gen;
    x->recycle_full = fo_recycle_has_items();
    if (!x->path[0]) {                                         /* Ce PC */
        for (int d = 'A'; d <= 'Z'; d++) {
            if (!vfs_is_mounted(d)) continue;
            char nm[64];
            nm[0] = d; nm[1] = ':';
            nm[2] = 0;
            struct vfs_node *root = vfs_get_drive_root(d);
            char label[40];
            if (root && vfs_volume_label(root, label, sizeof label) == 0 && label[0]) {
                const char *shown = fo_volume_label_shown(label);
                uint32_t ll = (uint32_t)strlen(shown), o = 2;
                nm[o++] = ' '; nm[o++] = '(';
                if (ll > 40) ll = 40;
                memcpy(nm + o, shown, ll); o += ll;
                nm[o++] = ')'; nm[o] = 0;
            }
            push(x, nm, DRIVE_FLAG, 0);
        }
        app_field_set(&x->addr, "Ce PC");
        set_title(x);
        char st[48];
        fmt_count(x->n, "disque", "disques", st);
        set_status(x, st);
        if (x->n) select_only(x, 0);
        return;
    }
    int recycle = is_recycle(x->path);
    struct vfs_node *dir = vfs_open_listed(x->path);
    x->load_failed = !dir;
    if (!dir) {
        set_status(x, "Impossible d'ouvrir ce dossier.");
    } else {
        struct vfs_dirent *de = kmalloc(sizeof *de);
        if (de) {
            for (uint32_t i = 0; i < 100000 && vfs_readdir_entry(dir, i, de) == VFS_DIR_ENTRY; i++) {
                if (!strcmp(de->name, ".") || !strcmp(de->name, "..") || de->no_file) continue;
                if (recycle && !name_cmp(de->name, fo_base(FO_RECYCLE_IDX))) continue;
                if (push(x, de->name, de->type == VFS_DIRECTORY ? VFS_DIRECTORY : VFS_FILE,
                         de->has_stat ? de->st.size : 0)) break;
            }
            kfree(de);
        }
        vfs_close(dir);
        s_sort_x = x;
        sort_entries(x->ent, x->n);
        if (recycle)
            for (uint32_t i = 0; i < x->n; i++) {
                char o[FO_PATH_MAX];
                if (fo_recycle_origin(x->ent[i].name, o, sizeof o) == 0) {
                    uint32_t l = (uint32_t)strlen(o);
                    x->ent[i].origin = kmalloc(l + 1);
                    if (x->ent[i].origin) memcpy(x->ent[i].origin, o, l + 1);
                }
            }
        folder_summary(x);
    }
    app_field_set(&x->addr, x->path);
    set_title(x);
    int pick = x->n ? 0 : -1;
    if (focus)
        for (uint32_t i = 0; i < x->n; i++)
            if (!name_cmp(x->ent[i].name, focus)) { pick = (int)i; break; }
    if (pick >= 0) select_only(x, pick);
    if (focus && pick >= 0 && name_cmp(x->ent[pick].name, focus) == 0) selection_status(x);
}

static void load(struct explorer *x) { load_focus(x, NULL); }

static void norm_path(char *p)
{
    /* "c:" -> "C:\", forward slashes -> backslashes */
    for (char *q = p; *q; q++) if (*q == '/') *q = '\\';
    if (p[0] >= 'a' && p[0] <= 'z' && p[1] == ':') p[0] = (char)(p[0] - 32);
    if (p[0] && p[1] == ':' && p[2] == 0) { p[2] = '\\'; p[3] = 0; }
}

static void go(struct explorer *x, const char *path, int record)
{
    if (record) {
        if (x->nback == EX_HIST) { memmove(x->back[0], x->back[1], (EX_HIST - 1) * EX_PATH_MAX); x->nback--; }
        memcpy(x->back[x->nback++], x->path, EX_PATH_MAX);
        x->nfwd = 0;
    }
    uint32_t l = (uint32_t)strlen(path);
    if (l >= EX_PATH_MAX - 2) return;
    memcpy(x->path, path, l + 1);
    norm_path(x->path);
    load(x);
    appwin_invalidate(x->h);
}

static void go_back(struct explorer *x)
{
    if (!x->nback) return;
    if (x->nfwd < EX_HIST) memcpy(x->fwd[x->nfwd++], x->path, EX_PATH_MAX);
    char p[EX_PATH_MAX];
    memcpy(p, x->back[--x->nback], EX_PATH_MAX);
    go(x, p, 0);
}

static void go_fwd(struct explorer *x)
{
    if (!x->nfwd) return;
    if (x->nback < EX_HIST) memcpy(x->back[x->nback++], x->path, EX_PATH_MAX);
    char p[EX_PATH_MAX];
    memcpy(p, x->fwd[--x->nfwd], EX_PATH_MAX);
    go(x, p, 0);
}

static void go_up(struct explorer *x)
{
    if (!x->path[0]) return;
    char p[EX_PATH_MAX], from[VFS_MAX_NAME];
    uint32_t l = (uint32_t)strlen(x->path);
    if (l <= 3) { go(x, "", 1); return; }                      /* "C:\" -> Ce PC */
    const char *b = fo_base(x->path);
    uint32_t bl = (uint32_t)strlen(b);
    if (bl >= sizeof from) bl = sizeof from - 1;
    memcpy(from, b, bl);
    from[bl] = 0;
    if (from[bl ? bl - 1 : 0] == '\\') from[bl - 1] = 0;
    fo_parent(x->path, p);
    go(x, p, 1);
    load_focus(x, from);                                       /* the folder we came from */
}

static void child_path(const struct explorer *x, const struct ex_entry *e, char *out)
{
    if (e->type & DRIVE_FLAG) { out[0] = e->name[0]; out[1] = ':'; out[2] = '\\'; out[3] = 0; return; }
    if (fo_join(x->path, e->name, out)) out[0] = 0;
}

static void open_entry(struct explorer *x, int i)
{
    if (i < 0 || (uint32_t)i >= x->n) return;
    struct ex_entry *e = &x->ent[i];
    char p[EX_PATH_MAX];
    child_path(x, e, p);
    if (!p[0]) return;
    if (e->type != VFS_FILE) { go(x, p, 1); return; }
    if (is_recycle(x->path)) {
        set_status(x, "Restaurez d'abord ce fichier pour l'ouvrir.");
        appwin_invalidate(x->h);
        return;
    }
    app_recent_add(p);
    if (ext_is(e->name, "lua")) { atelier_open(p); return; }
    if (ext_is(e->name, "fapp")) { fapp_open_file(p); return; }
    if (ext_is(e->name, EXT_TEXT)) { notepad_open(p); return; }
    if (ext_is(e->name, "png jpg jpeg bmp gif tga")) { imageview_open(p); return; }
    if (ext_is(e->name, EXT_WEB)) {
        char url[EX_PATH_MAX + 8];
        memcpy(url, "file:", 5);
        memcpy(url + 5, p, strlen(p) + 1);
        browser_open(url);
        return;
    }
    set_status(x, "Aucune application de FarfaOS ne sait encore ouvrir ce type de fichier "
                  "(clic droit : Ouvrir avec le Bloc-notes).");
    appwin_invalidate(x->h);
}

/* ------------------------------------------------------------------ geometry */

static int list_h(int h) { return (int)appwin_client_h(h) - EX_TOP - EX_HEAD_H - EX_STATUS_H; }
static int content_h(const struct explorer *x) { return (int)x->n * EX_ROW_H; }

static void clamp_scroll(struct explorer *x)
{
    int max = content_h(x) - list_h(x->h);
    if (max < 0) max = 0;
    if (x->scroll > max) x->scroll = max;
    if (x->scroll < 0) x->scroll = 0;
}

static void ensure_visible(struct explorer *x)
{
    if (x->sel < 0) return;
    int top = x->sel * EX_ROW_H, lh = list_h(x->h);
    if (top < x->scroll) x->scroll = top;
    if (top + EX_ROW_H > x->scroll + lh) x->scroll = top + EX_ROW_H - lh;
    clamp_scroll(x);
}

/* columns, relative to the list's left edge */
static int col_size(int lw) { return lw - 260; }
static int col_type(int lw) { return lw - 140; }

/* side panel entries */
struct side_item { const char *label; const char *path; system_icon_t icon; };
static const struct side_item side[] = {
    { "Ce PC",            "",                                   ICON_DESKTOP_COMPUTER },
    { "Bureau",           "C:\\Users\\Default\\Desktop",        ICON_FOLDER_CLOSED },
    { "Documents",        "C:\\Users\\Default\\Documents",      ICON_FOLDER_CLOSED },
    { "T\xc3\xa9l\xc3\xa9" "chargements", "C:\\Users\\Default\\Downloads", ICON_DOWNLOAD },
    { "Images",           "C:\\Users\\Default\\Pictures",       ICON_FOLDER_CLOSED },
    { "Musique",          "C:\\Users\\Default\\Music",          ICON_FOLDER_CLOSED },
    { "Vid\xc3\xa9os",      "C:\\Users\\Default\\Videos",         ICON_FOLDER_CLOSED },
    { "Mod\xc3\xa8les 3D",  "C:\\Users\\Default\\3D Objects",     ICON_FOLDER_CLOSED },
    { "Corbeille",        "C:\\Recycle",                        ICON_RECYCLE_BIN_EMPTY },
    { "Disque C:",        "C:\\",                               ICON_DESKTOP_COMPUTER },
};
#define SIDE_N ((int)(sizeof side / sizeof side[0]))
#define SIDE_ROW 32

/* Make the user folders that an older disk image does not have yet. */
static void ensure_user_folders(void)
{
    static int done;
    if (done) return;
    done = 1;
    if (vfs_mkdir_listed("C:\\Users") || vfs_mkdir_listed("C:\\Users\\Default")) return;
    for (int i = 0; i < SIDE_N; i++)
        if (!strncmp(side[i].path, "C:\\Users\\Default\\", 17))
            (void)vfs_mkdir_listed(side[i].path);
    (void)vfs_mkdir_listed(FO_RECYCLE);
}

/* ------------------------------------------------------------ command bar */

struct cmd_btn { int id; const char *label; int icon; int enabled; int sep; int32_t x, w; };
#define CMD_MAX 8

static int busy(const struct explorer *x) { return x->job != NULL; }

/* What the selection allows. */
static int can(const struct explorer *x, int cmd)
{
    uint32_t c = sel_count(x);
    int real = x->path[0] != 0 && !x->load_failed;
    int rec = real && is_recycle(x->path);
    int prot = 0;
    for (uint32_t i = 0; i < x->n; i++) if (x->ent[i].selected && is_protected(x, &x->ent[i])) prot = 1;
    if (busy(x) && cmd != CMD_OPEN && cmd != CMD_PROPS && cmd != CMD_SELALL && cmd != CMD_REFRESH) return 0;
    switch (cmd) {
    case CMD_NEWDIR:
    case CMD_NEWMENU:
    case CMD_NEWTXT:
    case CMD_NEWHTML: return real && !rec;
    case CMD_EDIT:    return real && !rec && c == 1 && x->sel >= 0 && x->ent[x->sel].type == VFS_FILE &&
                             !ext_is(x->ent[x->sel].name, EXT_PROG " " EXT_IMAGE);
    case CMD_CUT:     return real && !rec && c && !prot;
    case CMD_COPY:    return real && !rec && c && !(x->ent[0].type & DRIVE_FLAG);
    case CMD_PASTE:   return real && !rec && s_clip.n;
    case CMD_RENAME:  return real && !rec && c == 1 && !prot;
    case CMD_DELETE:
    case CMD_DELETE_FOR_GOOD: return real && c && !prot;
    case CMD_RESTORE: return rec && c;
    case CMD_EMPTY:   return rec && x->n;
    case CMD_OPEN:    return c == 1;
    case CMD_PROPS:   return real || c;
    case CMD_SELALL:  return x->n != 0;
    case CMD_REFRESH: return 1;
    case CMD_COPYPATH: return c != 0 || real;
    case CMD_WALLPAPER: return real && !rec && c == 1 && x->sel >= 0 && x->ent[x->sel].type == VFS_FILE &&
                               ext_is(x->ent[x->sel].name, "jpg jpeg png bmp");
    default:          return 0;
    }
}

static int cmd_layout(const struct explorer *x, int W, struct cmd_btn *b)
{
    int n = 0;
    if (x->path[0] && is_recycle(x->path)) {
        b[n++] = (struct cmd_btn){ CMD_RESTORE, "Restaurer", APP_ICON(ICON_UNDO), 0, 0, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_DELETE, "Supprimer", APP_ICON(ICON_DELETE), 0, 0, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_EMPTY, "Vider la corbeille", APP_ICON(ICON_DELETE), 0, 1, 0, 0 };
    } else {
        b[n++] = (struct cmd_btn){ CMD_NEWMENU, "Nouveau", APP_ICON(ICON_ADD), 0, 0, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_CUT, "Couper", APP_ICON(ICON_CUT), 0, 1, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_COPY, "Copier", APP_ICON(ICON_COPY), 0, 0, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_PASTE, "Coller", APP_ICON(ICON_PASTE), 0, 0, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_RENAME, "Renommer", 0, 0, 1, 0, 0 };
        b[n++] = (struct cmd_btn){ CMD_DELETE, "Supprimer", APP_ICON(ICON_DELETE), 0, 0, 0, 0 };
    }
    /* widths: icon + label, or the icon alone when the window is narrow */
    int total = 0;
    for (int i = 0; i < n; i++) total += app_text_w(b[i].label, 14, 0) + (b[i].icon ? 40 : 20) + (b[i].sep ? 13 : 0);
    int compact = total > W - 16;
    int32_t cx = 8;
    for (int i = 0; i < n; i++) {
        b[i].enabled = can(x, b[i].id);
        if (b[i].sep) cx += 13;
        if (compact && b[i].icon) { b[i].w = 34; b[i].label = NULL; }
        else b[i].w = app_text_w(b[i].label, 14, 0) + (b[i].icon ? 40 : 20);
        b[i].x = cx;
        cx += b[i].w + 2;
    }
    return n;
}

#define CMD_Y (EX_TOOL_H + 5)
#define CMD_BH 32

/* ------------------------------------------------------------------- paint */

static void ex_paint(int h, void *ctx)
{
    struct explorer *x = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    app_fill(&c, 0, 0, W, H, AW_BG);

    /* toolbar */
    app_fill(&c, 0, 0, W, EX_TOP, AW_SIDE);
    static const system_icon_t tb_icons[4] = { ICON_BACK, ICON_FORWARD, ICON_UP, ICON_REFRESH };
    int tb_on[4] = { x->nback > 0, x->nfwd > 0, x->path[0] != 0, 1 };
    for (int i = 0; i < 4; i++)
        app_button(&c, 8 + i * 34, 8, 30, 28, tb_icons[i], NULL, x->hover_btn == i, tb_on[i]);
    app_field_paint(&c, &x->addr, 148, 8, W - 160, 28, NULL);

    /* command bar */
    struct cmd_btn b[CMD_MAX];
    int nb = cmd_layout(x, W, b);
    for (int i = 0; i < nb; i++) {
        if (b[i].sep) app_fill(&c, b[i].x - 8, CMD_Y + 6, 1, CMD_BH - 12, AW_BORDER);
        int hov = x->hover_cmd == i && b[i].enabled;
        if (hov) app_round(&c, b[i].x, CMD_Y, b[i].w, CMD_BH, 4, AW_HOVER);
        uint32_t col = b[i].enabled ? AW_TEXT : 0xFF5A5A5Au;
        int32_t tx = b[i].x + 10;
        if (b[i].icon) {
            icon_bitmap_t *bm = icon_get_colored((system_icon_t)(b[i].icon - 1), 16,
                                                     b[i].enabled ? (b[i].id == CMD_DELETE ||
                                                     b[i].id == CMD_EMPTY ? 0xFFFF8A80u : AW_ACCENT) : col);
            if (bm) icon_draw(&c.s, bm, b[i].label ? tx : b[i].x + 9, CMD_Y + 8);
            tx += 24;
        }
        if (b[i].label) app_text(&c, tx, CMD_Y + (CMD_BH - app_text_h(14, 0)) / 2 + 1, b[i].label, 14, 0, col);
    }
    if (s_clip.n && x->path[0] && !is_recycle(x->path)) {
        char t[64];
        fmt_count(s_clip.n, s_clip.cut ? "\xc3\xa9l\xc3\xa9ment coup\xc3\xa9" : "\xc3\xa9l\xc3\xa9ment copi\xc3\xa9",
                  s_clip.cut ? "\xc3\xa9l\xc3\xa9ments coup\xc3\xa9s" : "\xc3\xa9l\xc3\xa9ments copi\xc3\xa9s", t);
        int tw = app_text_w(t, 12, 0);
        int32_t last = nb ? b[nb - 1].x + b[nb - 1].w + 16 : 0;
        if (W - 14 - tw > last) app_text(&c, W - 14 - tw, CMD_Y + 9, t, 12, 0, AW_TEXT3);
    }
    app_fill(&c, 0, EX_TOP - 1, W, 1, AW_BORDER);

    /* side panel */
    app_fill(&c, 0, EX_TOP, EX_SIDE_W, H - EX_TOP - EX_STATUS_H, AW_SIDE);
    for (int i = 0; i < SIDE_N; i++) {
        int y = EX_TOP + 8 + i * SIDE_ROW;
        int active = !name_cmp(side[i].path, x->path);
        if (active) app_round(&c, 6, y, EX_SIDE_W - 12, SIDE_ROW - 2, 4, AW_SEL);
        else if (x->hover_side == i) app_round(&c, 6, y, EX_SIDE_W - 12, SIDE_ROW - 2, 4, AW_HOVER);
        system_icon_t ic = side[i].icon;
        if (ic == ICON_RECYCLE_BIN_EMPTY && x->recycle_full) ic = ICON_RECYCLE_BIN_FULL;
        app_icon(&c, ic, 16, 16, y + 7);
        app_text_fit(&c, 42, y + 7, EX_SIDE_W - 50, side[i].label, 14, 0, AW_TEXT);
    }
    app_fill(&c, EX_SIDE_W, EX_TOP, 1, H - EX_TOP - EX_STATUS_H, AW_BORDER);

    /* header */
    int lx = EX_SIDE_W + 1, lw = W - lx;
    int rec = x->path[0] && is_recycle(x->path);
    app_fill(&c, lx, EX_TOP, lw, EX_HEAD_H, AW_BG);
    app_text(&c, lx + 40, EX_TOP + 6, "Nom", 13, 0, AW_TEXT3);
    if (x->path[0]) app_text(&c, lx + col_size(lw), EX_TOP + 6, "Taille", 13, 0, AW_TEXT3);
    app_text(&c, lx + col_type(lw), EX_TOP + 6, rec ? "Vient de" : "Type", 13, 0, AW_TEXT3);
    app_fill(&c, lx, EX_TOP + EX_HEAD_H - 1, lw, 1, AW_BORDER);

    /* rows (clipped) */
    app_canvas_t lc_;
    int ly = EX_TOP + EX_HEAD_H, lh = list_h(h);
    if (!app_canvas_sub(&c, lx, ly, (uint32_t)lw, (uint32_t)(lh > 0 ? lh : 1), &lc_)) {
        int first = x->scroll / EX_ROW_H;
        for (int i = first; i < (int)x->n; i++) {
            int y = i * EX_ROW_H - x->scroll;
            if (y >= lh) break;
            struct ex_entry *e = &x->ent[i];
            if (e->selected) app_round(&lc_, 4, y + 1, lw - 18, EX_ROW_H - 2, 4, AW_SEL);
            else if (i == x->hover_row) app_round(&lc_, 4, y + 1, lw - 18, EX_ROW_H - 2, 4, AW_HOVER);
            if (i == x->sel && !e->selected) app_frame(&lc_, 4, y + 1, lw - 18, EX_ROW_H - 2, AW_BORDER);
            /* a cut item is drawn faded until it is pasted */
            int faded = 0;
            if (s_clip.cut && s_clip.n) {
                char p[EX_PATH_MAX];
                child_path(x, e, p);
                for (uint32_t k = 0; k < s_clip.n && !faded; k++) faded = !name_cmp(s_clip.p[k], p);
            }
            app_icon(&lc_, icon_for(x, e), 16, 14, y + 6);
            if (faded) app_fill(&lc_, 14, y + 6, 16, 16, 0x90202020u);
            if (i != x->ren)
                app_text_fit(&lc_, 40, y + 6, col_size(lw) - 50, display_name(x, e), 14, 0, faded ? AW_TEXT3 : AW_TEXT);
            if (e->type == VFS_FILE) {
                char sz[24];
                fmt_size(e->size, sz);
                app_text(&lc_, col_size(lw), y + 6, sz, 13, 0, AW_TEXT2);
            }
            if (e->origin) {
                char par[EX_PATH_MAX];
                fo_parent(e->origin, par);
                app_text_fit(&lc_, col_type(lw), y + 6, 130, par, 13, 0, AW_TEXT2);
            } else {
                app_text(&lc_, col_type(lw), y + 6, type_label(e), 13, 0, AW_TEXT2);
            }
        }
        if (x->ren >= 0 && x->ren < (int)x->n) {
            int y = x->ren * EX_ROW_H - x->scroll;
            app_field_paint(&lc_, &x->ren_field, 36, y + 2, col_size(lw) - 44, EX_ROW_H - 4, NULL);
        }
        if (!x->n)
            app_text(&lc_, 40, 20, x->load_failed ? "Ce dossier n'existe pas ou ne peut pas \xc3\xaatre lu." :
                     rec ? "La corbeille est vide." :
                     x->path[0] ? "Ce dossier est vide." : "Aucun disque.", 14, 0, AW_TEXT3);
        /* scrollbar */
        int ch = content_h(x);
        if (ch > lh && lh > 20) {
            int th = lh * lh / ch;
            if (th < 24) th = 24;
            int ty = (lh - th) * x->scroll / (ch - lh);
            app_round(&lc_, lw - 10, ty + 2, 6, th - 4, 3, 0x60FFFFFFu);
        }
    }

    /* status bar (with a progress line while a job runs) */
    app_fill(&c, 0, H - EX_STATUS_H, W, EX_STATUS_H, AW_SIDE);
    app_fill(&c, 0, H - EX_STATUS_H, W, 1, AW_BORDER);
    if (x->job) {
        char st[160];
        uint32_t o = 0;
        static const char *verb[] = { "Copie", "D\xc3\xa9placement", "Mise \xc3\xa0 la corbeille",
                                      "Suppression", "Restauration", "Vidage de la corbeille" };
        char a[48], sz[24];
        st[0] = 0;
        cat(st, sizeof st, &o, verb[x->job->op]);
        cat(st, sizeof st, &o, "\xe2\x80\xa6 ");
        fmt_count(x->job->pr.items, "\xc3\xa9l\xc3\xa9ment", "\xc3\xa9l\xc3\xa9ments", a);
        cat(st, sizeof st, &o, a);
        if (x->job->pr.bytes) {
            fmt_size(x->job->pr.bytes, sz);
            cat(st, sizeof st, &o, ", ");
            cat(st, sizeof st, &o, sz);
        }
        app_text_fit(&c, 12, H - EX_STATUS_H + 5, W - 24, st, 13, 0, AW_ACCENT);
        int pw = 120, px = W - pw - 14, phase = (int)((app_now_ms() / 8) % (uint64_t)(pw + 40)) - 40;
        app_round(&c, px, H - EX_STATUS_H + 11, pw, 4, 2, 0x30FFFFFFu);
        int s0 = phase < 0 ? 0 : phase, s1 = phase + 40 > pw ? pw : phase + 40;
        if (s1 > s0) app_round(&c, px + s0, H - EX_STATUS_H + 11, s1 - s0, 4, 2, AW_ACCENT);
    } else {
        app_text_fit(&c, 12, H - EX_STATUS_H + 5, W - 24, x->status, 13, 0, AW_TEXT2);
    }

    app_menu_paint(&c, &x->menu);
    app_dialog_paint(&c, &x->dlg);
}

/* --------------------------------------------------------------- the jobs */

static void put_ref(struct explorer *x)
{
    if (__atomic_sub_fetch(&x->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        free_entries(x);
        kfree(x->ent);
        kfree(x);
    }
}

/* OP_PROPS worker side: recursive size and counts of one path. */
static void props_walk(struct ex_job *j, const char *path, int depth)
{
    struct vfs_stat st;
    if (j->pr.cancel || depth > 32) return;
    if (vfs_stat(path, &st)) return;
    if (st.type != VFS_DIRECTORY) { j->p_bytes += st.size; j->p_files++; return; }
    struct vfs_node *d = vfs_open_listed(path);
    if (!d) return;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!de) { vfs_close(d); return; }
    for (uint32_t i = 0; i < 100000 && !j->pr.cancel &&
                        vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..") || de->no_file) continue;
        char child[FO_PATH_MAX];
        if (fo_join(path, de->name, child)) continue;
        if (de->type == VFS_DIRECTORY) {
            j->p_dirs++;
            props_walk(j, child, depth + 1);
        } else {
            struct vfs_stat cst;
            if (vfs_stat(child, &cst) == 0) { j->p_bytes += cst.size; j->p_files++; }
        }
    }
    kfree(de);
    vfs_close(d);
}

static void props_root(struct ex_job *j, const char *path)
{
    /* the selected item itself is not counted in p_files/p_dirs */
    struct vfs_stat st;
    if (vfs_stat(path, &st)) return;
    if (st.type != VFS_DIRECTORY) { j->p_bytes += st.size; j->p_files++; return; }
    props_walk(j, path, 1);
}

static void job_main(void *arg)
{
    struct ex_job *j = arg;
    for (uint32_t i = 0; i < (j->op == OP_EMPTY ? 1 : j->n); i++) {
        if (j->pr.cancel) break;
        int rc;
        switch (j->op) {
        case OP_COPY:    rc = fo_copy_into(j->paths[i], j->dst, NULL, &j->pr); break;
        case OP_MOVE:    rc = fo_move_into(j->paths[i], j->dst, &j->pr); break;
        case OP_RECYCLE: rc = fo_recycle(j->paths[i], &j->pr); break;
        case OP_DELETE:  rc = fo_delete(j->paths[i], &j->pr); break;
        case OP_RESTORE: rc = fo_restore(fo_base(j->paths[i]), &j->pr); break;
        case OP_PROPS:   props_root(j, j->paths[i]); rc = 0; break;
        default:         rc = fo_empty_recycle(&j->pr); break;
        }
        if (rc && rc != -ECANCELED) {
            if (!j->failed) j->first_err = rc;
            j->failed++;
        }
    }
    struct explorer *x = j->x;
    if (__atomic_exchange_n(&j->handoff, 1, __ATOMIC_ACQ_REL)) {   /* the window is gone */
        kfree(j->paths);
        kfree(j);
    } else {
        __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);   /* the window frees it; j is not touched after */
        appwin_invalidate(x->h);                            /* so its tick runs and sees it */
    }
    put_ref(x);
}

/* Start a job on the given paths (copied). The window keeps one job at a time. */
static void start_job(struct explorer *x, int op, char (*paths)[FO_PATH_MAX], uint32_t n, const char *dst)
{
    if (x->job) return;
    struct ex_job *j = kmalloc_zeroed(sizeof *j);
    if (!j) return;
    if (n) {
        j->paths = kmalloc(n * FO_PATH_MAX);
        if (!j->paths) { kfree(j); return; }
        memcpy(j->paths, paths, n * FO_PATH_MAX);
    }
    j->x = x; j->op = op; j->n = n;
    if (dst) memcpy(j->dst, dst, strlen(dst) + 1);
    x->job = j;
    __atomic_add_fetch(&x->refs, 1, __ATOMIC_ACQ_REL);
    if (kthread_create_detached(job_main, j, 65536u) < 0) {
        __atomic_sub_fetch(&x->refs, 1, __ATOMIC_ACQ_REL);
        x->job = NULL;
        kfree(j->paths);
        kfree(j);
        set_status(x, "Impossible de lancer l'op\xc3\xa9ration.");
    }
    appwin_invalidate(x->h);
}

static const char *err_text(int rc)
{
    switch (rc) {
    case -EEXIST: return "un \xc3\xa9l\xc3\xa9ment porte d\xc3\xa9j\xc3\xa0 ce nom";
    case -EINVAL: return "un dossier ne peut pas aller dans lui-m\xc3\xaame";
    case -ENOENT: return "l'\xc3\xa9l\xc3\xa9ment n'existe plus (ou son emplacement d'origine est inconnu)";
    case -ENOMEM: return "m\xc3\xa9moire insuffisante";
    case -ELOOP:  return "dossiers trop imbriqu\xc3\xa9s";
    case -EFBIG:  return "fichier trop gros (4 Go au plus)";
    default:      return "le disque a refus\xc3\xa9 l'op\xc3\xa9ration (lecture seule ?)";
    }
}

/* OP_PROPS finished: write the totals into the open Propriétés dialog. */
static void props_fill_result(struct explorer *x, struct ex_job *j)
{
    if (!x->dlg.open || x->dlg.id != DLG_PROPS) return;
    char sz[24];
    fmt_size(j->p_bytes, sz);
    char *tp = strstr(x->dlg.text, j->p_multi ? "\nTaille totale : calcul" : "\nTaille : calcul");
    if (!tp) return;
    uint32_t o = (uint32_t)(tp - x->dlg.text);
    if (j->p_multi) {
        cat(x->dlg.text, sizeof x->dlg.text, &o, "\nTaille totale : ");
        cat(x->dlg.text, sizeof x->dlg.text, &o, sz);
        cat(x->dlg.text, sizeof x->dlg.text, &o, " (contenu des dossiers inclus)");
    } else {
        char a[48], b[48];
        fmt_count(j->p_files, "fichier", "fichiers", a);
        fmt_count(j->p_dirs, "dossier", "dossiers", b);
        cat(x->dlg.text, sizeof x->dlg.text, &o, "\nTaille : ");
        cat(x->dlg.text, sizeof x->dlg.text, &o, sz);
        cat(x->dlg.text, sizeof x->dlg.text, &o, "\nContenu : ");
        cat(x->dlg.text, sizeof x->dlg.text, &o, a);
        cat(x->dlg.text, sizeof x->dlg.text, &o, ", ");
        cat(x->dlg.text, sizeof x->dlg.text, &o, b);
    }
}

static void props_unavailable(struct explorer *x, int multi)
{
    char *tp = strstr(x->dlg.text, multi ? "\nTaille totale : calcul" : "\nTaille : calcul");
    if (!tp) return;
    uint32_t o = (uint32_t)(tp - x->dlg.text);
    cat(x->dlg.text, sizeof x->dlg.text, &o,
        multi ? "\nTaille totale : calcul impossible pendant l'op\xc3\xa9ration en cours"
              : "\nTaille : calcul impossible pendant l'op\xc3\xa9ration en cours");
}

static uint32_t selected_paths(struct explorer *x, char (**out)[FO_PATH_MAX]);

static void props_kick(struct explorer *x, int multi)
{
    char (*p)[FO_PATH_MAX];
    uint32_t n = selected_paths(x, &p);
    if (!n) return;
    start_job(x, OP_PROPS, p, n, NULL);
    kfree(p);
    if (x->job) x->job->p_multi = multi;
}

static void job_finish(struct explorer *x)
{
    struct ex_job *j = x->job;
    x->job = NULL;
    if (j->op == OP_PROPS) {   /* read-only: fill the dialog, no reload */
        props_fill_result(x, j);
        kfree(j->paths);
        kfree(j);
        appwin_invalidate(x->h);
        return;
    }
    char st[200];
    uint32_t o = 0;
    st[0] = 0;
    if (j->failed) {
        char a[48];
        fmt_count((uint32_t)j->failed, "\xc3\xa9l\xc3\xa9ment n'a pas pu \xc3\xaatre trait\xc3\xa9",
                  "\xc3\xa9l\xc3\xa9ments n'ont pas pu \xc3\xaatre trait\xc3\xa9s", a);
        cat(st, sizeof st, &o, a);
        cat(st, sizeof st, &o, " : ");
        cat(st, sizeof st, &o, err_text(j->first_err));
    }
    if (j->op == OP_MOVE && !j->failed) {             /* a cut is pasted once */
        kfree(s_clip.p);
        s_clip.p = NULL; s_clip.n = 0; s_clip.cut = 0;
    }
    /* select what was pasted when it is a single item */
    char focus[VFS_MAX_NAME];
    focus[0] = 0;
    if ((j->op == OP_MOVE || j->op == OP_COPY) && j->n == 1 && !j->failed) {
        const char *b = fo_base(j->paths[0]);
        uint32_t bl = (uint32_t)strlen(b);
        if (bl < sizeof focus) memcpy(focus, b, bl + 1);
        if (j->op == OP_COPY) focus[0] = 0;              /* the copy may have another name */
    }
    kfree(j->paths);
    kfree(j);
    s_fs_gen++;
    load_focus(x, focus[0] ? focus : NULL);
    if (st[0]) set_status(x, st);
    appwin_invalidate(x->h);
}

static void ex_tick(int h, void *ctx)
{
    struct explorer *x = ctx;
    if (x->job) {
        if (__atomic_load_n(&x->job->done, __ATOMIC_ACQUIRE)) { job_finish(x); return; }
        if (app_now_ms() - x->job_paint_ms > 150) {
            x->job_paint_ms = app_now_ms();
            appwin_invalidate(h);                            /* the progress line */
        } else {
            wm_mark_dirty_internal();                        /* keep the frames (and this tick) coming */
        }
        return;
    }
    if (x->seen_gen != s_fs_gen && x->ren < 0 && !x->dlg.open) {
        /* another window changed a folder: read ours again, keep the focus */
        char focus[VFS_MAX_NAME];
        focus[0] = 0;
        if (x->sel >= 0 && (uint32_t)x->sel < x->n) memcpy(focus, x->ent[x->sel].name, sizeof focus);
        load_focus(x, focus[0] ? focus : NULL);
        appwin_invalidate(h);
    }
}

/* The selected paths (heap array) and their count. */
static uint32_t selected_paths(struct explorer *x, char (**out)[FO_PATH_MAX])
{
    uint32_t c = sel_count(x), k = 0;
    *out = NULL;
    if (!c) return 0;
    *out = kmalloc(c * FO_PATH_MAX);
    if (!*out) return 0;
    for (uint32_t i = 0; i < x->n; i++)
        if (x->ent[i].selected) child_path(x, &x->ent[i], (*out)[k++]);
    return k;
}

/* ------------------------------------------------------------ the commands */

static void start_rename(struct explorer *x, int i)
{
    if (i < 0 || (uint32_t)i >= x->n || is_protected(x, &x->ent[i]) || is_recycle(x->path)) return;
    x->ren = i;
    x->sel = i;
    app_field_set(&x->ren_field, x->ent[i].name);
    x->ren_field.focused = 1;
    /* the name is selected without its extension, as in Windows */
    {
        app_field_t *f = &x->ren_field;
        uint32_t stem = f->len;
        if (x->ent[i].type == VFS_FILE)
            for (uint32_t k = f->len; k > 1; k--) if (f->text[k - 1] == '.') { stem = k - 1; break; }
        f->select_all = 0;
        f->anchor = 0; f->caret = stem; f->has_sel = stem > 0;
    }
    ensure_visible(x);
}

static void commit_rename(struct explorer *x)
{
    int i = x->ren;
    x->ren = -1;
    if (i < 0 || (uint32_t)i >= x->n) return;
    char name[VFS_MAX_NAME];
    uint32_t l = x->ren_field.len < sizeof name - 1 ? x->ren_field.len : sizeof name - 1;
    memcpy(name, x->ren_field.text, l);
    name[l] = 0;
    while (l && name[l - 1] == ' ') name[--l] = 0;            /* trailing spaces */
    if (!strcmp(name, x->ent[i].name)) return;
    if (!fo_valid_name(name)) {
        set_status(x, "Nom refus\xc3\xa9 : il ne peut pas \xc3\xaatre vide ni contenir \\ / : * ? \" < > |");
        return;
    }
    char p[EX_PATH_MAX];
    child_path(x, &x->ent[i], p);
    int rc = fo_rename(p, name);
    if (rc) {
        char st[200];
        uint32_t o = 0;
        st[0] = 0;
        cat(st, sizeof st, &o, "Impossible de renommer : ");
        cat(st, sizeof st, &o, err_text(rc));
        set_status(x, st);
        return;
    }
    s_fs_gen++;
    load_focus(x, name);
}

static void set_clip(struct explorer *x, int cut)
{
    char (*p)[FO_PATH_MAX];
    uint32_t n = selected_paths(x, &p);
    if (!n) return;
    kfree(s_clip.p);
    s_clip.p = p; s_clip.n = n; s_clip.cut = cut;
    char st[96];
    fmt_count(n, cut ? "\xc3\xa9l\xc3\xa9ment coup\xc3\xa9 : collez-le dans un autre dossier" :
                       "\xc3\xa9l\xc3\xa9ment copi\xc3\xa9",
              cut ? "\xc3\xa9l\xc3\xa9ments coup\xc3\xa9s : collez-les dans un autre dossier" :
                    "\xc3\xa9l\xc3\xa9ments copi\xc3\xa9s", st);
    set_status(x, st);
}

static void show_props(struct explorer *x)
{
    char t[320];
    uint32_t o = 0;
    int need_walk = 0, multi = 0;
    t[0] = 0;
    uint32_t c = sel_count(x);
    const char *title = "Propri\xc3\xa9t\xc3\xa9s";
    if (c == 1 && x->sel >= 0) {
        struct ex_entry *e = &x->ent[x->sel];
        char p[EX_PATH_MAX];
        child_path(x, e, p);
        title = display_name(x, e);
        cat(t, sizeof t, &o, "Type : ");
        cat(t, sizeof t, &o, type_label(e));
        cat(t, sizeof t, &o, "\nEmplacement : ");
        cat(t, sizeof t, &o, x->path[0] ? x->path : "Ce PC");
        if (e->origin) { cat(t, sizeof t, &o, "\nVient de : "); cat(t, sizeof t, &o, e->origin); }
        if (e->type == VFS_FILE) {
            char sz[24];
            fmt_size(e->size, sz);
            cat(t, sizeof t, &o, "\nTaille : ");
            cat(t, sizeof t, &o, sz);
        } else if (e->type == VFS_DIRECTORY) {
            need_walk = 1;   /* recursive size, computed on the job worker */
            cat(t, sizeof t, &o, "\nTaille : calcul\xe2\x80\xa6");
            cat(t, sizeof t, &o, "\nContenu : calcul\xe2\x80\xa6");
        } else {
            struct vfs_node *root = vfs_get_drive_root(e->name[0]);
            struct vfs_volume_info vi;
            if (root && vfs_volume_info(root, &vi, VFS_VOLINFO_SIZE) == 0 && vi.total_units) {
                char a[24], b2[24];
                uint64_t ub = (uint64_t)vi.sectors_per_unit * vi.bytes_per_sector;
                fmt_size(vi.total_units * ub, a);
                fmt_size(vi.free_units * ub, b2);
                cat(t, sizeof t, &o, "\nCapacit\xc3\xa9 : "); cat(t, sizeof t, &o, a);
                cat(t, sizeof t, &o, "\nLibre : "); cat(t, sizeof t, &o, b2);
            }
        }
    } else if (c > 1) {
        uint64_t total = 0;
        uint32_t nd = 0;
        for (uint32_t i = 0; i < x->n; i++)
            if (x->ent[i].selected) { if (x->ent[i].type == VFS_FILE) total += x->ent[i].size; else nd++; }
        char a[48], sz[24];
        fmt_count(c, "\xc3\xa9l\xc3\xa9ment", "\xc3\xa9l\xc3\xa9ments", a);
        cat(t, sizeof t, &o, a);
        cat(t, sizeof t, &o, " s\xc3\xa9lectionn\xc3\xa9s");
        fmt_count(nd, "dossier", "dossiers", a);
        cat(t, sizeof t, &o, " (dont "); cat(t, sizeof t, &o, a); cat(t, sizeof t, &o, ")");
        if (nd) {
            need_walk = 1;
            multi = 1;
            cat(t, sizeof t, &o, "\nTaille totale : calcul\xe2\x80\xa6");
        } else {
            fmt_size(total, sz);
            cat(t, sizeof t, &o, "\nTaille totale : ");
            cat(t, sizeof t, &o, sz);
        }
    } else {
        title = x->path;
        folder_summary(x);
        cat(t, sizeof t, &o, x->status);
    }
    app_dialog_show(&x->dlg, DLG_PROPS, title, t, NULL, "Fermer", 0);
    if (need_walk) {
        if (busy(x)) {
            props_unavailable(x, multi);
        } else {
            props_kick(x, multi);
            if (!x->job) props_unavailable(x, multi);
        }
        appwin_invalidate(x->h);
    }
}

static void do_cmd(struct explorer *x, int cmd)
{
    if (!can(x, cmd)) return;
    switch (cmd) {
    case CMD_OPEN: open_entry(x, x->sel); break;
    case CMD_REFRESH: load_focus(x, x->sel >= 0 && (uint32_t)x->sel < x->n ? x->ent[x->sel].name : NULL); break;
    case CMD_SELALL:
        for (uint32_t i = 0; i < x->n; i++) x->ent[i].selected = 1;
        selection_status(x);
        break;
    case CMD_NEWDIR: {
        char name[VFS_MAX_NAME];
        int rc = fo_new_folder(x->path, name);
        if (rc) {
            char st[160];
            uint32_t o = 0;
            st[0] = 0;
            cat(st, sizeof st, &o, "Impossible de cr\xc3\xa9" "er le dossier : ");
            cat(st, sizeof st, &o, err_text(rc));
            set_status(x, st);
            break;
        }
        s_fs_gen++;
        load_focus(x, name);
        start_rename(x, x->sel);
        break;
    }
    case CMD_NEWTXT:
    case CMD_NEWHTML: {
        static const char page[] =
            "<!DOCTYPE html>\n<html lang=\"fr\">\n<head>\n  <meta charset=\"utf-8\">\n"
            "  <title>Nouvelle page</title>\n</head>\n<body>\n  <h1>Nouvelle page</h1>\n"
            "  <p>Votre texte ici.</p>\n</body>\n</html>\n";
        char name[VFS_MAX_NAME];
        int rc = cmd == CMD_NEWTXT ? fo_new_file(x->path, "Nouveau document texte.txt", NULL, name)
                                   : fo_new_file(x->path, "Nouvelle page web.html", page, name);
        if (rc) {
            char st[160];
            uint32_t o = 0;
            st[0] = 0;
            cat(st, sizeof st, &o, "Impossible de cr\xc3\xa9" "er le fichier : ");
            cat(st, sizeof st, &o, err_text(rc));
            set_status(x, st);
            break;
        }
        s_fs_gen++;
        load_focus(x, name);
        start_rename(x, x->sel);
        break;
    }
    case CMD_EDIT: {
        char p[EX_PATH_MAX];
        child_path(x, &x->ent[x->sel], p);
        notepad_open(p);
        break;
    }
    case CMD_CUT: set_clip(x, 1); break;
    case CMD_COPY: set_clip(x, 0); break;
    case CMD_PASTE:
        start_job(x, s_clip.cut ? OP_MOVE : OP_COPY, s_clip.p, s_clip.n, x->path);
        break;
    case CMD_RENAME: start_rename(x, x->sel); break;
    case CMD_DELETE:
    case CMD_DELETE_FOR_GOOD: {
        int for_good = cmd == CMD_DELETE_FOR_GOOD || is_recycle(x->path) || lc(x->path[0]) != 'c';
        if (!for_good) {                                     /* to the Corbeille: no question */
            char (*p)[FO_PATH_MAX];
            uint32_t n = selected_paths(x, &p);
            if (n) start_job(x, OP_RECYCLE, p, n, NULL);
            kfree(p);
            break;
        }
        char t[300];
        uint32_t o = 0, c = sel_count(x);
        t[0] = 0;
        if (c == 1 && x->sel >= 0) {
            cat(t, sizeof t, &o, "\xc2\xab ");
            cat(t, sizeof t, &o, display_name(x, &x->ent[x->sel]));
            cat(t, sizeof t, &o, " \xc2\xbb sera supprim\xc3\xa9 d\xc3\xa9" "finitivement. ");
        } else {
            char a[48];
            fmt_count(c, "\xc3\xa9l\xc3\xa9ment", "\xc3\xa9l\xc3\xa9ments", a);
            cat(t, sizeof t, &o, a);
            cat(t, sizeof t, &o, " seront supprim\xc3\xa9s d\xc3\xa9" "finitivement. ");
        }
        cat(t, sizeof t, &o, lc(x->path[0]) != 'c' ? "Ce disque n'a pas de corbeille. " : "");
        cat(t, sizeof t, &o, "Cette action ne peut pas \xc3\xaatre annul\xc3\xa9" "e.");
        app_dialog_show(&x->dlg, DLG_DELETE, "Supprimer d\xc3\xa9" "finitivement ?", t, "Supprimer", "Annuler", 1);
        break;
    }
    case CMD_RESTORE: {
        char (*p)[FO_PATH_MAX];
        uint32_t n = selected_paths(x, &p);
        if (n) start_job(x, OP_RESTORE, p, n, NULL);
        kfree(p);
        break;
    }
    case CMD_EMPTY:
        app_dialog_show(&x->dlg, DLG_EMPTY, "Vider la corbeille ?",
                        "Tout ce qu'elle contient sera supprim\xc3\xa9 d\xc3\xa9" "finitivement. "
                        "Cette action ne peut pas \xc3\xaatre annul\xc3\xa9" "e.", "Vider", "Annuler", 1);
        break;
    case CMD_PROPS: show_props(x); break;
    case CMD_COPYPATH: {
        /* the selected paths, one per line (the folder itself if nothing is selected) */
        char (*p)[FO_PATH_MAX];
        uint32_t n = selected_paths(x, &p);
            if (!n) {
                clipboard_set_text(x->path, (uint32_t)strlen(x->path));
                kfree(p);
                set_status(x, "Chemin copié.");
                break;
            }
        char *t = kmalloc(n * (FO_PATH_MAX + 2));
        if (t) {
            uint32_t o = 0;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t l = (uint32_t)strlen(p[i]);
                memcpy(t + o, p[i], l); o += l;
                if (i + 1 < n) { t[o++] = '\r'; t[o++] = '\n'; }
            }
            clipboard_set_text(t, o);
            kfree(t);
            set_status(x, n > 1 ? "Chemins copi\xc3\xa9s." : "Chemin copi\xc3\xa9.");
        }
        kfree(p);
        break;
    }
    case CMD_WALLPAPER: {
        char p[EX_PATH_MAX];
        child_path(x, &x->ent[x->sel], p);
            if (desktop_set_wallpaper(p, "fill") == 0)
                set_status(x, "Nouvel arrière-plan : chargement de l'image…");
        else set_status(x, "Un arri\xc3\xa8re-plan est d\xc3\xa9j\xc3\xa0 en train de se charger.");
        break;
    }
    default: break;
    }
    appwin_invalidate(x->h);
}

static void dialog_answer(struct explorer *x, int r)
{
    if (r != APP_DLG_YES) return;
    if (x->dlg.id == DLG_DELETE) {
        char (*p)[FO_PATH_MAX];
        uint32_t n = selected_paths(x, &p);
        if (n) start_job(x, OP_DELETE, p, n, NULL);
        kfree(p);
    } else if (x->dlg.id == DLG_EMPTY) {
        start_job(x, OP_EMPTY, NULL, 0, NULL);
    }
}

static void open_context_menu(struct explorer *x, int32_t cx, int32_t cy, int on_row)
{
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0;
    int rec = x->path[0] && is_recycle(x->path);
#define ITEM(id_, label_, icon_, sep_, hint_) \
    it[n++] = (app_menu_item_t){ label_, id_, (uint8_t)can(x, id_), sep_, icon_, hint_ }
    if (on_row) {
        if (rec) {
            ITEM(CMD_RESTORE, "Restaurer", APP_ICON(ICON_UNDO), 0, NULL);
            ITEM(CMD_DELETE, "Supprimer d\xc3\xa9" "finitivement", APP_ICON(ICON_DELETE), 1, "Suppr");
        } else {
            ITEM(CMD_OPEN, "Ouvrir", APP_ICON(ICON_OPEN), 0, "Entr\xc3\xa9" "e");
            ITEM(CMD_CUT, "Couper", APP_ICON(ICON_CUT), 1, "Ctrl+X");
            ITEM(CMD_COPY, "Copier", APP_ICON(ICON_COPY), 0, "Ctrl+C");
            if (s_clip.n) ITEM(CMD_PASTE, "Coller", APP_ICON(ICON_PASTE), 0, "Ctrl+V");
                if (can(x, CMD_WALLPAPER))
                    ITEM(CMD_WALLPAPER, "Définir comme arrière-plan", APP_ICON(ICON_GRID), 0, NULL);
            if (can(x, CMD_EDIT)) {
                int txt = ext_is(x->ent[x->sel].name, EXT_TEXT " " EXT_WEB);
                ITEM(CMD_EDIT, txt && !ext_is(x->ent[x->sel].name, EXT_TEXT) ? "Modifier (Bloc-notes)" :
                     txt ? "Modifier" : "Ouvrir avec le Bloc-notes", APP_ICON(ICON_TEXT_FILE), 0, NULL);
            }
            ITEM(CMD_COPYPATH, "Copier le chemin d'acc\xc3\xa8s", APP_ICON(ICON_LINK), 0, "Ctrl+Maj+C");
            ITEM(CMD_RENAME, "Renommer", 0, 1, "F2");
            ITEM(CMD_DELETE, "Supprimer", APP_ICON(ICON_DELETE), 0, "Suppr");
            if (x->path[0] && lc(x->path[0]) == 'c')
                ITEM(CMD_DELETE_FOR_GOOD, "Supprimer d\xc3\xa9" "finitivement", 0, 0, "Maj+Suppr");
        }
        ITEM(CMD_PROPS, "Propri\xc3\xa9t\xc3\xa9s", APP_ICON(ICON_INFO), 1, NULL);
    } else {
        if (rec) {
            ITEM(CMD_EMPTY, "Vider la corbeille", APP_ICON(ICON_DELETE), 0, NULL);
        } else {
            ITEM(CMD_NEWDIR, "Nouveau dossier", APP_ICON(ICON_FOLDER_CLOSED), 0, "Ctrl+Maj+N");
            ITEM(CMD_NEWTXT, "Nouveau document texte", APP_ICON(ICON_TEXT_FILE), 0, NULL);
            ITEM(CMD_NEWHTML, "Nouvelle page web", APP_ICON(ICON_LINK), 0, NULL);
            ITEM(CMD_PASTE, "Coller", APP_ICON(ICON_PASTE), 1, "Ctrl+V");
        }
        ITEM(CMD_SELALL, "Tout s\xc3\xa9lectionner", APP_ICON(ICON_CHECK), 1, "Ctrl+A");
        ITEM(CMD_REFRESH, "Actualiser", APP_ICON(ICON_REFRESH), 0, "F5");
        ITEM(CMD_PROPS, "Propri\xc3\xa9t\xc3\xa9s", APP_ICON(ICON_INFO), 1, NULL);
    }
#undef ITEM
    app_menu_show(&x->menu, cx, cy, it, n, (int32_t)wm_get_client_width(x->h), (int32_t)appwin_client_h(x->h));
}

/* ------------------------------------------------------------------- input */

static int row_at(struct explorer *x, int32_t cx, int32_t cy)
{
    int ly = EX_TOP + EX_HEAD_H;
    if (cx <= EX_SIDE_W || cx >= (int32_t)wm_get_client_width(x->h) || cy < ly || cy >= ly + list_h(x->h))
        return -1;
    int r = (cy - ly + x->scroll) / EX_ROW_H;
    return (r >= 0 && (uint32_t)r < x->n) ? r : -1;
}

static int in_list(struct explorer *x, int32_t cx, int32_t cy)
{
    int ly = EX_TOP + EX_HEAD_H;
    return cx > EX_SIDE_W && cx < (int32_t)wm_get_client_width(x->h) && cy >= ly && cy < ly + list_h(x->h);
}

static void ex_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct explorer *x = ctx;
    int pressed = (buttons & 1) && !(x->prev_buttons & 1);
    int released = !(buttons & 1) && (x->prev_buttons & 1);
    int rpressed = (buttons & 2) && !(x->prev_buttons & 2);
    x->prev_buttons = buttons;
    int W = (int)wm_get_client_width(h), H = (int)appwin_client_h(h);

    if (x->dlg.open) {
        int hv = x->dlg.hover;
        int r = app_dialog_mouse(&x->dlg, W, H, cx, cy, pressed);
        if (r != APP_DLG_NONE) dialog_answer(x, r);
        if (r != APP_DLG_NONE || hv != x->dlg.hover) appwin_invalidate(h);
        return;
    }
    if (x->menu.open) {
        int hv = x->menu.hover;
        int r = app_menu_mouse(&x->menu, cx, cy, pressed || rpressed);
        if (r >= 0) do_cmd(x, r);
        if (r != APP_MENU_NONE || hv != x->menu.hover) appwin_invalidate(h);
        if (r == APP_MENU_CLOSED && rpressed) { x->prev_buttons = 0; ex_mouse(h, ctx, cx, cy, buttons); }
        return;
    }
    if (x->ren >= 0 && (pressed || rpressed)) {
        /* a press outside the field ends the rename */
        int lx = EX_SIDE_W + 1, lw = W - lx, ly = EX_TOP + EX_HEAD_H;
        int fy = ly + x->ren * EX_ROW_H - x->scroll;
        if (cx >= lx + 36 && cx < lx + col_size(lw) - 8 && cy >= fy && cy < fy + EX_ROW_H) {
            app_field_click(&x->ren_field, cx - (lx + 36 + 8));
            x->ren_field.select_all = 0;
            appwin_invalidate(h);
            return;
        }
        commit_rename(x);
        appwin_invalidate(h);
    }

    /* hover state */
    int hb = -1, hs = -1, hc = -1;
    if (cy >= 8 && cy < 36) for (int i = 0; i < 4; i++) if (cx >= 8 + i * 34 && cx < 38 + i * 34) hb = i;
    if (cy >= CMD_Y && cy < CMD_Y + CMD_BH) {
        struct cmd_btn b[CMD_MAX];
        int nb = cmd_layout(x, W, b);
        for (int i = 0; i < nb; i++) if (cx >= b[i].x && cx < b[i].x + b[i].w) hc = i;
    }
    if (cx >= 0 && cx < EX_SIDE_W && cy >= EX_TOP + 8) {
        int i = (cy - EX_TOP - 8) / SIDE_ROW;
        if (i < SIDE_N) hs = i;
    }
    int hr = row_at(x, cx, cy);
    if (hb != x->hover_btn || hs != x->hover_side || hr != x->hover_row || hc != x->hover_cmd) {
        x->hover_btn = hb; x->hover_side = hs; x->hover_row = hr; x->hover_cmd = hc;
        appwin_invalidate(h);
    }

    if (x->addr_drag) {                                /* selecting in the address bar */
        if (buttons & 1) { app_field_drag(&x->addr, cx - 148); appwin_invalidate(h); }
        else x->addr_drag = 0;
        return;
    }

    /* scrollbar dragging */
    int ly = EX_TOP + EX_HEAD_H, lh = list_h(h), ch = content_h(x);
    if (x->drag_thumb) {
        if (released) x->drag_thumb = 0;
        else if (ch > lh) {
            int th = lh * lh / ch; if (th < 24) th = 24;
            int pos = cy - ly - x->drag_off;
            x->scroll = (lh - th) > 0 ? pos * (ch - lh) / (lh - th) : 0;
            clamp_scroll(x);
            appwin_invalidate(h);
        }
        return;
    }

    if (rpressed) {
        if (!in_list(x, cx, cy)) return;
        if (hr >= 0 && !x->ent[hr].selected) select_only(x, hr);
        else if (hr < 0) select_only(x, -1);
        if (hr >= 0) x->sel = hr;
        x->addr.focused = 0;
        selection_status(x);
        open_context_menu(x, cx, cy, hr >= 0);
        appwin_invalidate(h);
        return;
    }
    if (!pressed) return;

    x->addr_was_focused = x->addr.focused;
    x->addr.focused = 0;
    if (hb >= 0) {
        if (hb == 0) go_back(x);
        else if (hb == 1) go_fwd(x);
        else if (hb == 2) go_up(x);
        else do_cmd(x, CMD_REFRESH);
        appwin_invalidate(h);
        return;
    }
    if (hc >= 0) {
        struct cmd_btn b[CMD_MAX];
        cmd_layout(x, W, b);
        if (b[hc].id == CMD_NEWMENU && b[hc].enabled) {          /* the Nouveau menu, under its button */
            app_menu_item_t it[3] = {
                { "Dossier", CMD_NEWDIR, 1, 0, APP_ICON(ICON_FOLDER_CLOSED), "Ctrl+Maj+N" },
                { "Document texte", CMD_NEWTXT, 1, 1, APP_ICON(ICON_TEXT_FILE), NULL },
                { "Page web", CMD_NEWHTML, 1, 0, APP_ICON(ICON_LINK), NULL },
            };
            app_menu_show(&x->menu, b[hc].x, CMD_Y + CMD_BH + 2, it, 3, W, (int32_t)appwin_client_h(h));
            appwin_invalidate(h);
            return;
        }
        do_cmd(x, b[hc].id);
        return;
    }
    if (cy >= 8 && cy < 36 && cx >= 148 && cx < W - 12) {
        int was = x->addr_was_focused;
        x->addr.focused = 1;
        if (!x->path[0]) app_field_set(&x->addr, "");
        if (was) { app_field_click(&x->addr, cx - 148); x->addr_drag = 1; }
        else x->addr.select_all = 1;                   /* first click: select all, like the browser */
        appwin_invalidate(h);
        return;
    }
    if (hs >= 0) { go(x, side[hs].path, 1); return; }
    if (ch > lh && cx >= W - 14 && cy >= ly && cy < ly + lh) {             /* scrollbar */
        int th = lh * lh / ch; if (th < 24) th = 24;
        int ty = (lh - th) * x->scroll / (ch - lh);
        if (cy - ly >= ty && cy - ly < ty + th) { x->drag_thumb = 1; x->drag_off = cy - ly - ty; }
        else { x->scroll += (cy - ly < ty) ? -lh : lh; clamp_scroll(x); }
        appwin_invalidate(h);
        return;
    }
    if (!in_list(x, cx, cy)) return;
    uint32_t mods = 0;
    {
        uint16_t m = input_get_modifiers();
        if (m & MOD_CTRL) mods |= AK_MOD_CTRL;
        if (m & MOD_SHIFT) mods |= AK_MOD_SHIFT;
    }
    if (hr < 0) {                                       /* empty space: clear the selection */
        if (!(mods & (AK_MOD_CTRL | AK_MOD_SHIFT))) select_only(x, -1);
        selection_status(x);
        appwin_invalidate(h);
        return;
    }
    uint64_t now = app_now_ms();
    if (hr == x->last_click_row && now - x->last_click_ms < 450 && !mods) {
        x->last_click_row = -1;
        open_entry(x, hr);
        appwin_invalidate(h);
        return;
    }
    if (mods & AK_MOD_CTRL) {
        x->ent[hr].selected ^= 1;
        x->sel = hr;
        x->anchor = hr;
    } else if ((mods & AK_MOD_SHIFT) && x->anchor >= 0) {
        select_range(x, x->anchor, hr);
        x->sel = hr;
    } else {
        /* a slow second click on the only selected row renames it */
        int again = x->ent[hr].selected && sel_count(x) == 1 && x->sel == hr &&
                    now - x->last_click_ms >= 450 && now - x->last_click_ms < 3000 && x->last_click_row == hr;
        if (again) { start_rename(x, hr); x->last_click_row = -1; appwin_invalidate(h); return; }
        select_only(x, hr);
    }
    x->last_click_row = hr;
    x->last_click_ms = now;
    selection_status(x);
    appwin_invalidate(h);
}

/* Ctrl+letter: the keyboard turns it into a control code (Ctrl+A = 1). */
static int ctrl_key(const appkey_t *k, char letter)
{
    if (k->code != AK_CHAR) return 0;
    if (k->ch == (char)(letter - 'a' + 1)) return 1;
    return (k->mods & AK_MOD_CTRL) && lc(k->ch) == letter;
}

static int ex_key(int h, void *ctx, const appkey_t *k)
{
    struct explorer *x = ctx;
    if (x->dlg.open) {
        int r = app_dialog_key(&x->dlg, k);
        if (r != APP_DLG_NONE) dialog_answer(x, r);
        return 1;
    }
    if (x->menu.open) {
        int r = app_menu_key(&x->menu, k);
        if (r >= 0) do_cmd(x, r);
        return 1;
    }
    if (x->ren >= 0) {
        if (k->code == AK_ESC) { x->ren = -1; return 1; }
        if (k->code == AK_ENTER) { commit_rename(x); return 1; }
        app_field_key(&x->ren_field, k);
        return 1;
    }
    if (x->addr.focused) {
            if (k->code == AK_ESC) {
                x->addr.focused = 0;
                app_field_set(&x->addr, x->path[0] ? x->path : "Ce PC");
                return 1;
            }
        int r = app_field_key(&x->addr, k);
        if (r == 2) {
            char p[EX_PATH_MAX];
            uint32_t l = x->addr.len < EX_PATH_MAX - 2 ? x->addr.len : EX_PATH_MAX - 2;
            memcpy(p, x->addr.text, l);
            p[l] = 0;
            x->addr.focused = 0;
            if (!strcmp(p, "Ce PC")) p[0] = 0;
            go(x, p, 1);
        }
        return r != 0;
    }
    if (ctrl_key(k, 'l')) { x->addr.focused = 1; x->addr.select_all = 1; return 1; }
    if (ctrl_key(k, 'a')) { do_cmd(x, CMD_SELALL); return 1; }
    if (ctrl_key(k, 'c') && (k->mods & AK_MOD_SHIFT)) { do_cmd(x, CMD_COPYPATH); return 1; }
    if (ctrl_key(k, 'c')) { do_cmd(x, CMD_COPY); return 1; }
    if (ctrl_key(k, 'x')) { do_cmd(x, CMD_CUT); return 1; }
    if (ctrl_key(k, 'v')) { do_cmd(x, CMD_PASTE); return 1; }
    if (ctrl_key(k, 'n') && (k->mods & AK_MOD_SHIFT)) { do_cmd(x, CMD_NEWDIR); return 1; }
    int page = list_h(h) / EX_ROW_H;
    if (page < 1) page = 1;
    int old = x->sel, moved = 1;
    switch (k->code) {
    case AK_UP: if (x->sel > 0) x->sel--; else if (x->n) x->sel = 0; break;
    case AK_DOWN: if (x->sel + 1 < (int)x->n) x->sel++; break;
    case AK_PGUP: x->sel -= page; if (x->sel < 0) x->sel = x->n ? 0 : -1; break;
    case AK_PGDN: x->sel += page; if (x->sel >= (int)x->n) x->sel = (int)x->n - 1; break;
    case AK_HOME: x->sel = x->n ? 0 : -1; break;
    case AK_END: x->sel = (int)x->n - 1; break;
    case AK_ENTER: do_cmd(x, CMD_OPEN); return 1;
    case AK_BACKSPACE: go_up(x); return 1;
    case AK_LEFT: if (k->mods & AK_MOD_ALT) { go_back(x); return 1; } return 0;
    case AK_RIGHT: if (k->mods & AK_MOD_ALT) { go_fwd(x); return 1; } return 0;
    case AK_F5: do_cmd(x, CMD_REFRESH); return 1;
    case AK_F2: do_cmd(x, CMD_RENAME); return 1;
    case AK_DELETE: do_cmd(x, (k->mods & AK_MOD_SHIFT) ? CMD_DELETE_FOR_GOOD : CMD_DELETE); return 1;
    case AK_CHAR:
        moved = 0;
        if ((unsigned char)k->ch < 32 || (k->mods & AK_MOD_CTRL)) return 0;
        /* type-ahead: jump to the next name starting with that letter */
        for (uint32_t step = 1; step <= x->n; step++) {
            uint32_t i = (uint32_t)(x->sel + (int)step) % x->n;
            if (lc(display_name(x, &x->ent[i])[0]) == lc(k->ch)) { x->sel = (int)i; moved = 1; break; }
        }
        if (moved) select_only(x, x->sel);
        moved = 0;
        break;
    default: return 0;
    }
    if (moved && x->sel >= 0 && x->sel != old) {
            if (k->mods & AK_MOD_SHIFT) {
                if (x->anchor < 0) x->anchor = old >= 0 ? old : x->sel;
                select_range(x, x->anchor, x->sel);
            }
        else select_only(x, x->sel);
    }
    selection_status(x);
    ensure_visible(x);
    return 1;
}

static void ex_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct explorer *x = ctx;
    (void)h; (void)cx; (void)cy;
    if (x->menu.open || x->dlg.open) return;
    x->scroll += notches * EX_ROW_H * 3;
    clamp_scroll(x);
}

static void ex_destroyed(int h, void *ctx)
{
    struct explorer *x = ctx;
    (void)h;
    x->closed = 1;
    struct ex_job *j = x->job;
    x->job = NULL;
    if (j) {
        j->pr.cancel = 1;                /* the job stops at the next file */
        if (__atomic_exchange_n(&j->handoff, 1, __ATOMIC_ACQ_REL)) {   /* it had ended already */
            kfree(j->paths);
            kfree(j);
        }
    }
    put_ref(x);
}

/* ---- menu bar ---- */
enum { MB_NEWWIN = 100, MB_BACK, MB_FWD, MB_UP, MB_SIDE0 /* + index in side[] */ };
static const app_menubar_entry_t ex_bar[] = {
    { "Fichier", 'f' }, { "\xc3\x89" "dition", 'e' }, { "Affichage", 'h' }, { "Aller \xc3\xa0", 'l' },
    { "Aide", 'a' },
};

static int ex_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct explorer *x = ctx;
    int n = 0;
    int rec = x->path[0] && is_recycle(x->path);
    (void)h;
    if (max < 14) return 0;
    x->menu.open = 0;                       /* its right-click menu, if open */
#define ITEM(id_, label_, icon_, sep_, hint_) \
    it[n++] = (app_menu_item_t){ label_, id_, (uint8_t)can(x, id_), sep_, icon_, hint_ }
    switch (menu) {
    case 0:
        it[n++] = (app_menu_item_t){ "Nouvelle fen\xc3\xaatre", MB_NEWWIN, 1, 0, 0, NULL };
        ITEM(CMD_NEWDIR, "Nouveau dossier", APP_ICON(ICON_FOLDER_CLOSED), 1, "Ctrl+Maj+N");
        ITEM(CMD_NEWTXT, "Nouveau document texte", APP_ICON(ICON_TEXT_FILE), 0, NULL);
        ITEM(CMD_NEWHTML, "Nouvelle page web", APP_ICON(ICON_LINK), 0, NULL);
        ITEM(CMD_OPEN, "Ouvrir", APP_ICON(ICON_OPEN), 1, "Entr\xc3\xa9" "e");
        ITEM(CMD_PROPS, "Propri\xc3\xa9t\xc3\xa9s", APP_ICON(ICON_INFO), 0, NULL);
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), "Alt+F4" };
        break;
    case 1:
        if (rec) {
            ITEM(CMD_RESTORE, "Restaurer", APP_ICON(ICON_UNDO), 0, NULL);
            ITEM(CMD_DELETE, "Supprimer d\xc3\xa9" "finitivement", APP_ICON(ICON_DELETE), 0, "Suppr");
            ITEM(CMD_EMPTY, "Vider la corbeille", APP_ICON(ICON_DELETE), 0, NULL);
        } else {
            ITEM(CMD_CUT, "Couper", APP_ICON(ICON_CUT), 0, "Ctrl+X");
            ITEM(CMD_COPY, "Copier", APP_ICON(ICON_COPY), 0, "Ctrl+C");
            ITEM(CMD_PASTE, "Coller", APP_ICON(ICON_PASTE), 0, "Ctrl+V");
            ITEM(CMD_COPYPATH, "Copier le chemin d'acc\xc3\xa8s", APP_ICON(ICON_LINK), 1, "Ctrl+Maj+C");
            ITEM(CMD_RENAME, "Renommer", 0, 0, "F2");
            ITEM(CMD_DELETE, "Supprimer", APP_ICON(ICON_DELETE), 0, "Suppr");
            if (x->path[0] && lc(x->path[0]) == 'c')
                ITEM(CMD_DELETE_FOR_GOOD, "Supprimer d\xc3\xa9" "finitivement", 0, 0, "Maj+Suppr");
        }
        ITEM(CMD_SELALL, "Tout s\xc3\xa9lectionner", APP_ICON(ICON_CHECK), 1, "Ctrl+A");
        break;
    case 2:
        ITEM(CMD_REFRESH, "Actualiser", APP_ICON(ICON_REFRESH), 0, "F5");
        break;
    case 3:
        it[n++] = (app_menu_item_t){ "Pr\xc3\xa9" "c\xc3\xa9" "dent", MB_BACK, (uint8_t)(x->nback > 0), 0,
                                     APP_ICON(ICON_BACK), "Alt+Gauche" };
        it[n++] = (app_menu_item_t){ "Suivant", MB_FWD, (uint8_t)(x->nfwd > 0), 0, APP_ICON(ICON_FORWARD), NULL };
        it[n++] = (app_menu_item_t){ "Dossier parent", MB_UP, (uint8_t)(x->path[0] != 0), 0, APP_ICON(ICON_UP),
                                     "Retour arri\xc3\xa8re" };
        for (int i = 0; i < SIDE_N && n < max; i++)
            it[n++] = (app_menu_item_t){ side[i].label, MB_SIDE0 + i, 1, (uint8_t)(i == 0), APP_ICON(side[i].icon),
                                         NULL };
        break;
    default:
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 0, APP_ICON(ICON_INFO), NULL };
        break;
    }
#undef ITEM
    return n;
}

static void ex_menu_cmd(int h, void *ctx, int id)
{
    struct explorer *x = ctx;
    if (id == MB_NEWWIN) explorer_open(x->path[0] ? x->path : NULL);
    else if (id == MB_BACK) go_back(x);
    else if (id == MB_FWD) go_fwd(x);
    else if (id == MB_UP) go_up(x);
    else if (id >= MB_SIDE0 && id < MB_SIDE0 + SIDE_N) go(x, side[id - MB_SIDE0].path, 1);
    else do_cmd(x, id);
    appwin_invalidate(h);
}

static const appwin_ops_t ex_ops = {
    .paint = ex_paint, .mouse = ex_mouse, .key = ex_key, .wheel = ex_wheel,
    .tick = ex_tick, .destroyed = ex_destroyed,
    .menu_items = ex_menu_items, .menu_cmd = ex_menu_cmd,
};

void explorer_open(const char *path)
{
    struct explorer *x = kmalloc_zeroed(sizeof *x);
    if (!x) return;
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    int h = wm_create_window("Explorateur de fichiers", 160 + off, 90 + off, 920, 580,
                             WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(x); return; }
    x->h = h;
    x->refs = 1;
    x->sel = -1; x->anchor = -1; x->hover_btn = -1; x->hover_cmd = -1; x->hover_side = -1;
    x->hover_row = -1; x->last_click_row = -1; x->ren = -1;
    if (appwin_attach(h, &ex_ops, x)) { wm_destroy_window(h); kfree(x); return; }
    appwin_set_kind(h, APPK_EXPLORER);
    appwin_set_menubar(h, ex_bar, 5);
    ensure_user_folders();
    go(x, path ? path : "", 0);
    wm_raise_window(h);
    wm_focus_window(h);
    klog(LOG_INFO, "explorer", "opened at '%s'", (const char *)(path ? path : "Ce PC"));
}
