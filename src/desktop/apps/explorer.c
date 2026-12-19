/* ============================================================================
 * explorer.c -- FarfaOS File Explorer ("Explorateur de fichiers")
 *
 * Toolbar (back, forward, up, refresh, editable address), a side panel
 * (Ce PC, user folders, drives), the folder listing (name, size, type,
 * folders first, sorted by name) and a status bar. Double-click or Enter
 * opens a folder; a web page or text file opens in the browser.
 * Keyboard: arrows, Page Up/Down, Home/End, Enter, Backspace (up),
 * Alt+Left/Right (history), F5 (refresh), Ctrl+L (address bar).
 * The path "" is "Ce PC": the list of mounted drives.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/klog.h"
#include "libc/string.h"

#define EX_PATH_MAX   512
#define EX_HIST       16
#define EX_TOOL_H     44
#define EX_SIDE_W     190
#define EX_HEAD_H     28
#define EX_ROW_H      28
#define EX_STATUS_H   26
#define EX_ENTRY_MAX  4096

struct ex_entry {
    char     name[VFS_MAX_NAME];
    uint8_t  type;                /* VFS_FILE / VFS_DIRECTORY, 0x80 = drive */
    uint64_t size;
};

struct explorer {
    int              h;
    char             path[EX_PATH_MAX];
    struct ex_entry *ent;
    uint32_t         n, cap;
    int              sel;
    int32_t          scroll;      /* first pixel row of the list shown */
    char             back[EX_HIST][EX_PATH_MAX];
    int              nback;
    char             fwd[EX_HIST][EX_PATH_MAX];
    int              nfwd;
    app_field_t      addr;
    char             status[160];
    int              hover_btn;   /* toolbar button under the pointer, -1 none */
    int              hover_side;
    int              hover_row;
    uint8_t          prev_buttons;
    uint64_t         last_click_ms;
    int              last_click_row;
    int              drag_thumb;  /* scrollbar drag */
    int32_t          drag_off;
    int              addr_was_focused;
    int              load_failed;
};

#define DRIVE_FLAG 0x80

/* ---------------------------------------------------------------- helpers */

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int name_cmp(const char *a, const char *b)
{
    while (*a && lc(*a) == lc(*b)) { a++; b++; }
    return (unsigned char)lc(*a) - (unsigned char)lc(*b);
}

struct explorer;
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

static system_icon_t icon_for(const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return ICON_DESKTOP_COMPUTER;
    if (e->type == VFS_DIRECTORY) return !name_cmp(e->name, "Recycle") ? ICON_RECYCLE_BIN_EMPTY : ICON_FOLDER_CLOSED;
    if (ext_is(e->name, EXT_PROG)) return ICON_EXE_DEFAULT;
    if (ext_is(e->name, EXT_TEXT) || ext_is(e->name, EXT_WEB)) return ICON_TEXT_FILE;
    return ICON_FILE_DEFAULT;
}

static const char *type_label(const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return "Disque";
    if (e->type == VFS_DIRECTORY) return "Dossier";
    if (ext_is(e->name, EXT_WEB)) return "Page web";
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

/* ---------------------------------------------------------------- loading */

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
    return 0;
}

static void load(struct explorer *x)
{
    char st[96];
    x->n = 0; x->sel = -1; x->scroll = 0; x->hover_row = -1; x->load_failed = 0;
    if (!x->path[0]) {                                         /* Ce PC */
        for (char d = 'A'; d <= 'Z'; d++) {
            if (!vfs_is_mounted(d)) continue;
            char nm[64];
            nm[0] = d; nm[1] = ':';
            nm[2] = 0;
            struct vfs_node *root = vfs_get_drive_root(d);
            char label[40];
            if (root && vfs_volume_label(root, label, sizeof label) == 0 && label[0]) {
                uint32_t ll = (uint32_t)strlen(label), o = 2;
                nm[o++] = ' '; nm[o++] = '(';
                if (ll > 40) ll = 40;
                memcpy(nm + o, label, ll); o += ll;
                nm[o++] = ')'; nm[o] = 0;
            }
            push(x, nm, DRIVE_FLAG, 0);
        }
        app_field_set(&x->addr, "Ce PC");
        wm_set_title(x->h, "Ce PC - Explorateur de fichiers");
        fmt_count(x->n, "disque", "disques", st);
        set_status(x, st);
        x->sel = x->n ? 0 : -1;
        return;
    }
    struct vfs_node *dir = vfs_open_listed(x->path);
    x->load_failed = !dir;
    if (!dir) {
        set_status(x, "Impossible d'ouvrir ce dossier.");
    } else {
        struct vfs_dirent *de = kmalloc(sizeof *de);
        if (de) {
            for (uint32_t i = 0; i < 100000 && vfs_readdir_entry(dir, i, de) == VFS_DIR_ENTRY; i++) {
                if (!strcmp(de->name, ".") || !strcmp(de->name, "..") || de->no_file) continue;
                if (push(x, de->name, de->type == VFS_DIRECTORY ? VFS_DIRECTORY : VFS_FILE,
                         de->has_stat ? de->st.size : 0)) break;
            }
            kfree(de);
        }
        vfs_close(dir);
        s_sort_x = x;
        sort_entries(x->ent, x->n);
        uint32_t nd = 0;
        for (uint32_t i = 0; i < x->n; i++) if (x->ent[i].type == VFS_DIRECTORY) nd++;
        char a[48], b[48];
        fmt_count(nd, "dossier", "dossiers", a);
        fmt_count(x->n - nd, "fichier", "fichiers", b);
        uint32_t o = 0, la = (uint32_t)strlen(a), lb = (uint32_t)strlen(b);
        memcpy(st + o, a, la); o += la;
        memcpy(st + o, ", ", 2); o += 2;
        memcpy(st + o, b, lb); o += lb;
        st[o] = 0;
        set_status(x, st);
    }
    app_field_set(&x->addr, x->path);
    /* title: last component */
    const char *last = x->path;
    for (const char *p = x->path; *p; p++) if (*p == '\\' && p[1]) last = p + 1;
    for (unsigned i = 0; i < sizeof shown_names / sizeof shown_names[0]; i++) {
        uint32_t dl = (uint32_t)strlen(shown_names[i].dir);
        uint32_t pl = (uint32_t)(last - x->path);
        /* parent of `last` is path[0..pl) without its trailing '\' (except "C:\") */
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
    x->sel = x->n ? 0 : -1;
}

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
    char p[EX_PATH_MAX];
    memcpy(p, x->path, EX_PATH_MAX);
    uint32_t l = (uint32_t)strlen(p);
    if (l <= 3) { go(x, "", 1); return; }                      /* "C:\" -> Ce PC */
    if (p[l - 1] == '\\') p[--l] = 0;
    uint32_t slash = 0;
    for (uint32_t i = 0; i < l; i++) if (p[i] == '\\') slash = i;
    if (slash <= 2) p[3] = 0;                                  /* back to the drive root */
    else p[slash] = 0;
    go(x, p, 1);
}

static void child_path(const struct explorer *x, const struct ex_entry *e, char *out)
{
    if (e->type & DRIVE_FLAG) { out[0] = e->name[0]; out[1] = ':'; out[2] = '\\'; out[3] = 0; return; }
    uint32_t l = (uint32_t)strlen(x->path), nl = (uint32_t)strlen(e->name);
    if (l + nl + 2 >= EX_PATH_MAX) { out[0] = 0; return; }
    memcpy(out, x->path, l);
    if (l && out[l - 1] != '\\') out[l++] = '\\';
    memcpy(out + l, e->name, nl + 1);
}

static void open_entry(struct explorer *x, int i)
{
    if (i < 0 || (uint32_t)i >= x->n) return;
    struct ex_entry *e = &x->ent[i];
    char p[EX_PATH_MAX];
    child_path(x, e, p);
    if (!p[0]) return;
    if (e->type != VFS_FILE) { go(x, p, 1); return; }
    app_recent_add(p);
    if (ext_is(e->name, EXT_WEB) || ext_is(e->name, EXT_TEXT)) {
        char url[EX_PATH_MAX + 8];
        memcpy(url, "file:", 5);
        memcpy(url + 5, p, strlen(p) + 1);
        browser_open(url);
        return;
    }
    set_status(x, "Aucune application de FarfaOS ne sait encore ouvrir ce type de fichier.");
    appwin_invalidate(x->h);
}

/* ------------------------------------------------------------------ geometry */

static int list_h(int h) { return (int)wm_get_client_height(h) - EX_TOOL_H - EX_HEAD_H - EX_STATUS_H; }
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

static const char *display_name(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type != VFS_DIRECTORY) return e->name;
    for (unsigned i = 0; i < sizeof shown_names / sizeof shown_names[0]; i++)
        if (!name_cmp(x->path, shown_names[i].dir) && !name_cmp(e->name, shown_names[i].real))
            return shown_names[i].shown;
    return e->name;
}

#define SIDE_N ((int)(sizeof side / sizeof side[0]))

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
}
#define SIDE_ROW 32

/* ------------------------------------------------------------------- paint */

static void ex_paint(int h, void *ctx)
{
    struct explorer *x = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    app_fill(&c, 0, 0, W, H, AW_BG);

    /* toolbar */
    app_fill(&c, 0, 0, W, EX_TOOL_H, AW_SIDE);
    static const system_icon_t tb_icons[4] = { ICON_BACK, ICON_FORWARD, ICON_UP, ICON_REFRESH };
    int tb_on[4] = { x->nback > 0, x->nfwd > 0, x->path[0] != 0, 1 };
    for (int i = 0; i < 4; i++)
        app_button(&c, 8 + i * 34, 8, 30, 28, tb_icons[i], NULL, x->hover_btn == i, tb_on[i]);
    app_field_paint(&c, &x->addr, 148, 8, W - 160, 28, NULL);
    app_fill(&c, 0, EX_TOOL_H - 1, W, 1, AW_BORDER);

    /* side panel */
    app_fill(&c, 0, EX_TOOL_H, EX_SIDE_W, H - EX_TOOL_H - EX_STATUS_H, AW_SIDE);
    for (int i = 0; i < SIDE_N; i++) {
        int y = EX_TOOL_H + 8 + i * SIDE_ROW;
        int active = !strcmp(side[i].path, x->path);
        if (active) app_round(&c, 6, y, EX_SIDE_W - 12, SIDE_ROW - 2, 4, AW_SEL);
        else if (x->hover_side == i) app_round(&c, 6, y, EX_SIDE_W - 12, SIDE_ROW - 2, 4, AW_HOVER);
        app_icon(&c, side[i].icon, 16, 16, y + 7);
        app_text_fit(&c, 42, y + 7, EX_SIDE_W - 50, side[i].label, 14, 0, AW_TEXT);
    }
    app_fill(&c, EX_SIDE_W, EX_TOOL_H, 1, H - EX_TOOL_H - EX_STATUS_H, AW_BORDER);

    /* header */
    int lx = EX_SIDE_W + 1, lw = W - lx;
    int col_size = lx + lw - 260, col_type = lx + lw - 140;
    app_fill(&c, lx, EX_TOOL_H, lw, EX_HEAD_H, AW_BG);
    app_text(&c, lx + 40, EX_TOOL_H + 6, "Nom", 13, 0, AW_TEXT3);
    if (x->path[0]) app_text(&c, col_size, EX_TOOL_H + 6, "Taille", 13, 0, AW_TEXT3);
    app_text(&c, col_type, EX_TOOL_H + 6, "Type", 13, 0, AW_TEXT3);
    app_fill(&c, lx, EX_TOOL_H + EX_HEAD_H - 1, lw, 1, AW_BORDER);

    /* rows (clipped) */
    app_canvas_t lc_;
    int ly = EX_TOOL_H + EX_HEAD_H, lh = list_h(h);
    if (!app_canvas_sub(&c, lx, ly, (uint32_t)lw, (uint32_t)(lh > 0 ? lh : 1), &lc_)) {
        int first = x->scroll / EX_ROW_H;
        for (int i = first; i < (int)x->n; i++) {
            int y = i * EX_ROW_H - x->scroll;
            if (y >= lh) break;
            struct ex_entry *e = &x->ent[i];
            if (i == x->sel) app_round(&lc_, 4, y + 1, lw - 18, EX_ROW_H - 2, 4, AW_SEL);
            else if (i == x->hover_row) app_round(&lc_, 4, y + 1, lw - 18, EX_ROW_H - 2, 4, AW_HOVER);
            app_icon(&lc_, icon_for(e), 16, 14, y + 6);
            app_text_fit(&lc_, 40, y + 6, col_size - lx - 50, display_name(x, e), 14, 0, AW_TEXT);
            if (e->type == VFS_FILE) {
                char sz[24];
                fmt_size(e->size, sz);
                app_text(&lc_, col_size - lx, y + 6, sz, 13, 0, AW_TEXT2);
            }
            app_text(&lc_, col_type - lx, y + 6, type_label(e), 13, 0, AW_TEXT2);
        }
        if (!x->n)
            app_text(&lc_, 40, 20, x->load_failed ? "Ce dossier n'existe pas ou ne peut pas \xc3\xaatre lu." :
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

    /* status bar */
    app_fill(&c, 0, H - EX_STATUS_H, W, EX_STATUS_H, AW_SIDE);
    app_fill(&c, 0, H - EX_STATUS_H, W, 1, AW_BORDER);
    app_text_fit(&c, 12, H - EX_STATUS_H + 5, W - 24, x->status, 13, 0, AW_TEXT2);
}

/* ------------------------------------------------------------------- input */

static int row_at(struct explorer *x, int32_t cx, int32_t cy)
{
    int ly = EX_TOOL_H + EX_HEAD_H;
    if (cx <= EX_SIDE_W || cx >= (int32_t)wm_get_client_width(x->h) || cy < ly || cy >= ly + list_h(x->h))
        return -1;
    int r = (cy - ly + x->scroll) / EX_ROW_H;
    return (r >= 0 && (uint32_t)r < x->n) ? r : -1;
}

static void ex_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct explorer *x = ctx;
    int pressed = (buttons & 1) && !(x->prev_buttons & 1);
    int released = !(buttons & 1) && (x->prev_buttons & 1);
    x->prev_buttons = buttons;
    int W = (int)wm_get_client_width(h);

    /* hover state */
    int hb = -1, hs = -1;
    if (cy >= 8 && cy < 36) for (int i = 0; i < 4; i++) if (cx >= 8 + i * 34 && cx < 38 + i * 34) hb = i;
    if (cx >= 0 && cx < EX_SIDE_W && cy >= EX_TOOL_H + 8) {
        int i = (cy - EX_TOOL_H - 8) / SIDE_ROW;
        if (i < SIDE_N) hs = i;
    }
    int hr = row_at(x, cx, cy);
    if (hb != x->hover_btn || hs != x->hover_side || hr != x->hover_row) {
        x->hover_btn = hb; x->hover_side = hs; x->hover_row = hr;
        appwin_invalidate(h);
    }

    /* scrollbar dragging */
    int ly = EX_TOOL_H + EX_HEAD_H, lh = list_h(h), ch = content_h(x);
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
    if (!pressed) return;

    x->addr_was_focused = x->addr.focused;
    x->addr.focused = 0;
    if (hb >= 0) {
        if (hb == 0) go_back(x);
        else if (hb == 1) go_fwd(x);
        else if (hb == 2) go_up(x);
        else { load(x); }
        appwin_invalidate(h);
        return;
    }
    if (cy >= 8 && cy < 36 && cx >= 148 && cx < W - 12) {
        int was = x->addr_was_focused;
        x->addr.focused = 1;
        if (!x->path[0]) app_field_set(&x->addr, "");
        if (was) app_field_click(&x->addr, cx - 148);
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
    if (hr >= 0) {
        uint64_t now = app_now_ms();
        if (hr == x->last_click_row && now - x->last_click_ms < 450) {
            x->last_click_row = -1;
            open_entry(x, hr);
        } else {
            x->sel = hr;
            x->last_click_row = hr;
            x->last_click_ms = now;
            char st[200];
            struct ex_entry *e = &x->ent[hr];
            uint32_t nl = (uint32_t)strlen(e->name);
            if (nl > 120) nl = 120;
            memcpy(st, e->name, nl);
            uint32_t o = nl;
            if (e->type == VFS_FILE) {
                char sz[24];
                fmt_size(e->size, sz);
                memcpy(st + o, " - ", 3); o += 3;
                memcpy(st + o, sz, strlen(sz)); o += (uint32_t)strlen(sz);
            }
            st[o] = 0;
            set_status(x, st);
        }
        appwin_invalidate(h);
    }
}

static int ex_key(int h, void *ctx, const appkey_t *k)
{
    struct explorer *x = ctx;
    if (x->addr.focused) {
        if (k->code == AK_ESC) { x->addr.focused = 0; app_field_set(&x->addr, x->path[0] ? x->path : "Ce PC"); return 1; }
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
    int page = list_h(h) / EX_ROW_H;
    if (page < 1) page = 1;
    switch (k->code) {
    case AK_UP: if (x->sel > 0) x->sel--; else if (x->n) x->sel = 0; break;
    case AK_DOWN: if (x->sel + 1 < (int)x->n) x->sel++; break;
    case AK_PGUP: x->sel -= page; if (x->sel < 0) x->sel = x->n ? 0 : -1; break;
    case AK_PGDN: x->sel += page; if (x->sel >= (int)x->n) x->sel = (int)x->n - 1; break;
    case AK_HOME: x->sel = x->n ? 0 : -1; break;
    case AK_END: x->sel = (int)x->n - 1; break;
    case AK_ENTER: open_entry(x, x->sel); return 1;
    case AK_BACKSPACE: go_up(x); return 1;
    case AK_LEFT: if (k->mods & AK_MOD_ALT) { go_back(x); return 1; } return 0;
    case AK_RIGHT: if (k->mods & AK_MOD_ALT) { go_fwd(x); return 1; } return 0;
    case AK_F5: load(x); return 1;
    case AK_CHAR:
        if ((k->mods & AK_MOD_CTRL) && (k->ch == 'l' || k->ch == 'L')) {
            x->addr.focused = 1;
            x->addr.select_all = 1;
            return 1;
        }
        /* type-ahead: jump to the next name starting with that letter */
        for (uint32_t step = 1; step <= x->n; step++) {
            uint32_t i = (uint32_t)(x->sel + (int)step) % x->n;
            if (lc(x->ent[i].name[0]) == lc(k->ch)) { x->sel = (int)i; break; }
        }
        break;
    default: return 0;
    }
    ensure_visible(x);
    return 1;
}

static void ex_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct explorer *x = ctx;
    (void)h; (void)cx; (void)cy;
    x->scroll += notches * EX_ROW_H * 3;
    clamp_scroll(x);
}

static void ex_destroyed(int h, void *ctx)
{
    struct explorer *x = ctx;
    (void)h;
    kfree(x->ent);
    kfree(x);
}

static const appwin_ops_t ex_ops = {
    .paint = ex_paint, .mouse = ex_mouse, .key = ex_key, .wheel = ex_wheel,
    .tick = NULL, .destroyed = ex_destroyed,
};

void explorer_open(const char *path)
{
    struct explorer *x = kmalloc_zeroed(sizeof *x);
    if (!x) return;
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    int h = wm_create_window("Explorateur de fichiers", 160 + off, 90 + off, 900, 560,
                             WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(x); return; }
    x->h = h;
    x->sel = -1; x->hover_btn = -1; x->hover_side = -1; x->hover_row = -1; x->last_click_row = -1;
    if (appwin_attach(h, &ex_ops, x)) { wm_destroy_window(h); kfree(x); return; }
    appwin_set_kind(h, APPK_EXPLORER);
    ensure_user_folders();
    go(x, path ? path : "", 0);
    wm_raise_window(h);
    wm_focus_window(h);
    klog(LOG_INFO, "explorer", "opened at '%s'", (const char *)(path ? path : "Ce PC"));
}
