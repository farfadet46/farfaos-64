/* ============================================================================
 * explorer.c -- FarfaOS File Explorer ("Explorateur de fichiers"),
 * laid out like the Windows 11 one
 *
 *   tabs           |  Accueil  x | Documents x | +                    |
 *   address row    | < > ^ (o) [ Ce PC > Disque local (C:) > Users ] [Rechercher]
 *   command bar    | (+) Nouveau v | cut copy paste rename delete | Trier v  Afficher v  ...  | Details
 *   body           | navigation pane | items (Details, List, Tiles, icons) | details pane
 *   status bar     | 12 elements | 1 element selectionne 2,3 Ko            [=] [#]
 *
 * Places: Accueil (quick access folders and recent files), Ce PC (the
 * drives, with their free space), any folder, and search results (a
 * recursive search from the folder shown). Several tabs per window, each
 * with its own history. Views: Grandes icones, Icones moyennes, Liste,
 * Details, Mosaiques; sort by name, date, type or size, either way.
 *
 * Copies, moves and deletions run on a worker thread (fileops.c); every
 * Explorer window showing a changed folder reloads it.
 *
 * Mouse: click selects, Ctrl+click adds or removes, Shift+click selects a
 * range, double-click opens, a click on a column heading sorts, a slow
 * second click renames.
 * Keyboard: arrows (Shift to extend), Page Up/Down, Home/End, Enter,
 * Backspace or Alt+Up (parent), Alt+Left/Right (history), F5, F2, Delete
 * (to the Corbeille), Shift+Delete (for good), Ctrl+A/C/X/V, Ctrl+Shift+C
 * (copy the path), Ctrl+Shift+N (new folder), Ctrl+L or F4 (address),
 * Ctrl+F or F3 (search), Ctrl+T / Ctrl+W / Ctrl+Tab (tabs), Ctrl+N (new
 * window), Alt+P (details pane), Ctrl+Shift+1..6 (views).
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/fileops.h"
#include "desktop/wm.h"
#include "desktop/desktop.h"
#include "desktop/clipboard.h"
#include "desktop/farfa_icons.h"
#include "desktop/lua_host.h"
#include "desktop/farfa_settings.h"
#include "desktop/assoc.h"
#include "kernel/fs/vfs.h"
#include "kernel/drivers/usb_core.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "kernel/time.h"
#include "kernel/errno.h"
#include "kernel/klog.h"
#include "kernel/input.h"
#include "farfa.h"
#include "libc/string.h"

#define EX_PATH_MAX   512
#define EX_HIST       16
#define EX_TABS       8
#define EX_ENTRY_MAX  4096

/* geometry (client pixels) */
#define EX_TAB_H      40
#define EX_ADDR_H     48
#define EX_CMD_H      48
#define EX_TOP        (EX_TAB_H + EX_ADDR_H + EX_CMD_H)
#define EX_STATUS_H   30
#define EX_NAV_W      232
#define EX_PANE_W     300
#define EX_HEAD_H     34
#define EX_ROW_H      32

/* colours (Windows 11, dark) */
#define C_CHROME      0xFF1C1C1Cu        /* the tab strip */
#define C_BAR         0xFF2B2B2Bu        /* the active tab, address row and command bar */
#define C_BODY        0xFF1E1E1Eu        /* navigation pane and items */
#define C_BOX         0xFF383838u        /* address and search boxes */
#define C_LINE        0xFF333333u
#define C_DIM         0xFF8A8A8Au

#define HOME_PATH     "::home"           /* Accueil */

struct ex_entry {
    char     name[VFS_MAX_NAME];
    uint8_t  type;                /* VFS_FILE / VFS_DIRECTORY, 0x80 = drive */
    uint8_t  selected;
    uint8_t  quick;               /* Accueil: a quick access folder (vs a recent file) */
    uint64_t size;
    uint32_t mtime;               /* Unix seconds (0: unknown) */
    uint64_t vtotal, vfree;       /* drives: capacity and free bytes */
    char    *origin;              /* Corbeille: where it came from (heap), or NULL */
    char    *full;                /* Accueil and search results: the full path (heap) */
};

enum {
    CMD_NONE = -1, CMD_NEWDIR = 1, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_RENAME, CMD_DELETE,
    CMD_DELETE_FOR_GOOD, CMD_RESTORE, CMD_EMPTY, CMD_OPEN, CMD_PROPS, CMD_REFRESH, CMD_SELALL,
    CMD_WALLPAPER, CMD_COPYPATH, CMD_NEWMENU, CMD_NEWTXT, CMD_NEWHTML, CMD_EDIT,
    /* FarfaOS 64, Windows 11 layout */
    CMD_SORTMENU = 40, CMD_VIEWMENU, CMD_MOREMENU, CMD_PANE, CMD_NEWTAB, CMD_NEWWIN, CMD_OPENTAB,
    CMD_OPENWIN, CMD_SELNONE, CMD_SELINV, CMD_CLOSETAB, CMD_OPENLOC, CMD_EJECT,
    CMD_VIEW0 = 60,               /* + V_* */
    CMD_SORT0 = 70,               /* + S_* */
    CMD_SORTASC = 78, CMD_SORTDESC,
    CMD_OPENWITH = 85,            /* Ouvrir avec... (a menu) */
    CMD_DEFAPPS,                  /* Paramètres > Applications par défaut */
    CMD_WITH0 = 90,               /* + enum assoc_app */
};

enum { V_LARGE, V_MEDIUM, V_LIST, V_DETAILS, V_TILES, V_COUNT };
enum { S_NAME, S_DATE, S_TYPE, S_SIZE };

enum { OP_COPY, OP_MOVE, OP_RECYCLE, OP_DELETE, OP_RESTORE, OP_EMPTY, OP_PROPS };
enum { DLG_DELETE = 1, DLG_EMPTY, DLG_PROPS };

/* clickable regions recorded while painting (compositor thread only) */
enum {
    HT_NONE, HT_TAB, HT_TABX, HT_TABNEW, HT_BACK, HT_FWD, HT_UP, HT_REFRESH, HT_CRUMB, HT_ADDR,
    HT_SEARCH, HT_CMD, HT_NAV, HT_NAVPC, HT_HEAD, HT_VIEW, HT_PANE,
};
struct ex_hit { int16_t x, y, w, h; uint8_t kind; int16_t arg; };
#define EX_HITS 96

struct ex_tab {
    char     path[EX_PATH_MAX];
    char     back[EX_HIST][EX_PATH_MAX];
    int      nback;
    char     fwd[EX_HIST][EX_PATH_MAX];
    int      nfwd;
    int32_t  scroll;
    int      view;
};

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
    int              sel;             /* focused item (and Shift anchor's partner) */
    int              anchor;
    int32_t          scroll;          /* first pixel row of the items shown */
    char             back[EX_HIST][EX_PATH_MAX];
    int              nback;
    char             fwd[EX_HIST][EX_PATH_MAX];
    int              nfwd;
    app_field_t      addr;            /* the address, when typed */
    app_field_t      search;
    int              searching;       /* the items are search results */
    char             search_for[64];
    char             status[200];
    uint8_t          prev_buttons;
    uint64_t         last_click_ms;
    int              last_click_row;
    int              drag_thumb;      /* scrollbar drag */
    int32_t          drag_off;
    int              addr_drag;
    int              load_failed;
    int              recycle_full;
    uint32_t         seen_gen;        /* s_fs_gen when last loaded */
    char             ejecting;        /* the drive being let go, or 0 */
    uint32_t         seen_mounts;     /* vfs_mount_generation() then */
    /* view */
    int              view, sort_key, sort_desc, pane_on, pc_open;
    int              hover_item;
    struct ex_hit    hits[EX_HITS];
    int              nhits, hover_hit;
    char             crumb_path[12][EX_PATH_MAX / 2];
    /* tabs: the active one lives in the fields above */
    struct ex_tab   *tabs;
    int              ntab, ctab;
    char             tab_title[EX_TABS][40];
    /* rename in place */
    int              ren;             /* item being renamed, -1 none */
    app_field_t      ren_field;
    /* menus and dialogs */
    app_menu_t       menu;
    app_dialog_t     dlg;
    struct ex_job   *job;
    uint64_t         job_paint_ms;
};

#define DRIVE_FLAG 0x80
#define SEL_ONE  "\xc3\xa9l\xc3\xa9ment s\xc3\xa9lectionn\xc3\xa9"
#define SEL_MANY "\xc3\xa9l\xc3\xa9ments s\xc3\xa9lectionn\xc3\xa9s"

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

static int is_home(const char *p) { return p[0] == ':' && p[1] == ':'; }
#define IS_PC(x)    (!(x)->path[0])
#define IS_HOME(x)  (is_home((x)->path))
#define IS_DIR(x)   ((x)->path[0] && !is_home((x)->path))

static const char *display_name(const struct explorer *x, const struct ex_entry *e);
static void drive_label(char d, char *out, uint32_t cap);
static const char *type_label(const struct ex_entry *e);
static const struct explorer *s_sort_x;     /* the folder being sorted (compositor thread only) */

/* Folders first, then by the chosen key (ties by name). */
static int ent_less(const struct ex_entry *a, const struct ex_entry *b)
{
    int da = a->type != VFS_FILE, db = b->type != VFS_FILE;
    if (da != db) return da > db;
    int r = 0;
    switch (s_sort_x->sort_key) {
    case S_DATE: r = a->mtime < b->mtime ? -1 : a->mtime > b->mtime; break;
    case S_TYPE: r = name_cmp(type_label(a), type_label(b)); break;
    case S_SIZE: r = a->size < b->size ? -1 : a->size > b->size; break;
    default: break;
    }
    if (!r) r = name_cmp(display_name(s_sort_x, a), display_name(s_sort_x, b));
    return s_sort_x->sort_desc ? r > 0 : r < 0;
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
#define EXT_AUDIO "mp3 wav ogg flac m4a"
#define EXT_VIDEO "mp4 m4v mov mkv avi mpg mpeg webm"

static int is_recycle(const char *path) { return !name_cmp(path, FO_RECYCLE) || !name_cmp(path, FO_RECYCLE "\\"); }

static system_icon_t icon_for(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return ICON_DESKTOP_COMPUTER;
    if (e->type == VFS_DIRECTORY) {
        if (IS_DIR(x) && !name_cmp(x->path, "C:\\") && !name_cmp(e->name, "Recycle"))
            return x->recycle_full ? ICON_RECYCLE_BIN_FULL : ICON_RECYCLE_BIN_EMPTY;
        return ICON_FOLDER_CLOSED;
    }
    if (ext_is(e->name, EXT_PROG)) return ICON_EXE_DEFAULT;
    if (ext_is(e->name, "fapp")) return ICON_EXE_DEFAULT;
    if (ext_is(e->name, EXT_TEXT) || ext_is(e->name, EXT_WEB)) return ICON_TEXT_FILE;
    return ICON_FILE_DEFAULT;
}

/* A FarfaOS icon for the bigger views, or -1 (then the system icon). */
static int farfa_icon_for(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return FI_DRIVE;
    if (e->type == VFS_DIRECTORY) {
        const char *p = e->full ? e->full : NULL;
        char buf[EX_PATH_MAX];
        if (!p) {
            if (!IS_DIR(x) || fo_join(x->path, e->name, buf)) return FI_FOLDER;
            p = buf;
        }
        static const struct { const char *path; int icon; } uf[] = {
            { "C:\\Users\\Default\\Desktop", FI_F_DESK }, { "C:\\Users\\Default\\Documents", FI_F_DOCS },
            { "C:\\Users\\Default\\Downloads", FI_F_DL }, { "C:\\Users\\Default\\Pictures", FI_F_PICS },
            { "C:\\Users\\Default\\Music", FI_F_MUSIC }, { "C:\\Users\\Default\\Videos", FI_F_VIDEOS },
            { "C:\\Users\\Default\\3D Objects", FI_F_3D }, { "C:\\Recycle", FI_TRASH },
        };
        for (unsigned i = 0; i < sizeof uf / sizeof uf[0]; i++)
            if (!name_cmp(p, uf[i].path)) return uf[i].icon == FI_TRASH && x->recycle_full ? FI_TRASH_FULL : uf[i].icon;
        return FI_FOLDER;
    }
    if (ext_is(e->name, EXT_IMAGE)) return FI_IMAGE;
    if (ext_is(e->name, EXT_AUDIO)) return FI_AUDIO;
    if (ext_is(e->name, EXT_VIDEO)) return FI_VIDEO;
    if (ext_is(e->name, "pdf")) return FI_PDF;
    if (ext_is(e->name, "lua")) return FI_LUA;
    if (ext_is(e->name, "fapp")) return FI_LUAAPP;
    if (ext_is(e->name, EXT_WEB)) return FI_WEB;
    if (ext_is(e->name, EXT_TEXT)) return FI_DOC;
    return -1;
}

static const char *type_label(const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return "Disque local";
    if (e->type == VFS_DIRECTORY) return "Dossier de fichiers";
    if (ext_is(e->name, EXT_WEB)) return "Page web";
    if (ext_is(e->name, "lua")) return "Programme Lua";
    if (ext_is(e->name, "fapp")) return "Paquet d'application";
    if (ext_is(e->name, "txt")) return "Document texte";
    if (ext_is(e->name, EXT_TEXT)) return "Texte";
    if (ext_is(e->name, "png")) return "Image PNG";
    if (ext_is(e->name, "jpg jpeg")) return "Image JPEG";
    if (ext_is(e->name, EXT_IMAGE)) return "Image";
    if (ext_is(e->name, EXT_AUDIO)) return "Fichier audio";
    if (ext_is(e->name, EXT_VIDEO)) return "Fichier vid\xc3\xa9o";
    if (ext_is(e->name, "pdf")) return "Document PDF";
    if (ext_is(e->name, "exe")) return "Application";
    if (ext_is(e->name, "dll sys")) return "Biblioth\xc3\xa8que";
    if (ext_is(e->name, "zip")) return "Dossier compress\xc3\xa9";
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

/* "22/12/2026 19:44" (or the formats chosen in Paramètres) in local time;
 * "" when the date is unknown. out: 40 bytes at least. */
static void fmt_date(uint32_t t, char *out)
{
    out[0] = 0;
    if (t < 946684800u) return;                       /* before 2000: seconds since boot */
    int64_t off = (int64_t)time_now_local() - (int64_t)time_now();
    if (off > 14 * 3600 || off < -14 * 3600) off = 0;
    struct datetime d;
    time_to_datetime((time_t)((int64_t)t + off), 0, &d);
    char tm[12];
    app_fmt_date(out, 24, d.year, d.month, d.day);         /* Paramètres > Date, heure et région */
    app_fmt_time(tm, sizeof tm, d.hour, d.minute);
    uint32_t o = (uint32_t)strlen(out);
    out[o++] = ' ';
    memcpy(out + o, tm, strlen(tm) + 1);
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

/* The name shown for a folder path's last part ("" for none). */
static const char *shown_for(const char *dir, const char *name)
{
    for (unsigned i = 0; i < sizeof shown_names / sizeof shown_names[0]; i++)
        if (!name_cmp(dir, shown_names[i].dir) && !name_cmp(name, shown_names[i].real))
            return shown_names[i].shown;
    return NULL;
}

static const char *display_name(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type != VFS_DIRECTORY) return e->name;
    if (e->full) {
        char par[EX_PATH_MAX];
        fo_parent(e->full, par);
        const char *s = shown_for(par, fo_base(e->full));
        return s ? s : e->name;
    }
    if (!IS_DIR(x)) return e->name;
    const char *s = shown_for(x->path, e->name);
    return s ? s : e->name;
}

/* A system folder shown under another name: not renamed or deleted here. */
static int is_protected(const struct explorer *x, const struct ex_entry *e)
{
    if (e->type & DRIVE_FLAG) return 1;
    if (e->quick) return 1;
    if (display_name(x, e) != e->name) return 1;
    if (IS_DIR(x) && !name_cmp(x->path, "C:\\") &&
        (!name_cmp(e->name, "FarfaOS") || !name_cmp(e->name, "EFI") || !name_cmp(e->name, "System")))
        return 1;
    if (IS_DIR(x) && !name_cmp(x->path, "C:\\Users") && !name_cmp(e->name, "Default")) return 1;
    return 0;
}

/* Folders the Explorer does not show (system folders, like Windows hides its own). */
static int is_hidden(const char *dir, const char *name)
{
    if (name[0] == '.') return 1;
    if (!name_cmp(dir, "C:\\"))
        return !name_cmp(name, "FarfaOS") || !name_cmp(name, "EFI") || !name_cmp(name, "System") ||
               !name_cmp(name, "Temp") || !name_cmp(name, "tests");
    return name[0] == '.';
}

/* ---------------------------------------------------------------- loading */

static void free_entries(struct explorer *x)
{
    for (uint32_t i = 0; i < x->n; i++) {
        kfree(x->ent[i].origin); x->ent[i].origin = NULL;
        kfree(x->ent[i].full); x->ent[i].full = NULL;
    }
    x->n = 0;
}

static struct ex_entry *push(struct explorer *x, const char *name, uint8_t type, uint64_t size, uint32_t mtime)
{
    if (x->n >= EX_ENTRY_MAX) return NULL;
    if (x->n == x->cap) {
        uint32_t nc = x->cap ? x->cap * 2 : 64;
        struct ex_entry *ne = kmalloc(nc * sizeof *ne);
        if (!ne) return NULL;
        if (x->n) memcpy(ne, x->ent, x->n * sizeof *ne);
        kfree(x->ent);
        x->ent = ne;
        x->cap = nc;
    }
    struct ex_entry *e = &x->ent[x->n++];
    memset(e, 0, sizeof *e);
    uint32_t l = (uint32_t)strlen(name);
    if (l >= sizeof e->name) l = sizeof e->name - 1;
    memcpy(e->name, name, l);
    e->name[l] = 0;
    e->type = type;
    e->size = size;
    e->mtime = mtime;
    return e;
}

static char *dup_str(const char *s)
{
    uint32_t l = (uint32_t)strlen(s);
    char *d = kmalloc(l + 1);
    if (d) memcpy(d, s, l + 1);
    return d;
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
    char st[48];
    if (x->searching) fmt_count(x->n, "r\xc3\xa9sultat", "r\xc3\xa9sultats", st);
    else fmt_count(x->n, "\xc3\xa9l\xc3\xa9ment", "\xc3\xa9l\xc3\xa9ments", st);
    set_status(x, st);
}

/* The status line: the item count, then the selection. */
static void selection_status(struct explorer *x) { folder_summary(x); }

/* The place's name: tab titles, the window title, the search box hint. */
static void place_name(const char *path, char *out, uint32_t cap)
{
    const char *s;
    if (is_home(path)) s = "Accueil";
    else if (!path[0]) s = "Ce PC";
    else {
        uint32_t l = (uint32_t)strlen(path);
        if (l <= 3) { drive_label(path[0], out, cap); return; }      /* "C:\" */
        char par[EX_PATH_MAX];
        fo_parent(path, par);
        s = shown_for(par, fo_base(path));
        if (!s) s = fo_base(path);
    }
    uint32_t k = 0;
    while (s[k] && k + 1 < cap) { out[k] = s[k]; k++; }
    out[k] = 0;
}

static void set_title(struct explorer *x)
{
    char t[WM_TITLE_MAX], n[40];
    place_name(x->path, n, sizeof n);
    if (x->searching) {
        uint32_t o = 0;
        t[0] = 0;
        cat(t, sizeof t, &o, "R\xc3\xa9sultats de la recherche - Explorateur");
        wm_set_title(x->h, t);
        memcpy(x->tab_title[x->ctab], "Recherche", 10);
        return;
    }
    uint32_t o = 0;
    t[0] = 0;
    cat(t, sizeof t, &o, n);
    cat(t, sizeof t, &o, " - Explorateur de fichiers");
    wm_set_title(x->h, t);
    memcpy(x->tab_title[x->ctab], n, sizeof n < sizeof x->tab_title[0] ? sizeof n : sizeof x->tab_title[0]);
    x->tab_title[x->ctab][sizeof x->tab_title[0] - 1] = 0;
}

static const struct { const char *label; const char *path; int icon; } quick[] = {
    { "Bureau",           "C:\\Users\\Default\\Desktop",   FI_F_DESK },
    { "T\xc3\xa9l\xc3\xa9" "chargements", "C:\\Users\\Default\\Downloads", FI_F_DL },
    { "Documents",        "C:\\Users\\Default\\Documents", FI_F_DOCS },
    { "Images",           "C:\\Users\\Default\\Pictures",  FI_F_PICS },
    { "Musique",          "C:\\Users\\Default\\Music",     FI_F_MUSIC },
    { "Vid\xc3\xa9os",    "C:\\Users\\Default\\Videos",    FI_F_VIDEOS },
};
#define QUICK_N ((int)(sizeof quick / sizeof quick[0]))

static void load_home(struct explorer *x)
{
    for (int i = 0; i < QUICK_N; i++) {
        struct ex_entry *e = push(x, fo_base(quick[i].path), VFS_DIRECTORY, 0, 0);
        if (!e) break;
        e->quick = 1;
        e->full = dup_str(quick[i].path);
    }
    char p[260];
    uint64_t when;
    for (int i = 0; i < APP_RECENT_MAX && app_recent_get(i, p, sizeof p, &when); i++) {
        struct vfs_stat st;
        if (vfs_stat(p, &st) || st.type == VFS_DIRECTORY) continue;
        struct ex_entry *e = push(x, fo_base(p), VFS_FILE, st.size, st.mtime);
        if (!e) break;
        e->full = dup_str(p);
    }
}

static void load_pc(struct explorer *x)
{
    for (int d = 'A'; d <= 'Z'; d++) {
        if (!vfs_is_mounted(d)) continue;
        char nm[64];
        struct vfs_node *root = vfs_get_drive_root(d);
        char label[40];
        uint32_t o = 0;
        nm[0] = 0;
        if (root && vfs_volume_label(root, label, sizeof label) == 0 && label[0])
            cat(nm, sizeof nm, &o, fo_volume_label_shown(label));
        else cat(nm, sizeof nm, &o, "Disque local");
        cat(nm, sizeof nm, &o, " (");
        char dl[3] = { (char)d, ':', 0 };
        cat(nm, sizeof nm, &o, dl);
        cat(nm, sizeof nm, &o, ")");
        struct ex_entry *e = push(x, nm, DRIVE_FLAG, 0, 0);
        if (!e) break;
        e->full = dup_str(dl);
        struct vfs_volume_info vi;
        if (root && vfs_volume_info(root, &vi, VFS_VOLINFO_SIZE) == 0 && vi.total_units) {
            uint64_t ub = (uint64_t)vi.sectors_per_unit * vi.bytes_per_sector;
            e->vtotal = vi.total_units * ub;
            e->vfree = vi.free_units * ub;
        }
    }
}

/* Recursive search from x->path for names containing `q` (case aside). */
static int contains_ci(const char *s, const char *q)
{
    for (; *s; s++) {
        const char *a = s, *b = q;
        while (*a && *b && lc(*a) == lc(*b)) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static void search_walk(struct explorer *x, const char *dir, const char *q, int depth, uint32_t *visited)
{
    if (depth > 8 || *visited > 3000 || x->n >= 500) return;
    (*visited)++;
    struct vfs_node *d = vfs_open_listed(dir);
    if (!d) return;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!de) { vfs_close(d); return; }
    char (*sub)[FO_PATH_MAX] = kmalloc(32 * FO_PATH_MAX);
    uint32_t nsub = 0;
    for (uint32_t i = 0; i < 20000 && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..") || de->no_file || is_hidden(dir, de->name)) continue;
        char p[EX_PATH_MAX];
        if (fo_join(dir, de->name, p)) continue;
        int isdir = de->type == VFS_DIRECTORY;
        if (contains_ci(de->name, q)) {
            struct ex_entry *e = push(x, de->name, isdir ? VFS_DIRECTORY : VFS_FILE, de->has_stat ? de->st.size : 0,
                                      de->has_stat ? de->st.mtime : 0);
            if (!e) break;
            e->full = dup_str(p);
        }
        if (isdir && sub && nsub < 32 && !is_recycle(p)) memcpy(sub[nsub++], p, FO_PATH_MAX);
    }
    kfree(de);
    vfs_close(d);
    for (uint32_t i = 0; sub && i < nsub; i++) search_walk(x, sub[i], q, depth + 1, visited);
    kfree(sub);
}

/* Read the place again. `focus`: a name to select afterwards (or NULL). */
static void load_focus(struct explorer *x, const char *focus)
{
    free_entries(x);
    x->sel = -1; x->anchor = -1; x->hover_item = -1; x->load_failed = 0; x->ren = -1;
    x->seen_gen = s_fs_gen;
    x->seen_mounts = vfs_mount_generation();
    x->recycle_full = fo_recycle_has_items();
    s_sort_x = x;
    if (x->searching) {
        uint32_t visited = 0;
        search_walk(x, x->path[0] && !is_home(x->path) ? x->path : "C:\\Users\\Default", x->search_for, 0, &visited);
        sort_entries(x->ent, x->n);
    } else if (IS_HOME(x)) {
        load_home(x);
    } else if (IS_PC(x)) {
        load_pc(x);
    } else {
        int recycle = is_recycle(x->path);
        struct vfs_node *dir = vfs_open_listed(x->path);
        x->load_failed = !dir;
        if (dir) {
            struct vfs_dirent *de = kmalloc(sizeof *de);
            if (de) {
                for (uint32_t i = 0; i < 100000 && vfs_readdir_entry(dir, i, de) == VFS_DIR_ENTRY; i++) {
                    if (!strcmp(de->name, ".") || !strcmp(de->name, "..") || de->no_file) continue;
                    if (recycle && !name_cmp(de->name, fo_base(FO_RECYCLE_IDX))) continue;
                    if (is_hidden(x->path, de->name)) continue;
                    if (!push(x, de->name, de->type == VFS_DIRECTORY ? VFS_DIRECTORY : VFS_FILE,
                              de->has_stat ? de->st.size : 0, de->has_stat ? de->st.mtime : 0)) break;
                }
                kfree(de);
            }
            vfs_close(dir);
            sort_entries(x->ent, x->n);
            if (recycle)
                for (uint32_t i = 0; i < x->n; i++) {
                    char o[FO_PATH_MAX];
                    if (fo_recycle_origin(x->ent[i].name, o, sizeof o) == 0) x->ent[i].origin = dup_str(o);
                }
        }
    }
    folder_summary(x);
    if (x->load_failed) set_status(x, "Impossible d'ouvrir ce dossier.");
    app_field_set(&x->addr, IS_HOME(x) ? "Accueil" : IS_PC(x) ? "Ce PC" : x->path);
    set_title(x);
    int pick = -1;
    if (focus)
        for (uint32_t i = 0; i < x->n; i++)
            if (!name_cmp(x->ent[i].name, focus)) { pick = (int)i; break; }
    if (pick >= 0) select_only(x, pick);
}

static void load(struct explorer *x) { load_focus(x, NULL); }

static void norm_path(char *p)
{
    /* "c:" -> "C:\", forward slashes -> backslashes */
    if (is_home(p)) return;
    for (char *q = p; *q; q++) if (*q == '/') *q = '\\';
    if (p[0] >= 'a' && p[0] <= 'z' && p[1] == ':') p[0] = (char)(p[0] - 32);
    if (p[0] && p[1] == ':' && p[2] == 0) { p[2] = '\\'; p[3] = 0; }
}

static void go(struct explorer *x, const char *path, int record)
{
    if (record && !x->searching) {
        if (x->nback == EX_HIST) { memmove(x->back[0], x->back[1], (EX_HIST - 1) * EX_PATH_MAX); x->nback--; }
        memcpy(x->back[x->nback++], x->path, EX_PATH_MAX);
        x->nfwd = 0;
    }
    uint32_t l = (uint32_t)strlen(path);
    if (l >= EX_PATH_MAX - 2) return;
    if (x->searching) { x->searching = 0; app_field_set(&x->search, ""); x->search.focused = 0; }
    memmove(x->path, path, l + 1);
    norm_path(x->path);
    x->scroll = 0;
    load(x);
    appwin_invalidate(x->h);
}

static void go_back(struct explorer *x)
{
    if (x->searching) { char p[EX_PATH_MAX]; memcpy(p, x->path, EX_PATH_MAX); go(x, p, 0); return; }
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
    if (!IS_DIR(x)) return;
    char p[EX_PATH_MAX], from[VFS_MAX_NAME];
    uint32_t l = (uint32_t)strlen(x->path);
    if (l <= 3) { go(x, "", 1); return; }                      /* "C:\" -> Ce PC */
    const char *b = fo_base(x->path);
    uint32_t bl = (uint32_t)strlen(b);
    if (bl >= sizeof from) bl = sizeof from - 1;
    memcpy(from, b, bl);
    from[bl] = 0;
    if (bl && from[bl - 1] == '\\') from[bl - 1] = 0;
    fo_parent(x->path, p);
    go(x, p, 1);
    load_focus(x, from);                                       /* the folder we came from */
}

static void child_path(const struct explorer *x, const struct ex_entry *e, char *out)
{
    if (e->type & DRIVE_FLAG) {
        char d = e->full ? e->full[0] : e->name[0];
        out[0] = d; out[1] = ':'; out[2] = '\\'; out[3] = 0;
        return;
    }
    if (e->full) { uint32_t l = (uint32_t)strlen(e->full); if (l >= EX_PATH_MAX) l = EX_PATH_MAX - 1;
                   memcpy(out, e->full, l); out[l] = 0; return; }
    if (!IS_DIR(x) || fo_join(x->path, e->name, out)) out[0] = 0;
}

/* ------------------------------------------------------------------ tabs */

static void tab_save(struct explorer *x)
{
    struct ex_tab *t = &x->tabs[x->ctab];
    memcpy(t->path, x->path, EX_PATH_MAX);
    memcpy(t->back, x->back, sizeof t->back);
    memcpy(t->fwd, x->fwd, sizeof t->fwd);
    t->nback = x->nback; t->nfwd = x->nfwd; t->scroll = x->scroll; t->view = x->view;
}

static void tab_restore(struct explorer *x, int i)
{
    struct ex_tab *t = &x->tabs[i];
    x->ctab = i;
    memcpy(x->path, t->path, EX_PATH_MAX);
    memcpy(x->back, t->back, sizeof x->back);
    memcpy(x->fwd, t->fwd, sizeof x->fwd);
    x->nback = t->nback; x->nfwd = t->nfwd; x->view = t->view;
    x->searching = 0;
    app_field_set(&x->search, "");
    load(x);
    x->scroll = t->scroll;
}

static void tab_switch(struct explorer *x, int i)
{
    if (i < 0 || i >= x->ntab || i == x->ctab || x->ren >= 0) return;
    tab_save(x);
    tab_restore(x, i);
    appwin_invalidate(x->h);
}

static void tab_new(struct explorer *x, const char *path)
{
    if (x->ntab >= EX_TABS) { set_status(x, "8 onglets au plus dans une fen\xc3\xaatre."); return; }
    tab_save(x);
    struct ex_tab *t = &x->tabs[x->ntab];
    memset(t, 0, sizeof *t);
    uint32_t l = (uint32_t)strlen(path);
    if (l >= EX_PATH_MAX) l = EX_PATH_MAX - 1;
    memcpy(t->path, path, l);
    t->path[l] = 0;
    t->view = x->view;
    x->ntab++;
    tab_restore(x, x->ntab - 1);
    appwin_invalidate(x->h);
}

static void tab_close(struct explorer *x, int i)
{
    if (i < 0 || i >= x->ntab) return;
    if (x->ntab == 1) { app_close_window(x->h); return; }
    if (i != x->ctab) tab_save(x);
    memmove(&x->tabs[i], &x->tabs[i + 1], (size_t)(x->ntab - i - 1) * sizeof x->tabs[0]);
    memmove(x->tab_title[i], x->tab_title[i + 1], (size_t)(x->ntab - i - 1) * sizeof x->tab_title[0]);
    x->ntab--;
    int now = x->ctab;
    if (i < now) now--;
    else if (i == now && now >= x->ntab) now = x->ntab - 1;
    if (i == x->ctab || now != x->ctab) { x->ctab = now; tab_restore(x, now); }
    appwin_invalidate(x->h);
}

static void open_entry(struct explorer *x, int i)
{
    if (i < 0 || (uint32_t)i >= x->n) return;
    struct ex_entry *e = &x->ent[i];
    char p[EX_PATH_MAX];
    child_path(x, e, p);
    if (!p[0]) return;
    if (e->type != VFS_FILE) { go(x, p, 1); return; }
    if (IS_DIR(x) && !x->searching && is_recycle(x->path)) {
        set_status(x, "Restaurez d'abord ce fichier pour l'ouvrir.");
        appwin_invalidate(x->h);
        return;
    }
    {
        /* Paramètres > Applications > Applications par défaut (assoc.h) */
        int app = assoc_get(assoc_type_of(p));
        if (app == ASSOC_EXPLORATEUR) {
            set_status(x, "Ce type de fichier ne s'ouvre pas : c'est le choix fait dans Param\xc3\xa8tres > "
                          "Applications par d\xc3\xa9" "faut (clic droit : Ouvrir avec).");
            appwin_invalidate(x->h);
            return;
        }
        if (app != ASSOC_NONE) {
            if (app != ASSOC_TERMINAL && app != ASSOC_MESAPPS) app_recent_add(p);
            if (assoc_open_with(p, app) == 0) return;
        }
    }
    if (ext_is(e->name, EXT_AUDIO) || ext_is(e->name, EXT_VIDEO)) {
        set_status(x, "Le Lecteur lit les fichiers WAV et MP4 (H.264, AAC).");
        appwin_invalidate(x->h);
        return;
    }
    set_status(x, "Aucune application de FarfaOS ne sait encore ouvrir ce type de fichier "
                  "(clic droit : Ouvrir avec).");
    appwin_invalidate(x->h);
}

/* ----------------------------------------------------------- the layout */

/* the item area of the window, in client pixels */
struct ex_area { int32_t x, y, w, h; };

static int pane_w(const struct explorer *x, int W)
{
    return x->pane_on && W - EX_NAV_W > 560 ? EX_PANE_W : 0;
}

static struct ex_area item_area(const struct explorer *x)
{
    int W = (int)wm_get_client_width(x->h), H = (int)appwin_client_h(x->h);
    struct ex_area a;
    a.x = EX_NAV_W + 1;
    a.w = W - a.x - pane_w(x, W);
    a.y = EX_TOP;
    a.h = H - EX_TOP - EX_STATUS_H;
    if (a.w < 40) a.w = 40;
    if (a.h < 20) a.h = 20;
    return a;
}

static int list_view(const struct explorer *x)
{
    return (IS_DIR(x) || x->searching) && x->view == V_DETAILS;
}

/* the scrolled part: below the column headings in Details */
static int scroll_top(const struct explorer *x) { return list_view(x) ? EX_HEAD_H : 0; }

/* view cells: width, height */
static void cell_of(int view, int *cw, int *ch)
{
    switch (view) {
    case V_LARGE:  *cw = 148; *ch = 164; break;
    case V_MEDIUM: *cw = 104; *ch = 112; break;
    case V_LIST:   *cw = 260; *ch = 32;  break;
    case V_TILES:  *cw = 300; *ch = 76;  break;
    default:       *cw = 0;   *ch = EX_ROW_H; break;
    }
}

#define HOME_HEAD   44        /* a section heading on Accueil and Ce PC */
#define HOME_TILE_W 236
#define HOME_TILE_H 72
#define PC_TILE_W   300
#define PC_TILE_H   88

static int n_quick(const struct explorer *x)
{
    int n = 0;
    for (uint32_t i = 0; i < x->n; i++) n += x->ent[i].quick;
    return n;
}

/* Item i's rectangle, relative to the scrolled area's top-left (scroll 0). */
static void item_rect(const struct explorer *x, int i, int aw, int32_t *rx, int32_t *ry, int32_t *rw, int32_t *rh)
{
    if (IS_HOME(x) && !x->searching) {
        int nq = n_quick(x), cols = (aw - 24) / HOME_TILE_W;
        if (cols < 1) cols = 1;
        if (i < nq) {
            *rx = 16 + (i % cols) * HOME_TILE_W; *ry = HOME_HEAD + (i / cols) * (HOME_TILE_H + 6);
            *rw = HOME_TILE_W - 8; *rh = HOME_TILE_H;
            return;
        }
        int rows = (nq + cols - 1) / cols;
        int top = HOME_HEAD + rows * (HOME_TILE_H + 6) + 12 + HOME_HEAD + EX_HEAD_H;
        *rx = 8; *ry = top + (i - nq) * EX_ROW_H; *rw = aw - 24; *rh = EX_ROW_H;
        return;
    }
    if (IS_PC(x) && !x->searching) {
        int cols = (aw - 24) / PC_TILE_W;
        if (cols < 1) cols = 1;
        *rx = 16 + (i % cols) * PC_TILE_W; *ry = HOME_HEAD + (i / cols) * (PC_TILE_H + 8);
        *rw = PC_TILE_W - 12; *rh = PC_TILE_H;
        return;
    }
    if (x->view == V_DETAILS) { *rx = 4; *ry = 4 + i * EX_ROW_H; *rw = aw - 22; *rh = EX_ROW_H; return; }
    int cw, ch;
    cell_of(x->view, &cw, &ch);
    int cols = (aw - 16) / cw;
    if (cols < 1) cols = 1;
    *rx = 8 + (i % cols) * cw; *ry = 8 + (i / cols) * ch; *rw = cw - 4; *rh = ch - 4;
}

static int content_h(const struct explorer *x)
{
    struct ex_area a = item_area(x);
    if (!x->n) return 0;
    int32_t rx, ry, rw, rh;
    item_rect(x, (int)x->n - 1, a.w, &rx, &ry, &rw, &rh);
    return ry + rh + 12;
}

static int view_h(const struct explorer *x) { struct ex_area a = item_area(x); return a.h - scroll_top(x); }

static void clamp_scroll(struct explorer *x)
{
    int max = content_h(x) - view_h(x);
    if (max < 0) max = 0;
    if (x->scroll > max) x->scroll = max;
    if (x->scroll < 0) x->scroll = 0;
}

static void ensure_visible(struct explorer *x)
{
    if (x->sel < 0 || (uint32_t)x->sel >= x->n) return;
    struct ex_area a = item_area(x);
    int32_t rx, ry, rw, rh;
    item_rect(x, x->sel, a.w, &rx, &ry, &rw, &rh);
    int vh = view_h(x);
    if (ry < x->scroll) x->scroll = ry - 4;
    if (ry + rh > x->scroll + vh) x->scroll = ry + rh - vh + 4;
    clamp_scroll(x);
}

/* The item under client (cx, cy), or -1. */
static int item_at(const struct explorer *x, int32_t cx, int32_t cy)
{
    struct ex_area a = item_area(x);
    int st = scroll_top(x);
    if (cx < a.x || cx >= a.x + a.w || cy < a.y + st || cy >= a.y + a.h) return -1;
    int32_t px = cx - a.x, py = cy - a.y - st + x->scroll;
    for (uint32_t i = 0; i < x->n; i++) {
        int32_t rx, ry, rw, rh;
        item_rect(x, (int)i, a.w, &rx, &ry, &rw, &rh);
        if (py < ry - 200 && !(IS_HOME(x))) break;
        if (px >= rx && px < rx + rw && py >= ry && py < ry + rh) return (int)i;
    }
    return -1;
}

/* ------------------------------------------------------- navigation pane */

enum { NAV_HOME, NAV_GALLERY, NAV_SEP1, NAV_Q0, NAV_SEP2 = NAV_Q0 + QUICK_N, NAV_PC, NAV_DRIVES };
#define NAV_ROW 32

/* Make the user folders that an older disk image does not have yet. */
static void ensure_user_folders(void)
{
    static int done;
    if (done) return;
    done = 1;
    if (vfs_mkdir_listed("C:\\Users") || vfs_mkdir_listed("C:\\Users\\Default")) return;
    for (int i = 0; i < QUICK_N; i++) (void)vfs_mkdir_listed(quick[i].path);
    (void)vfs_mkdir_listed("C:\\Users\\Default\\3D Objects");
    (void)vfs_mkdir_listed(FO_RECYCLE);
}

/* ------------------------------------------------------------ commands */

static int busy(const struct explorer *x) { return x->job != NULL; }

/* What the place and the selection allow. */
static int can(const struct explorer *x, int cmd)
{
    uint32_t c = sel_count(x);
    int real = IS_DIR(x) && !x->load_failed && !x->searching;
    int found = x->searching;                      /* search results: real files elsewhere */
    int rec = real && is_recycle(x->path);
    int prot = 0, drives = 0, files = 0;
    for (uint32_t i = 0; i < x->n; i++)
        if (x->ent[i].selected) {
            if (is_protected(x, &x->ent[i])) prot = 1;
            if (x->ent[i].type & DRIVE_FLAG) drives = 1;
            if (x->ent[i].full && !x->ent[i].quick) files = 1;
        }
    int one_file = c == 1 && x->sel >= 0 && (uint32_t)x->sel < x->n && x->ent[x->sel].type == VFS_FILE;
    if (busy(x) && cmd != CMD_OPEN && cmd != CMD_PROPS && cmd != CMD_SELALL && cmd != CMD_REFRESH &&
        cmd < CMD_SORTMENU) return 0;
    switch (cmd) {
    case CMD_NEWDIR:
    case CMD_NEWMENU:
    case CMD_NEWTXT:
    case CMD_NEWHTML: return real && !rec;
    case CMD_EDIT:    return (real || found || IS_HOME(x)) && !rec && one_file &&   /* others: Ouvrir avec */
                             ext_is(x->ent[x->sel].name, EXT_TEXT " " EXT_WEB);
    case CMD_CUT:     return (real || found) && !rec && c && !prot;
    case CMD_COPY:    return (real || found || files) && !rec && c && !drives;
    case CMD_PASTE:   return real && !rec && s_clip.n;
    case CMD_RENAME:  return (real || found) && !rec && c == 1 && !prot;
    case CMD_DELETE:
    case CMD_DELETE_FOR_GOOD: return (real || found) && c && !prot;
    case CMD_RESTORE: return rec && c;
    case CMD_EMPTY:   return rec && x->n;
    case CMD_OPEN:    return c == 1;
    case CMD_OPENTAB:
    case CMD_OPENWIN: return c == 1 && x->sel >= 0 && x->ent[x->sel].type != VFS_FILE;
    case CMD_OPENLOC: return c == 1 && x->sel >= 0 && x->ent[x->sel].full && x->ent[x->sel].type == VFS_FILE;
    case CMD_OPENWITH: return (real || found || IS_HOME(x)) && !rec && one_file;
    case CMD_PROPS:   return real || found || c;
    case CMD_EJECT:   return c == 1 && drives && x->sel >= 0 && !x->ejecting && usb_can_eject(x->ent[x->sel].name[0]);
    case CMD_SELALL:
    case CMD_SELINV:  return x->n != 0;
    case CMD_SELNONE: return c != 0;
    case CMD_REFRESH: return 1;
    case CMD_COPYPATH: return c != 0 || real;
    case CMD_WALLPAPER: return (real || found || IS_HOME(x)) && !rec && one_file &&
                               ext_is(x->ent[x->sel].name, "jpg jpeg png bmp");
    default:          return cmd >= CMD_SORTMENU;
    }
}

static void do_cmd_ui(struct explorer *x, int cmd);

/* --------------------------------------------------------------- the jobs */

static void put_ref(struct explorer *x)
{
    if (__atomic_sub_fetch(&x->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        free_entries(x);
        kfree(x->ent);
        kfree(x->tabs);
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
    if (x->ejecting) {
        int r = usb_eject_result();
        if (!r) {
            wm_mark_dirty_internal();                        /* ask again next frame */
        } else if (!x->dlg.open) {
            x->ejecting = 0;
            const char *title = r > 0 ? "Vous pouvez retirer la cl\xc3\xa9" : "\xc3\x89jection impossible";
            const char *text = r > 0
                ? "Tout est \xc3\xa9" "crit. La cl\xc3\xa9 USB peut \xc3\xaatre d\xc3\xa9" "branch\xc3\xa9" "e."
                : "Des donn\xc3\xa9" "es n'ont pas pu \xc3\xaatre \xc3\xa9" "crites. "
                  "Ne retirez pas la cl\xc3\xa9 et r\xc3\xa9" "essayez.";
            app_dialog_show(&x->dlg, DLG_PROPS, title, text, NULL, "Fermer", 0);
            appwin_invalidate(h);
        }
    }
    if ((x->seen_gen != s_fs_gen || x->seen_mounts != vfs_mount_generation()) && x->ren < 0 && !x->dlg.open) {
        /* another window changed a folder, or a USB stick came or went: read
         * ours again, keep the focus */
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

/* A selected item lives off C: (no Corbeille there: deletions are for good). */
static int sel_off_c(struct explorer *x)
{
    for (uint32_t i = 0; i < x->n; i++)
        if (x->ent[i].selected) {
            char p[EX_PATH_MAX];
            child_path(x, &x->ent[i], p);
            if (lc(p[0]) != 'c') return 1;
        }
    return 0;
}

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
        char loc[EX_PATH_MAX];
        if (e->full && !(e->type & DRIVE_FLAG)) fo_parent(e->full, loc);
        else place_name(x->path, loc, sizeof loc);
        if (IS_DIR(x) && !e->full) cat(t, sizeof t, &o, x->path);
        else cat(t, sizeof t, &o, loc);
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
            struct vfs_node *root = vfs_get_drive_root(e->full ? e->full[0] : e->name[0]);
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
        static char place[40];
        place_name(x->path, place, sizeof place);
        title = IS_DIR(x) ? x->path : place;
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
        int for_good = cmd == CMD_DELETE_FOR_GOOD || (!x->searching && is_recycle(x->path)) || sel_off_c(x);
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
        cat(t, sizeof t, &o, sel_off_c(x) ? "Ce disque n'a pas de corbeille. " : "");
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
    case CMD_EJECT:
        x->ejecting = x->ent[x->sel].name[0];
        usb_eject(x->ejecting);
        set_status(x, "\xc3\x89jection en cours\xe2\x80\xa6");
        break;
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
    default: do_cmd_ui(x, cmd); break;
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


/* --------------------------------------------------------- hit regions */

static void add_hit(struct explorer *x, int32_t hx, int32_t hy, int32_t hw, int32_t hh, int kind, int arg)
{
    if (x->nhits >= EX_HITS) return;
    struct ex_hit *t = &x->hits[x->nhits++];
    t->x = (int16_t)hx; t->y = (int16_t)hy; t->w = (int16_t)hw; t->h = (int16_t)hh;
    t->kind = (uint8_t)kind; t->arg = (int16_t)arg;
}

static int hit_at(const struct explorer *x, int32_t cx, int32_t cy)
{
    for (int i = x->nhits - 1; i >= 0; i--) {
        const struct ex_hit *t = &x->hits[i];
        if (cx >= t->x && cx < t->x + t->w && cy >= t->y && cy < t->y + t->h) return i;
    }
    return -1;
}

static int hkey(int kind, int arg) { return kind << 16 | (arg & 0xFFFF); }
static int hov(const struct explorer *x, int kind, int arg) { return x->hover_hit == hkey(kind, arg); }

/* ------------------------------------------------------------ painting */

static void drive_label(char d, char *out, uint32_t cap)
{
    struct vfs_node *root = vfs_get_drive_root(d);
    char label[40];
    uint32_t o = 0;
    out[0] = 0;
    if (root && vfs_volume_label(root, label, sizeof label) == 0 && label[0])
        cat(out, cap, &o, fo_volume_label_shown(label));
    else cat(out, cap, &o, "Disque local");
    char dl[6] = { ' ', '(', d, ':', ')', 0 };
    cat(out, cap, &o, dl);
}

/* A place's 16-pixel icon: FarfaOS icons, the house and the magnifier as glyphs. */
#define PI_HOME   (-10)
#define PI_SEARCH (-11)
static void place_icon(app_canvas_t *c, int icon, int32_t ix, int32_t iy)
{
    if (icon == PI_HOME || icon == PI_SEARCH) {
        icon_bitmap_t *bm = icon_get_colored(icon == PI_HOME ? ICON_HOME : ICON_SEARCH, 16, 0xFF9FC9FFu);
        if (bm) icon_draw(&c->s, bm, ix, iy);
        return;
    }
    app_icon_farfa(c, icon, 16, ix, iy);
}

/* An item's icon at `size` pixels, centred in a size x size box at (ix, iy). */
static void draw_item_icon(app_canvas_t *c, const struct explorer *x, const struct ex_entry *e, int size,
                           int32_t ix, int32_t iy)
{
    int fi = farfa_icon_for(x, e);
    if (fi >= 0 && size <= 48) {
        uint32_t fs = size >= 40 ? 40 : size >= 24 ? 24 : 16;
        int32_t off = (size - (int)fs) / 2;
        app_icon_farfa(c, fi, fs, ix + off, iy + off);
        return;
    }
    icon_draw_scaled(&c->s, icon_for(x, e), ix, iy, (uint32_t)size);
}

static int is_cut(const struct explorer *x, const struct ex_entry *e)
{
    if (!s_clip.cut || !s_clip.n) return 0;
    char p[EX_PATH_MAX];
    child_path(x, e, p);
    for (uint32_t k = 0; k < s_clip.n; k++) if (!name_cmp(s_clip.p[k], p)) return 1;
    return 0;
}

enum { COL_NAME, COL_DATE, COL_TYPE, COL_SIZE, COL_ORIGIN, COL_LOC };
struct ex_col { int kind, sort, x, w; const char *label; };

/* The Details columns (x relative to the item area). */
static int columns(const struct explorer *x, int aw, struct ex_col *col, int home)
{
    int kinds[4], n = 0;
    kinds[n++] = COL_NAME;
    if (home || x->searching) { kinds[n++] = COL_LOC; kinds[n++] = COL_DATE; if (!home) kinds[n++] = COL_SIZE; }
    else if (IS_DIR(x) && is_recycle(x->path)) {
        kinds[n++] = COL_ORIGIN; kinds[n++] = COL_DATE; kinds[n++] = COL_SIZE;
    }
    else { kinds[n++] = COL_DATE; kinds[n++] = COL_TYPE; kinds[n++] = COL_SIZE; }
    static const int widths[] = { 0, 150, 170, 96, 240, 260 };
    static const int sorts[] = { S_NAME, S_DATE, S_TYPE, S_SIZE, -1, -1 };
    static const char *labels[] = { "Nom", "Modifi\xc3\xa9 le", "Type", "Taille", "Emplacement d'origine",
                                    "Emplacement" };
    while (n > 1) {                                     /* drop columns until the name fits */
        int rest = 0;
        for (int i = 1; i < n; i++) rest += widths[kinds[i]];
        if (aw - 26 - rest >= 200) break;
        n--;
    }
    int rest = 0;
    for (int i = 1; i < n; i++) rest += widths[kinds[i]];
    int xx = 4;
    for (int i = 0; i < n; i++) {
        col[i].kind = kinds[i];
        col[i].sort = home ? -1 : sorts[kinds[i]];
        col[i].w = i ? widths[kinds[i]] : aw - 26 - rest;
        col[i].x = xx;
        col[i].label = home && kinds[i] == COL_DATE ? "Modifi\xc3\xa9 le" : labels[kinds[i]];
        xx += col[i].w;
    }
    return n;
}

static void paint_cell(app_canvas_t *c, const struct explorer *x, const struct ex_entry *e, const struct ex_col *k,
                       int32_t y, uint32_t color)
{
    char t[EX_PATH_MAX];
    t[0] = 0;
    switch (k->kind) {
    case COL_DATE: fmt_date(e->mtime, t); break;
    case COL_TYPE: { const char *s = type_label(e); uint32_t o = 0; cat(t, sizeof t, &o, s); break; }
    case COL_SIZE:
        if (e->type == VFS_FILE) {
            fmt_size(e->size, t);
            int tw = app_text_w(t, 13, 0);
            app_text(c, k->x + k->w - 20 - tw, y, t, 13, 0, color);
        }
        return;
    case COL_ORIGIN: if (e->origin) fo_parent(e->origin, t); break;
    case COL_LOC: if (e->full) fo_parent(e->full, t); break;
    default: return;
    }
    (void)x;
    app_text_fit(c, k->x + 8, y, k->w - 16, t, 13, 0, color);
}

/* Item i's text area for an in-place rename, relative to the scrolled area. */
static void ren_rect(const struct explorer *x, int i, int aw, int32_t *rx, int32_t *ry, int32_t *rw, int32_t *rh)
{
    int32_t ix, iy, iw, ih;
    item_rect(x, i, aw, &ix, &iy, &iw, &ih);
    if (x->view == V_DETAILS) {
        struct ex_col col[4];
        columns(x, aw, col, 0);
        *rx = ix + 32; *ry = iy + 2; *rw = col[0].w - 40; *rh = ih - 4;
    } else if (x->view == V_LIST) {
        *rx = ix + 26; *ry = iy + 2; *rw = iw - 28; *rh = ih - 4;
    } else if (x->view == V_TILES) {
        *rx = ix + 60; *ry = iy + 6; *rw = iw - 64; *rh = 28;
    } else {
        int is = x->view == V_LARGE ? 96 : 48;
        *rx = ix + 2; *ry = iy + 8 + is + 4; *rw = iw - 4; *rh = 28;
    }
}

static void paint_items(app_canvas_t *lc_, struct explorer *x, int aw, int vh)
{
    int home = IS_HOME(x) && !x->searching, pc = IS_PC(x) && !x->searching;
    int rec = IS_DIR(x) && !x->searching && is_recycle(x->path);
    if (home) {
        int nq = n_quick(x), cols = (aw - 24) / HOME_TILE_W;
        if (cols < 1) cols = 1;
        app_text(lc_, 20, 14 - x->scroll, "Acc\xc3\xa8s rapide", 15, 1, AW_TEXT);
        int rows = (nq + cols - 1) / cols;
        int ry = HOME_HEAD + rows * (HOME_TILE_H + 6) + 12 - x->scroll;
        app_text(lc_, 20, ry + 14, "R\xc3\xa9" "cent", 15, 1, AW_TEXT);
        struct ex_col col[4];
        int nc = columns(x, aw, col, 1);
        int hy = ry + HOME_HEAD;
        for (int k = 0; k < nc; k++) app_text(lc_, col[k].x + (k ? 8 : 36), hy + 9, col[k].label, 13, 0, AW_TEXT3);
        app_fill(lc_, 8, hy + EX_HEAD_H - 1, aw - 24, 1, C_LINE);
        if ((int)x->n == nq)
            app_text(lc_, 44, hy + EX_HEAD_H + 10, "Les fichiers que vous ouvrez appara\xc3\xaetront ici.", 14, 0,
                     AW_TEXT3);
    }
    if (pc) app_text(lc_, 20, 14 - x->scroll, "P\xc3\xa9riph\xc3\xa9riques et lecteurs", 15, 1, AW_TEXT);

    struct ex_col col[4];
    int nc = columns(x, aw, col, home);
    for (int i = 0; i < (int)x->n; i++) {
        struct ex_entry *e = &x->ent[i];
        int32_t rx, ry, rw, rh;
        item_rect(x, i, aw, &rx, &ry, &rw, &rh);
        ry -= x->scroll;
        if (ry + rh < 0) continue;
        if (ry >= vh) { if (home && e->quick) continue; break; }
        int faded = is_cut(x, e);
        uint32_t tc = faded ? AW_TEXT3 : AW_TEXT;
        int tile = (home && e->quick) || pc;
        if (e->selected) app_round(lc_, rx, ry + 1, rw, rh - 2, 4, AW_SEL);
        else if (i == x->hover_item) app_round(lc_, rx, ry + 1, rw, rh - 2, 4, tile ? 0x22FFFFFFu : AW_HOVER);
        else if (tile) app_round(lc_, rx, ry + 1, rw, rh - 2, 6, 0xFF262626u);
        if (i == x->sel && !e->selected) app_frame(lc_, rx, ry + 1, rw, rh - 2, AW_BORDER);
        if (pc) {
            draw_item_icon(lc_, x, e, 40, rx + 14, ry + 14);
            app_text_fit(lc_, rx + 68, ry + 12, rw - 80, e->name, 14, 0, AW_TEXT);
            if (e->vtotal) {
                int bw = rw - 84;
                uint64_t used = e->vtotal - e->vfree;
                int fill = (int)(used * (uint64_t)bw / e->vtotal);
                uint32_t bc = used * 10 > e->vtotal * 9 ? 0xFFE0524Bu : AW_ACCENT;
                app_round(lc_, rx + 68, ry + 38, bw, 12, 2, 0xFF3A3A3Au);
                if (fill > 0) app_round(lc_, rx + 68, ry + 38, fill, 12, 2, bc);
                char a[24], b[24], t[80];
                uint32_t o = 0;
                fmt_size(e->vfree, a);
                fmt_size(e->vtotal, b);
                t[0] = 0;
                cat(t, sizeof t, &o, a); cat(t, sizeof t, &o, " disponibles sur "); cat(t, sizeof t, &o, b);
                app_text_fit(lc_, rx + 68, ry + 58, rw - 80, t, 12, 0, AW_TEXT3);
            }
            continue;
        }
        if (home && e->quick) {
            draw_item_icon(lc_, x, e, 40, rx + 14, ry + 16);
            app_text_fit(lc_, rx + 66, ry + 16, rw - 80, display_name(x, e), 14, 0, AW_TEXT);
            app_text_fit(lc_, rx + 66, ry + 38, rw - 100, "Stock\xc3\xa9 localement", 12, 0, AW_TEXT3);
            icon_bitmap_t *pin = icon_get_colored(ICON_PIN, 16, AW_TEXT3);
            if (pin) icon_draw(&lc_->s, pin, rx + rw - 26, ry + 40);
            continue;
        }
        if (home || x->view == V_DETAILS) {
            draw_item_icon(lc_, x, e, 16, rx + 10, ry + 8);
            if (faded) app_fill(lc_, rx + 10, ry + 8, 16, 16, 0x90202020u);
            for (int k = 0; k < nc; k++) {
                if (k == 0) {
                    if (i != x->ren) app_text_fit(lc_, rx + 34, ry + 7, col[0].w - 44, display_name(x, e), 14, 0, tc);
                } else {
                    paint_cell(lc_, x, e, &col[k], ry + 8, AW_TEXT3);
                }
            }
            continue;
        }
        if (x->view == V_LIST) {
            draw_item_icon(lc_, x, e, 16, rx + 6, ry + 7);
            if (i != x->ren) app_text_fit(lc_, rx + 30, ry + 6, rw - 34, display_name(x, e), 14, 0, tc);
            continue;
        }
        if (x->view == V_TILES) {
            draw_item_icon(lc_, x, e, 48, rx + 6, ry + 12);
            if (i != x->ren) app_text_fit(lc_, rx + 62, ry + 10, rw - 68, display_name(x, e), 14, 0, tc);
            app_text_fit(lc_, rx + 62, ry + 30, rw - 68, type_label(e), 12, 0, AW_TEXT3);
            if (e->type == VFS_FILE) {
                char sz[24];
                fmt_size(e->size, sz);
                app_text(lc_, rx + 62, ry + 48, sz, 12, 0, AW_TEXT3);
            }
            continue;
        }
        int is = x->view == V_LARGE ? 96 : 48;
        draw_item_icon(lc_, x, e, is, rx + (rw - is) / 2, ry + 8);
        if (faded) app_fill(lc_, rx + (rw - is) / 2, ry + 8, is, is, 0x90202020u);
        if (i != x->ren) {
            const char *nm = display_name(x, e);
            int tw = app_text_w(nm, 13, 0);
            int tx = tw < rw - 8 ? rx + (rw - tw) / 2 : rx + 4;
            app_text_fit(lc_, tx, ry + 8 + is + 8, rw - 8, nm, 13, 0, tc);
        }
    }
    if (x->ren >= 0 && x->ren < (int)x->n) {
        int32_t fx, fy, fw, fh;
        ren_rect(x, x->ren, aw, &fx, &fy, &fw, &fh);
        app_field_paint(lc_, &x->ren_field, fx, fy - x->scroll, fw, fh, NULL);
    }
    if (!x->n && !home)
        app_text(lc_, 40, 24, x->load_failed ? "Ce dossier n'existe pas ou ne peut pas \xc3\xaatre lu." :
                 x->searching ? "Aucun \xc3\xa9l\xc3\xa9ment ne correspond \xc3\xa0 votre recherche." :
                 rec ? "La corbeille est vide." : pc ? "Aucun disque." : "Ce dossier est vide.", 14, 0, AW_TEXT3);
}

static void paint_pane(app_canvas_t *c, struct explorer *x, int px, int py, int pw, int ph)
{
    app_fill(c, px, py, pw, ph, C_BODY);
    app_fill(c, px, py, 1, ph, C_LINE);
    uint32_t n = sel_count(x);
    int ix = px + 24, y = py + 24, tw = pw - 48;
    if (n == 1 && x->sel >= 0 && (uint32_t)x->sel < x->n) {
        struct ex_entry *e = &x->ent[x->sel];
        icon_draw_scaled(&c->s, icon_for(x, e), px + (pw - 96) / 2, y, 96);
        y += 116;
        y += 22 * app_text_wrap(c, ix, y, tw, display_name(x, e), 16, 1, AW_TEXT, 22);
        y += 4;
        app_text_fit(c, ix, y, tw, type_label(e), 13, 0, AW_TEXT3);
        y += 34;
        app_text(c, ix, y, "D\xc3\xa9tails", 14, 1, AW_TEXT);
        y += 28;
        char v[EX_PATH_MAX];
        struct { const char *k; int kind; } rows[] = {
            { "Taille", 0 }, { "Modifi\xc3\xa9 le", 1 }, { "Emplacement", 2 }, { "Vient de", 3 },
        };
        for (unsigned r = 0; r < sizeof rows / sizeof rows[0]; r++) {
            v[0] = 0;
            if (rows[r].kind == 0 && e->type == VFS_FILE) fmt_size(e->size, v);
            if (rows[r].kind == 0 && (e->type & DRIVE_FLAG) && e->vtotal) fmt_size(e->vtotal, v);
            if (rows[r].kind == 1) fmt_date(e->mtime, v);
            if (rows[r].kind == 2) {
                if (e->full && !(e->type & DRIVE_FLAG)) fo_parent(e->full, v);
                else if (IS_DIR(x)) { uint32_t o = 0; cat(v, sizeof v, &o, x->path); }
            }
            if (rows[r].kind == 3 && e->origin) fo_parent(e->origin, v);
            if (!v[0]) continue;
            app_text(c, ix, y, rows[r].k, 12, 0, AW_TEXT3);
            y += 18;
            y += 18 * app_text_wrap(c, ix, y, tw, v, 13, 0, AW_TEXT2, 18);
            y += 10;
            if (y > py + ph - 30) break;
        }
        return;
    }
    if (n > 1) {
        icon_draw_scaled(&c->s, ICON_FILE_DEFAULT, px + (pw - 96) / 2, y, 96);
        y += 116;
        char a[48];
        fmt_count(n, SEL_ONE, SEL_MANY, a);
        app_text_fit(c, ix, y, tw, a, 16, 1, AW_TEXT);
        uint64_t total = 0;
        int dirs = 0;
        for (uint32_t i = 0; i < x->n; i++)
            if (x->ent[i].selected) { if (x->ent[i].type == VFS_FILE) total += x->ent[i].size; else dirs = 1; }
        if (!dirs) {
            char sz[24];
            fmt_size(total, sz);
            app_text(c, ix, y + 30, "Taille totale", 12, 0, AW_TEXT3);
            app_text(c, ix, y + 48, sz, 13, 0, AW_TEXT2);
        }
        return;
    }
    app_icon_farfa(c, IS_PC(x) ? FI_DRIVE : IS_HOME(x) ? FI_FILES : FI_FOLDER, 40,
                   px + (pw - 40) / 2, py + ph / 2 - 80);
    app_text_wrap(c, ix, py + ph / 2 - 20, tw, "S\xc3\xa9lectionnez un fichier pour en afficher les d\xc3\xa9tails.",
                  14, 0, AW_TEXT3, 20);
}

/* A small rename glyph: a text box with a caret. */
static void glyph_rename(app_canvas_t *c, int32_t gx, int32_t gy, uint32_t col)
{
    app_frame(c, gx, gy + 4, 16, 9, col);
    app_fill(c, gx + 10, gy + 1, 1, 15, col);
    app_fill(c, gx + 8, gy + 1, 5, 1, col);
    app_fill(c, gx + 8, gy + 15, 5, 1, col);
}

/* A command bar button: icon and/or label, with an optional drop-down chevron. */
static int cmd_button(app_canvas_t *c, struct explorer *x, int32_t bx, int cmd, system_icon_t icon, const char *label,
                      int chevron, int on)
{
    int en = can(x, cmd);
    int w = 40;
    if (label) w = 12 + ((int)icon != -1 ? 24 : 0) + app_text_w(label, 14, 0) + (chevron ? 22 : 0) + 12;
    int32_t by = EX_TAB_H + EX_ADDR_H + 6;
    int bh = EX_CMD_H - 12;
    if (on) app_round(c, bx, by, w, bh, 4, AW_PRESS);
    else if (en && hov(x, HT_CMD, cmd)) app_round(c, bx, by, w, bh, 4, AW_HOVER);
    uint32_t col = en ? AW_TEXT : 0xFF5A5A5Au;
    int32_t tx = bx + 12;
    if (icon == (system_icon_t)-2) {
        glyph_rename(c, label ? tx : bx + 12, by + (bh - 16) / 2, col);
        tx += 24;
    } else if ((int)icon >= 0) {
        uint32_t ic = !en ? col : cmd == CMD_DELETE || cmd == CMD_EMPTY ? 0xFFFF8A80u :
                      cmd == CMD_NEWMENU ? AW_ACCENT : AW_TEXT;
        icon_bitmap_t *bm = icon_get_colored(icon, 16, ic);
        if (bm) icon_draw(&c->s, bm, label ? tx : bx + 12, by + (bh - 16) / 2);
        tx += 24;
    }
    if (label) {
        app_text(c, tx, by + (bh - app_text_h(14, 0)) / 2 + 1, label, 14, 0, col);
        if (chevron) {
            icon_bitmap_t *bm = icon_get_colored(ICON_CHEVRON_DOWN, 16, AW_TEXT3);
            if (bm) icon_draw(&c->s, bm, bx + w - 26, by + (bh - 16) / 2);
        }
    }
    add_hit(x, bx, by, w, bh, HT_CMD, cmd);
    return w;
}

#define NO_ICON ((system_icon_t)-1)
#define RENAME_ICON ((system_icon_t)-2)

static void paint_cmdbar(app_canvas_t *c, struct explorer *x, int W)
{
    int32_t y = EX_TAB_H + EX_ADDR_H;
    app_fill(c, 0, y, W, EX_CMD_H, C_BAR);
    app_fill(c, 0, y + EX_CMD_H - 1, W, 1, C_LINE);
    int rec = IS_DIR(x) && !x->searching && is_recycle(x->path);
    int32_t bx = 10;
    int sy = y + 12, sh = EX_CMD_H - 24;
    bx += cmd_button(c, x, bx, CMD_NEWMENU, ICON_ADD, "Nouveau", 1, x->menu.open == 2) + 6;
    app_fill(c, bx, sy, 1, sh, AW_BORDER);
    bx += 7;
    bx += cmd_button(c, x, bx, CMD_CUT, ICON_CUT, NULL, 0, 0);
    bx += cmd_button(c, x, bx, CMD_COPY, ICON_COPY, NULL, 0, 0);
    bx += cmd_button(c, x, bx, CMD_PASTE, ICON_PASTE, NULL, 0, 0);
    bx += cmd_button(c, x, bx, CMD_RENAME, RENAME_ICON, NULL, 0, 0);
    bx += cmd_button(c, x, bx, CMD_DELETE, ICON_DELETE, NULL, 0, 0) + 6;
    app_fill(c, bx, sy, 1, sh, AW_BORDER);
    bx += 7;
    if (rec) {
        bx += cmd_button(c, x, bx, CMD_EMPTY, ICON_DELETE, "Vider la corbeille", 0, 0);
        bx += cmd_button(c, x, bx, CMD_RESTORE, ICON_UNDO, "Restaurer", 0, 0) + 6;
        app_fill(c, bx, sy, 1, sh, AW_BORDER);
        bx += 7;
    }
    bx += cmd_button(c, x, bx, CMD_SORTMENU, ICON_SORT, "Trier", 1, x->menu.open == 3);
    bx += cmd_button(c, x, bx, CMD_VIEWMENU, ICON_LIST, "Afficher", 1, x->menu.open == 4) + 6;
    app_fill(c, bx, sy, 1, sh, AW_BORDER);
    bx += 7;
    bx += cmd_button(c, x, bx, CMD_MOREMENU, NO_ICON, "\xe2\x80\xa6", 0, x->menu.open == 5);
    int dw = 12 + 24 + app_text_w("D\xc3\xa9tails", 14, 0) + 12;
    if (W - dw - 10 > bx + 10) cmd_button(c, x, W - dw - 10, CMD_PANE, ICON_INFO, "D\xc3\xa9tails", 0, x->pane_on);
}

static void paint_tabs(app_canvas_t *c, struct explorer *x, int W)
{
    app_fill(c, 0, 0, W, EX_TAB_H, C_CHROME);
    int avail = W - 70, tw = x->ntab ? avail / x->ntab : avail;
    if (tw > 240) tw = 240;
    if (tw < 90) tw = 90;
    int32_t tx = 8;
    for (int i = 0; i < x->ntab; i++) {
        int act = i == x->ctab;
        if (act) {
            app_round(c, tx, 6, tw, EX_TAB_H, 8, C_BAR);
        } else {
            if (hov(x, HT_TAB, i) || hov(x, HT_TABX, i)) app_round(c, tx + 2, 8, tw - 4, EX_TAB_H - 14, 6, AW_HOVER);
            if (i + 1 != x->ctab && i + 1 < x->ntab) app_fill(c, tx + tw - 1, 14, 1, 14, AW_BORDER);
        }
        const char *path = act ? x->path : x->tabs[i].path;
        int fi = is_home(path) ? PI_HOME : !path[0] ? FI_DRIVE : FI_FOLDER;
        if (act && x->searching) fi = PI_SEARCH;
        place_icon(c, fi, tx + 12, 14);
        app_text_fit(c, tx + 36, 13, tw - 70, x->tab_title[i], 13, 0, act ? AW_TEXT : AW_TEXT2);
        int32_t xx = tx + tw - 30;
        if (hov(x, HT_TABX, i)) app_round(c, xx, 10, 24, 22, 4, AW_HOVER);
        icon_bitmap_t *bm = icon_get_colored(ICON_CLOSE, 16, AW_TEXT2);
        if (bm) icon_draw(&c->s, bm, xx + 4, 13);
        add_hit(x, tx, 6, tw - 32, EX_TAB_H - 6, HT_TAB, i);
        add_hit(x, xx, 8, 26, 26, HT_TABX, i);
        tx += tw;
    }
    if (x->ntab < EX_TABS) {
        if (hov(x, HT_TABNEW, 0)) app_round(c, tx + 6, 9, 30, 26, 4, AW_HOVER);
        icon_bitmap_t *bm = icon_get_colored(ICON_ADD, 16, AW_TEXT);
        if (bm) icon_draw(&c->s, bm, tx + 13, 14);
        add_hit(x, tx + 6, 9, 30, 26, HT_TABNEW, 0);
    }
}

/* The parts of the address: names shown and the paths they open. */
static int crumbs(struct explorer *x, const char **names, char (*own)[40])
{
    int n = 0;
    if (IS_HOME(x)) { names[n] = "Accueil"; memcpy(x->crumb_path[n++], HOME_PATH, sizeof HOME_PATH); return n; }
    names[n] = "Ce PC";
    x->crumb_path[n++][0] = 0;
    if (IS_PC(x)) return n;
    const char *p = x->path;
    char d = p[0];
    drive_label(d, own[0], sizeof own[0]);
    names[n] = own[0];
    x->crumb_path[n][0] = d; x->crumb_path[n][1] = ':'; x->crumb_path[n][2] = '\\'; x->crumb_path[n][3] = 0;
    n++;
    uint32_t i = 3, start = 3;
    while (n < 12) {
        if (p[i] == '\\' || p[i] == 0) {
            if (i > start) {
                uint32_t l = i < sizeof x->crumb_path[0] - 1 ? i : sizeof x->crumb_path[0] - 1;
                memcpy(x->crumb_path[n], p, l);
                x->crumb_path[n][l] = 0;
                char par[EX_PATH_MAX];
                fo_parent(x->crumb_path[n], par);
                const char *s = shown_for(par, fo_base(x->crumb_path[n]));
                if (s) names[n] = s;
                else {
                    uint32_t k = 0;
                    while (k < i - start && k < sizeof own[0] - 1) { own[n][k] = p[start + k]; k++; }
                    own[n][k] = 0;
                    names[n] = own[n];
                }
                n++;
            }
            if (!p[i]) break;
            start = i + 1;
        }
        i++;
    }
    return n;
}

static void paint_address(app_canvas_t *c, struct explorer *x, int W)
{
    int32_t y = EX_TAB_H;
    app_fill(c, 0, y, W, EX_ADDR_H, C_BAR);
    static const system_icon_t ic[4] = { ICON_BACK, ICON_FORWARD, ICON_UP, ICON_REFRESH };
    int on[4] = { x->nback > 0 || x->searching, x->nfwd > 0, IS_DIR(x), 1 };
    static const int kinds[4] = { HT_BACK, HT_FWD, HT_UP, HT_REFRESH };
    for (int i = 0; i < 4; i++) {
        int32_t bx = 8 + i * 36;
        if (on[i] && hov(x, kinds[i], 0)) app_round(c, bx, y + 8, 32, 32, 4, AW_HOVER);
        icon_bitmap_t *bm = icon_get_colored(ic[i], 16, on[i] ? AW_TEXT : 0xFF5A5A5Au);
        if (bm) icon_draw(&c->s, bm, bx + 8, y + 16);
        add_hit(x, bx, y + 8, 32, 32, kinds[i], 0);
    }
    int sw = W / 4;
    if (sw > 300) sw = 300;
    if (sw < 150) sw = 150;
    int32_t ax = 156, aw = W - ax - sw - 18;
    if (aw < 120) aw = 120;
    if (x->addr.focused) {
        app_field_paint(c, &x->addr, ax, y + 8, aw, 32, NULL);
    } else {
        app_round(c, ax, y + 8, aw, 32, 4, C_BOX);
        add_hit(x, ax, y + 8, aw, 32, HT_ADDR, 0);
        const char *names[12];
        char own[12][40];
        int n = crumbs(x, names, own);
        int fi = x->searching ? PI_SEARCH : IS_HOME(x) ? PI_HOME : IS_PC(x) ? FI_DRIVE : FI_FOLDER;
        place_icon(c, fi, ax + 10, y + 16);
        int32_t cx = ax + 34;
        if (x->searching) {
            char t[120], pl[40];
            uint32_t o = 0;
            place_name(x->path[0] && !is_home(x->path) ? x->path : "C:\\Users\\Default", pl, sizeof pl);
            t[0] = 0;
            cat(t, sizeof t, &o, "R\xc3\xa9sultats de la recherche dans ");
            cat(t, sizeof t, &o, pl);
            app_text_fit(c, cx + 4, y + 15, aw - 44, t, 14, 0, AW_TEXT);
        } else {
            /* the last parts that fit */
            int first = 0, total = 0;
            for (int i = n - 1; i >= 0; i--) {
                total += app_text_w(names[i], 14, 0) + 32;
                if (total > aw - 50) { first = i + 1; break; }
            }
            if (first >= n) first = n - 1;
            for (int i = first; i < n; i++) {
                int tw = app_text_w(names[i], 14, 0);
                if (hov(x, HT_CRUMB, i)) app_round(c, cx, y + 12, tw + 12, 24, 4, AW_HOVER);
                app_text_fit(c, cx + 6, y + 15, aw - (cx - ax) - 12, names[i], 14, 0, AW_TEXT);
                add_hit(x, cx, y + 12, tw + 12, 24, HT_CRUMB, i);
                cx += tw + 12;
                if (i + 1 < n || n == 1) {
                    icon_bitmap_t *bm = icon_get_colored(ICON_CHEVRON_RIGHT, 16, AW_TEXT3);
                    if (bm) icon_draw(&c->s, bm, cx + 2, y + 16);
                    cx += 20;
                }
            }
        }
    }
    int32_t sx = W - sw - 10;
    char ph[64], pl[40];
    uint32_t o = 0;
    place_name(x->path, pl, sizeof pl);
    ph[0] = 0;
    cat(ph, sizeof ph, &o, "Rechercher dans ");
    cat(ph, sizeof ph, &o, pl);
    if (x->search.focused || x->search.len) {
        app_field_paint(c, &x->search, sx, y + 8, sw, 32, ph);
    } else {
        app_round(c, sx, y + 8, sw, 32, 4, C_BOX);
        app_text_fit(c, sx + 12, y + 15, sw - 44, ph, 14, 0, AW_TEXT3);
        icon_bitmap_t *bm = icon_get_colored(ICON_SEARCH, 16, AW_TEXT2);
        if (bm) icon_draw(&c->s, bm, sx + sw - 28, y + 16);
    }
    add_hit(x, sx, y + 8, sw, 32, HT_SEARCH, 0);
}

/* the rows of the navigation pane */
struct nav_row { int kind, arg; const char *label; int icon; int indent; const char *path; char drive[4]; };
enum { NR_HOME, NR_GALLERY, NR_QUICK, NR_RECYCLE, NR_PC, NR_DRIVE, NR_SEP };

static int nav_rows(const struct explorer *x, struct nav_row *r, int max)
{
    int n = 0;
#define NR(k, a, l, ic, ind, p) do { if (n < max) { memset(&r[n], 0, sizeof r[n]); r[n].kind = k; r[n].arg = a; \
    r[n].label = l; r[n].icon = ic; r[n].indent = ind; r[n].path = p; n++; } } while (0)
    NR(NR_HOME, 0, "Accueil", PI_HOME, 0, HOME_PATH);
    NR(NR_GALLERY, 0, "Galerie", FI_IMAGE, 0, NULL);
    NR(NR_SEP, 0, NULL, 0, 0, NULL);
    for (int i = 0; i < QUICK_N; i++) NR(NR_QUICK, i, quick[i].label, quick[i].icon, 0, quick[i].path);
    NR(NR_RECYCLE, 0, "Corbeille", x->recycle_full ? FI_TRASH_FULL : FI_TRASH, 0, FO_RECYCLE);
    NR(NR_SEP, 0, NULL, 0, 0, NULL);
    NR(NR_PC, 0, "Ce PC", FI_DRIVE, 0, "");
    if (x->pc_open)
        for (int d = 'A'; d <= 'Z'; d++) {
            if (!vfs_is_mounted(d)) continue;
            NR(NR_DRIVE, d, NULL, FI_DRIVE, 1, NULL);
            r[n - 1].drive[0] = (char)d; r[n - 1].drive[1] = ':'; r[n - 1].drive[2] = '\\';
            r[n - 1].path = r[n - 1].drive;
        }
#undef NR
    return n;
}

static void paint_nav(app_canvas_t *c, struct explorer *x, int H)
{
    int32_t top = EX_TOP, h = H - EX_TOP - EX_STATUS_H;
    app_fill(c, 0, top, EX_NAV_W, h, C_BODY);
    app_fill(c, EX_NAV_W, top, 1, h, C_LINE);
    struct nav_row r[40];
    int n = nav_rows(x, r, 40);
    int32_t y = top + 8;
    for (int i = 0; i < n && y < top + h - 8; i++) {
        if (r[i].kind == NR_SEP) { app_fill(c, 12, y + 7, EX_NAV_W - 24, 1, C_LINE); y += 15; continue; }
        int act = !x->searching && r[i].path && r[i].kind != NR_GALLERY && !name_cmp(r[i].path, x->path);
        if (act) app_round(c, 6, y, EX_NAV_W - 12, NAV_ROW - 2, 4, 0xFF2D2D2Du);
        else if (hov(x, HT_NAV, i)) app_round(c, 6, y, EX_NAV_W - 12, NAV_ROW - 2, 4, AW_HOVER);
        if (act) app_round(c, 6, y + 8, 3, NAV_ROW - 18, 1, AW_ACCENT);
        int32_t ix = 32 + r[i].indent * 18;
        if (r[i].kind == NR_PC) {
            icon_bitmap_t *bm = icon_get_colored(x->pc_open ? ICON_CHEVRON_DOWN : ICON_CHEVRON_RIGHT, 16, AW_TEXT3);
            if (bm) icon_draw(&c->s, bm, 12, y + 7);
        }
        place_icon(c, r[i].icon, ix, y + 7);
        char dl[48];
        const char *label = r[i].label;
        if (r[i].kind == NR_DRIVE) { drive_label((char)r[i].arg, dl, sizeof dl); label = dl; }
        app_text_fit(c, ix + 26, y + 7, EX_NAV_W - ix - 34 - (r[i].kind == NR_QUICK ? 22 : 0), label, 14, 0, AW_TEXT);
        if (r[i].kind == NR_QUICK) {
            icon_bitmap_t *bm = icon_get_colored(ICON_PIN, 16, 0xFF6A6A6Au);
            if (bm) icon_draw(&c->s, bm, EX_NAV_W - 32, y + 7);
        }
        add_hit(x, 6, y, EX_NAV_W - 12, NAV_ROW - 2, HT_NAV, i);
        if (r[i].kind == NR_PC) add_hit(x, 8, y, 24, NAV_ROW - 2, HT_NAVPC, 0);
        y += NAV_ROW;
    }
}

static void paint_status(app_canvas_t *c, struct explorer *x, int W, int H)
{
    int32_t y = H - EX_STATUS_H;
    app_fill(c, 0, y, W, EX_STATUS_H, C_BODY);
    app_fill(c, 0, y, W, 1, C_LINE);
    if (x->job) {
        char st[160];
        uint32_t o = 0;
        static const char *verb[] = { "Copie", "D\xc3\xa9placement", "Mise \xc3\xa0 la corbeille",
                                      "Suppression", "Restauration", "Vidage de la corbeille", "Calcul" };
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
        app_text_fit(c, 14, y + 7, W - 240, st, 13, 0, AW_ACCENT);
        int pw = 120, px = W - pw - 90, phase = (int)((app_now_ms() / 8) % (uint64_t)(pw + 40)) - 40;
        app_round(c, px, y + 13, pw, 4, 2, 0x30FFFFFFu);
        int s0 = phase < 0 ? 0 : phase, s1 = phase + 40 > pw ? pw : phase + 40;
        if (s1 > s0) app_round(c, px + s0, y + 13, s1 - s0, 4, 2, AW_ACCENT);
    } else {
        char st[260];
        uint32_t o = 0;
        st[0] = 0;
        cat(st, sizeof st, &o, x->status);
        uint32_t n = sel_count(x);
        if (n) {
            char a[64];
            cat(st, sizeof st, &o, "      ");
            fmt_count(n, SEL_ONE, SEL_MANY, a);
            cat(st, sizeof st, &o, a);
            uint64_t total = 0;
            int files = 0;
            for (uint32_t i = 0; i < x->n; i++)
                if (x->ent[i].selected && x->ent[i].type == VFS_FILE) { total += x->ent[i].size; files = 1; }
            if (files) { fmt_size(total, a); cat(st, sizeof st, &o, "   "); cat(st, sizeof st, &o, a); }
        }
        if (s_clip.n && IS_DIR(x) && !x->searching && !is_recycle(x->path)) {
            char a[64];
            cat(st, sizeof st, &o, "      ");
            fmt_count(s_clip.n,
                      s_clip.cut ? "\xc3\xa9l\xc3\xa9ment coup\xc3\xa9" : "\xc3\xa9l\xc3\xa9ment copi\xc3\xa9",
                      s_clip.cut ? "\xc3\xa9l\xc3\xa9ments coup\xc3\xa9s" : "\xc3\xa9l\xc3\xa9ments copi\xc3\xa9s", a);
            cat(st, sizeof st, &o, a);
        }
        app_text_fit(c, 14, y + 7, W - 110, st, 13, 0, AW_TEXT2);
    }
    /* view toggles, as in Windows 11: Details and Large icons */
    static const struct { int view; system_icon_t ic; } vt[2] = { { V_DETAILS, ICON_LIST }, { V_LARGE, ICON_GRID } };
    for (int i = 0; i < 2; i++) {
        int32_t bx = W - 70 + i * 32;
        int on = x->view == vt[i].view && IS_DIR(x);
        if (on) app_round(c, bx, y + 3, 28, EX_STATUS_H - 6, 4, AW_PRESS);
        else if (hov(x, HT_VIEW, vt[i].view)) app_round(c, bx, y + 3, 28, EX_STATUS_H - 6, 4, AW_HOVER);
        icon_bitmap_t *bm = icon_get_colored(vt[i].ic, 16, on ? AW_ACCENT : AW_TEXT2);
        if (bm) icon_draw(&c->s, bm, bx + 6, y + 7);
        add_hit(x, bx, y + 3, 28, EX_STATUS_H - 6, HT_VIEW, vt[i].view);
    }
}

static void ex_paint(int h, void *ctx)
{
    struct explorer *x = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    x->nhits = 0;
    app_fill(&c, 0, 0, W, H, C_BODY);
    paint_tabs(&c, x, W);
    paint_address(&c, x, W);
    paint_cmdbar(&c, x, W);
    paint_nav(&c, x, H);

    struct ex_area a = item_area(x);
    int st = scroll_top(x);
    if (list_view(x)) {                                       /* the column headings */
        struct ex_col col[4];
        int nc = columns(x, a.w, col, 0);
        for (int k = 0; k < nc; k++) {
            int32_t hx = a.x + col[k].x;
            if (col[k].sort >= 0 && hov(x, HT_HEAD, col[k].sort)) app_fill(&c, hx, a.y, col[k].w, EX_HEAD_H, AW_HOVER);
            uint32_t tc = AW_TEXT2;
            int lw = app_text_w(col[k].label, 13, 0);
            int32_t tx = k ? hx + 8 : hx + 34;
            if (col[k].kind == COL_SIZE) tx = hx + col[k].w - 20 - lw;
            app_text_fit(&c, tx, a.y + 9, col[k].w - 16, col[k].label, 13, 0, tc);
            if (col[k].sort == x->sort_key) {
                icon_bitmap_t *bm = icon_get_colored(x->sort_desc ? ICON_CHEVRON_DOWN : ICON_CHEVRON_UP, 16, AW_TEXT3);
                if (bm) icon_draw(&c.s, bm, hx + col[k].w / 2 - 8, a.y - 4);
            }
            if (k) app_fill(&c, hx, a.y + 8, 1, EX_HEAD_H - 16, C_LINE);
            if (col[k].sort >= 0) add_hit(x, hx, a.y, col[k].w, EX_HEAD_H, HT_HEAD, col[k].sort);
        }
        app_fill(&c, a.x + 4, a.y + EX_HEAD_H - 1, a.w - 26, 1, C_LINE);
    }
    app_canvas_t lc_;
    int vh = a.h - st;
    if (vh > 0 && !app_canvas_sub(&c, a.x, a.y + st, (uint32_t)a.w, (uint32_t)vh, &lc_)) {
        paint_items(&lc_, x, a.w, vh);
        int ch = content_h(x);
        if (ch > vh && vh > 20) {                             /* the scrollbar */
            int th = vh * vh / ch;
            if (th < 24) th = 24;
            int ty = (vh - th) * x->scroll / (ch - vh);
            app_round(&lc_, a.w - 9, ty + 2, 4, th - 4, 2, 0x70FFFFFFu);
        }
    }
    int pw = pane_w(x, W);
    if (pw) paint_pane(&c, x, W - pw, EX_TOP, pw, H - EX_TOP - EX_STATUS_H);
    paint_status(&c, x, W, H);
    app_menu_paint(&c, &x->menu);
    app_dialog_paint(&c, &x->dlg);
}

/* --------------------------------------------------------------- menus */

static void show_menu(struct explorer *x, int which, int32_t mx, int32_t my)
{
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0;
#define MI(id_, label_, icon_, sep_, hint_) \
    it[n++] = (app_menu_item_t){ label_, id_, (uint8_t)can(x, id_), sep_, icon_, hint_ }
#define CHK(on) ((on) ? APP_ICON(ICON_CHECK) : 0)
    int folder = IS_DIR(x) || x->searching;
    switch (which) {
    case 2:
        MI(CMD_NEWDIR, "Dossier", APP_ICON(ICON_FOLDER_CLOSED), 0, "Ctrl+Maj+N");
        MI(CMD_NEWTXT, "Document texte", APP_ICON(ICON_TEXT_FILE), 1, NULL);
        MI(CMD_NEWHTML, "Page web", APP_ICON(ICON_LINK), 0, NULL);
        break;
    case 3:
        MI(CMD_SORT0 + S_NAME, "Nom", CHK(x->sort_key == S_NAME), 0, NULL);
        MI(CMD_SORT0 + S_DATE, "Modifi\xc3\xa9 le", CHK(x->sort_key == S_DATE), 0, NULL);
        MI(CMD_SORT0 + S_TYPE, "Type", CHK(x->sort_key == S_TYPE), 0, NULL);
        MI(CMD_SORT0 + S_SIZE, "Taille", CHK(x->sort_key == S_SIZE), 0, NULL);
        MI(CMD_SORTASC, "Croissant", CHK(!x->sort_desc), 1, NULL);
        MI(CMD_SORTDESC, "D\xc3\xa9" "croissant", CHK(x->sort_desc), 0, NULL);
        if (!folder) for (int i = 0; i < n; i++) it[i].enabled = 0;
        break;
    case 4:
        MI(CMD_VIEW0 + V_LARGE, "Grandes ic\xc3\xb4nes", CHK(x->view == V_LARGE), 0, "Ctrl+Maj+2");
        MI(CMD_VIEW0 + V_MEDIUM, "Ic\xc3\xb4nes moyennes", CHK(x->view == V_MEDIUM), 0, "Ctrl+Maj+3");
        MI(CMD_VIEW0 + V_LIST, "Liste", CHK(x->view == V_LIST), 0, "Ctrl+Maj+5");
        MI(CMD_VIEW0 + V_DETAILS, "D\xc3\xa9tails", CHK(x->view == V_DETAILS), 0, "Ctrl+Maj+6");
        MI(CMD_VIEW0 + V_TILES, "Mosa\xc3\xaf" "ques", CHK(x->view == V_TILES), 0, "Ctrl+Maj+7");
        MI(CMD_PANE, "Volet D\xc3\xa9tails", CHK(x->pane_on), 1, "Alt+Maj+P");
        if (!folder) for (int i = 0; i < 5; i++) it[i].enabled = 0;
        break;
    case 5: {                                       /* Ouvrir avec */
        char p[EX_PATH_MAX];
        int type = -1, def = ASSOC_NONE;
        uint16_t can_open = (uint16_t)(1u << ASSOC_BLOCNOTES | 1u << ASSOC_NAVIGATEUR);
        p[0] = 0;
        if (x->sel >= 0 && (uint32_t)x->sel < x->n) child_path(x, &x->ent[x->sel], p);
        if (p[0]) type = assoc_type_of(p);
        if (type >= 0) { can_open = assoc_types[type].can; def = assoc_get(type); }
        for (int a = 1; a < ASSOC_APP_COUNT && n < APP_MENU_MAX - 1; a++) {
            if (a == ASSOC_EXPLORATEUR || !(can_open & (1u << a))) continue;
            MI(CMD_WITH0 + a, assoc_apps[a].name, CHK(a == def), 0, a == def ? "par d\xc3\xa9" "faut" : NULL);
        }
        MI(CMD_DEFAPPS, "Choisir les applications par d\xc3\xa9" "faut\xe2\x80\xa6", APP_ICON(ICON_SETTINGS), 1, NULL);
        break;
    }
    default:
        MI(CMD_SELALL, "Tout s\xc3\xa9lectionner", APP_ICON(ICON_CHECK), 0, "Ctrl+A");
        MI(CMD_SELNONE, "Ne rien s\xc3\xa9lectionner", 0, 0, NULL);
        MI(CMD_SELINV, "Inverser la s\xc3\xa9lection", 0, 0, NULL);
        MI(CMD_COPYPATH, "Copier le chemin d'acc\xc3\xa8s", APP_ICON(ICON_LINK), 1, "Ctrl+Maj+C");
        MI(CMD_PROPS, "Propri\xc3\xa9t\xc3\xa9s", APP_ICON(ICON_INFO), 0, "Alt+Entr\xc3\xa9" "e");
        MI(CMD_NEWTAB, "Nouvel onglet", APP_ICON(ICON_ADD), 1, "Ctrl+T");
        MI(CMD_NEWWIN, "Nouvelle fen\xc3\xaatre", 0, 0, "Ctrl+N");
        MI(CMD_REFRESH, "Actualiser", APP_ICON(ICON_REFRESH), 1, "F5");
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), "Alt+F4" };
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 0, APP_ICON(ICON_INFO), NULL };
        break;
    }
#undef CHK
#undef MI
    app_menu_show(&x->menu, mx, my, it, n, (int32_t)wm_get_client_width(x->h), (int32_t)appwin_client_h(x->h));
    if (x->menu.open) x->menu.open = which;           /* which button looks pressed */
}

static void open_context_menu(struct explorer *x, int32_t cx, int32_t cy, int on_row)
{
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0;
    int rec = IS_DIR(x) && !x->searching && is_recycle(x->path);
#define ITEM(id_, label_, icon_, sep_, hint_) \
    do { \
        if (n < APP_MENU_MAX) it[n++] = (app_menu_item_t){ label_, id_, (uint8_t)can(x, id_), sep_, icon_, hint_ }; \
    } while (0)
    if (on_row) {
        if (rec) {
            ITEM(CMD_RESTORE, "Restaurer", APP_ICON(ICON_UNDO), 0, NULL);
            ITEM(CMD_DELETE, "Supprimer d\xc3\xa9" "finitivement", APP_ICON(ICON_DELETE), 1, "Suppr");
        } else {
            ITEM(CMD_OPEN, "Ouvrir", APP_ICON(ICON_OPEN), 0, "Entr\xc3\xa9" "e");
            if (can(x, CMD_OPENWITH)) ITEM(CMD_OPENWITH, "Ouvrir avec\xe2\x80\xa6", 0, 0, NULL);
            if (can(x, CMD_OPENTAB)) {
                ITEM(CMD_OPENTAB, "Ouvrir dans un nouvel onglet", APP_ICON(ICON_ADD), 0, NULL);
                ITEM(CMD_OPENWIN, "Ouvrir dans une nouvelle fen\xc3\xaatre", 0, 0, NULL);
            }
            if (can(x, CMD_EJECT)) ITEM(CMD_EJECT, "\xc3\x89jecter", APP_ICON(ICON_OPEN), 1, NULL);
            if (can(x, CMD_OPENLOC))
                ITEM(CMD_OPENLOC, "Ouvrir l'emplacement du fichier", APP_ICON(ICON_FOLDER_CLOSED), 0, NULL);
            if (can(x, CMD_EDIT)) {
                int txt = ext_is(x->ent[x->sel].name, EXT_TEXT " " EXT_WEB);
                ITEM(CMD_EDIT, txt && !ext_is(x->ent[x->sel].name, EXT_TEXT) ? "Modifier (Bloc-notes)" :
                     txt ? "Modifier" : "Ouvrir avec le Bloc-notes", APP_ICON(ICON_TEXT_FILE), 0, NULL);
            }
            if (can(x, CMD_WALLPAPER))
                ITEM(CMD_WALLPAPER, "D\xc3\xa9" "finir comme arri\xc3\xa8re-plan", APP_ICON(ICON_GRID), 0, NULL);
            ITEM(CMD_CUT, "Couper", APP_ICON(ICON_CUT), 1, "Ctrl+X");
            ITEM(CMD_COPY, "Copier", APP_ICON(ICON_COPY), 0, "Ctrl+C");
            if (s_clip.n && IS_DIR(x)) ITEM(CMD_PASTE, "Coller", APP_ICON(ICON_PASTE), 0, "Ctrl+V");
            ITEM(CMD_COPYPATH, "Copier le chemin d'acc\xc3\xa8s", APP_ICON(ICON_LINK), 0, "Ctrl+Maj+C");
            ITEM(CMD_RENAME, "Renommer", 0, 1, "F2");
            ITEM(CMD_DELETE, "Supprimer", APP_ICON(ICON_DELETE), 0, "Suppr");
            ITEM(CMD_DELETE_FOR_GOOD, "Supprimer d\xc3\xa9" "finitivement", 0, 0, "Maj+Suppr");
        }
        ITEM(CMD_PROPS, "Propri\xc3\xa9t\xc3\xa9s", APP_ICON(ICON_INFO), 1, "Alt+Entr\xc3\xa9" "e");
    } else {
        if (rec) {
            ITEM(CMD_EMPTY, "Vider la corbeille", APP_ICON(ICON_DELETE), 0, NULL);
        } else if (IS_DIR(x) && !x->searching) {
            ITEM(CMD_VIEWMENU, "Afficher\xe2\x80\xa6", APP_ICON(ICON_LIST), 0, NULL);
            ITEM(CMD_SORTMENU, "Trier par\xe2\x80\xa6", APP_ICON(ICON_SORT), 0, NULL);
            ITEM(CMD_NEWDIR, "Nouveau dossier", APP_ICON(ICON_FOLDER_CLOSED), 1, "Ctrl+Maj+N");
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

/* The commands of the Windows 11 layout (do_cmd hands them over). */
static void do_cmd_ui(struct explorer *x, int cmd)
{
    const char *focus = x->sel >= 0 && (uint32_t)x->sel < x->n ? x->ent[x->sel].name : NULL;
    char keep[VFS_MAX_NAME];
    keep[0] = 0;
    if (focus) memcpy(keep, focus, sizeof keep);
    if (cmd == CMD_DEFAPPS) { settings_open(SETP_APPS); return; }
    if (cmd > CMD_WITH0 && cmd < CMD_WITH0 + ASSOC_APP_COUNT) {
        char p[EX_PATH_MAX];
        if (x->sel < 0 || (uint32_t)x->sel >= x->n) return;
        child_path(x, &x->ent[x->sel], p);
        if (!p[0]) return;
        if (cmd - CMD_WITH0 != ASSOC_TERMINAL) app_recent_add(p);
        (void)assoc_open_with(p, cmd - CMD_WITH0);
        return;
    }
    if (cmd >= CMD_SORT0 && cmd < CMD_SORT0 + 4) {
        x->sort_key = cmd - CMD_SORT0;
        load_focus(x, keep[0] ? keep : NULL);
        return;
    }
    if (cmd == CMD_SORTASC || cmd == CMD_SORTDESC) {
        x->sort_desc = cmd == CMD_SORTDESC;
        load_focus(x, keep[0] ? keep : NULL);
        return;
    }
    if (cmd >= CMD_VIEW0 && cmd < CMD_VIEW0 + V_COUNT) {
        x->view = cmd - CMD_VIEW0;
        x->scroll = 0;
        ensure_visible(x);
        return;
    }
    char p[EX_PATH_MAX];
    switch (cmd) {
    case CMD_PANE: x->pane_on = !x->pane_on; break;
    case CMD_NEWTAB: tab_new(x, HOME_PATH); break;
    case CMD_NEWWIN: explorer_open(IS_HOME(x) ? NULL : x->path); break;
    case CMD_CLOSETAB: tab_close(x, x->ctab); break;
    case CMD_OPENTAB:
    case CMD_OPENWIN:
        child_path(x, &x->ent[x->sel], p);
        if (!p[0]) break;
        if (cmd == CMD_OPENTAB) tab_new(x, p);
        else explorer_open(p);
        break;
    case CMD_OPENLOC: {
        char par[EX_PATH_MAX], nm[VFS_MAX_NAME];
        uint32_t l = (uint32_t)strlen(x->ent[x->sel].name);
        memcpy(nm, x->ent[x->sel].name, l + 1);
        fo_parent(x->ent[x->sel].full, par);
        go(x, par, 1);
        load_focus(x, nm);
        ensure_visible(x);
        break;
    }
    case CMD_SELNONE: select_only(x, -1); break;
    case CMD_SELINV:
        for (uint32_t i = 0; i < x->n; i++) x->ent[i].selected ^= 1;
        break;
    default: break;
    }
}

/* ------------------------------------------------------------------- input */

static uint32_t cur_mods(void)
{
    uint32_t mods = 0;
    uint16_t m = input_get_modifiers();
    if (m & MOD_CTRL) mods |= AK_MOD_CTRL;
    if (m & MOD_SHIFT) mods |= AK_MOD_SHIFT;
    return mods;
}

static void nav_click(struct explorer *x, int idx, int mods)
{
    struct nav_row r[40];
    int n = nav_rows(x, r, 40);
    if (idx < 0 || idx >= n) return;
    if (r[idx].kind == NR_GALLERY) {
        go(x, quick[3].path, 1);
        x->view = V_LARGE;
        return;
    }
    if (!r[idx].path) return;
    if (mods & AK_MOD_CTRL) { tab_new(x, r[idx].path); return; }
    if (r[idx].kind == NR_PC) x->pc_open = 1;
    go(x, r[idx].path, 1);
}

static void focus_search(struct explorer *x)
{
    x->addr.focused = 0;
    x->search.focused = 1;
    x->search.select_all = 1;
}

static void focus_address(struct explorer *x)
{
    x->search.focused = 0;
    app_field_set(&x->addr, IS_HOME(x) ? "Accueil" : IS_PC(x) ? "Ce PC" : x->path);
    x->addr.focused = 1;
    x->addr.select_all = 1;
}

static void run_search(struct explorer *x)
{
    uint32_t l = x->search.len < sizeof x->search_for - 1 ? x->search.len : sizeof x->search_for - 1;
    if (!l) { if (x->searching) go_back(x); return; }
    memcpy(x->search_for, x->search.text, l);
    x->search_for[l] = 0;
    x->searching = 1;
    x->search.focused = 0;
    x->scroll = 0;
    if (x->view != V_DETAILS && x->view != V_TILES) x->view = V_DETAILS;
    load(x);
    char st[80];
    fmt_count(x->n, "r\xc3\xa9sultat", "r\xc3\xa9sultats", st);
    if (x->n >= 500) { uint32_t o = (uint32_t)strlen(st); cat(st, sizeof st, &o, " (les 500 premiers)"); }
    set_status(x, st);
}

static void ex_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct explorer *x = ctx;
    int pressed = (buttons & 1) && !(x->prev_buttons & 1);
    int released = !(buttons & 1) && (x->prev_buttons & 1);
    int rpressed = (buttons & 2) && !(x->prev_buttons & 2);
    int mpressed = (buttons & 4) && !(x->prev_buttons & 4);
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
        if (r == APP_CMD_CLOSE) { app_close_window(h); return; }
        if (r == APP_CMD_ABOUT) { settings_open(SETP_ABOUT); return; }
        if (r == CMD_SORTMENU || r == CMD_VIEWMENU || r == CMD_OPENWITH) {   /* from the right-click menu */
            show_menu(x, r == CMD_SORTMENU ? 3 : r == CMD_VIEWMENU ? 4 : 5, cx, cy);
            appwin_invalidate(h);
            return;
        }
        if (r >= 0) do_cmd(x, r);
        if (r != APP_MENU_NONE || hv != x->menu.hover) appwin_invalidate(h);
        if (r == APP_MENU_CLOSED && (rpressed || pressed)) {
            /* a press on the same drop-down button only closes it */
            int t = hit_at(x, cx, cy);
            if (pressed && t >= 0 && x->hits[t].kind == HT_CMD) return;
            x->prev_buttons = 0;
            ex_mouse(h, ctx, cx, cy, buttons);
        }
        return;
    }
    struct ex_area a = item_area(x);
    int st = scroll_top(x);
    if (x->ren >= 0 && (pressed || rpressed)) {
        /* a press outside the field ends the rename */
        int32_t fx, fy, fw, fh;
        ren_rect(x, x->ren, a.w, &fx, &fy, &fw, &fh);
        fx += a.x; fy += a.y + st - x->scroll;
        if (cx >= fx && cx < fx + fw && cy >= fy && cy < fy + fh) {
            app_field_click(&x->ren_field, cx - (fx + 8));
            x->ren_field.select_all = 0;
            appwin_invalidate(h);
            return;
        }
        commit_rename(x);
        appwin_invalidate(h);
    }

    /* hover */
    int t = hit_at(x, cx, cy);
    int hk = t >= 0 ? hkey(x->hits[t].kind, x->hits[t].arg) : -1;
    int hi = t < 0 ? item_at(x, cx, cy) : -1;
    if (hk != x->hover_hit || hi != x->hover_item) {
        x->hover_hit = hk; x->hover_item = hi;
        appwin_invalidate(h);
    }

    if (x->addr_drag) {                                /* selecting in the address bar */
        if (buttons & 1) { app_field_drag(&x->addr, cx - 156); appwin_invalidate(h); }
        else x->addr_drag = 0;
        return;
    }

    /* scrollbar dragging */
    int ly = a.y + st, lh = a.h - st, ch = content_h(x);
    int sbx = a.x + a.w - 14;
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

    if (mpressed) {                                   /* middle click: a folder in a new tab */
        if (t >= 0 && x->hits[t].kind == HT_NAV) {
            nav_click(x, x->hits[t].arg, AK_MOD_CTRL);
        } else if (hi >= 0 && x->ent[hi].type != VFS_FILE) {
            char p[EX_PATH_MAX];
            child_path(x, &x->ent[hi], p);
            if (p[0]) tab_new(x, p);
        } else if (t >= 0 && (x->hits[t].kind == HT_TAB || x->hits[t].kind == HT_TABX)) {
            tab_close(x, x->hits[t].arg);
        }
        appwin_invalidate(h);
        return;
    }

    int in_items = cx >= a.x && cx < a.x + a.w && cy >= ly && cy < a.y + a.h && t < 0;
    if (rpressed) {
        if (!in_items) return;
        if (hi >= 0 && !x->ent[hi].selected) select_only(x, hi);
        else if (hi < 0) select_only(x, -1);
        if (hi >= 0) x->sel = hi;
        x->addr.focused = 0; x->search.focused = 0;
        selection_status(x);
        open_context_menu(x, cx, cy, hi >= 0);
        appwin_invalidate(h);
        return;
    }
    if (!pressed) return;

    int addr_was = x->addr.focused;
    x->addr.focused = 0;
    int search_was = x->search.focused;
    x->search.focused = 0;
    uint32_t mods = cur_mods();
    if (t >= 0) {
        const struct ex_hit *ht = &x->hits[t];
        switch (ht->kind) {
        case HT_TAB: tab_switch(x, ht->arg); break;
        case HT_TABX: tab_close(x, ht->arg); return;
        case HT_TABNEW: tab_new(x, HOME_PATH); break;
        case HT_BACK: go_back(x); break;
        case HT_FWD: go_fwd(x); break;
        case HT_UP: go_up(x); break;
        case HT_REFRESH: do_cmd(x, CMD_REFRESH); break;
        case HT_CRUMB:
            if (ht->arg >= 0 && ht->arg < 12) {
                char p[EX_PATH_MAX];
                memcpy(p, x->crumb_path[ht->arg], sizeof x->crumb_path[0]);
                if (mods & AK_MOD_CTRL) tab_new(x, p);
                else if (name_cmp(p, x->path) || x->searching) go(x, p, 1);
            }
            break;
        case HT_ADDR:
            if (addr_was) { x->addr.focused = 1; app_field_click(&x->addr, cx - 156); x->addr_drag = 1; }
            else focus_address(x);
            break;
        case HT_SEARCH:
            x->search.focused = 1;
            if (search_was) app_field_click(&x->search, cx - x->hits[t].x);
            else x->search.select_all = 1;
            break;
        case HT_CMD: {
            int id = ht->arg;
            if (!can(x, id)) break;
            if (id == CMD_NEWMENU) show_menu(x, 2, ht->x, ht->y + ht->h + 4);
            else if (id == CMD_SORTMENU) show_menu(x, 3, ht->x, ht->y + ht->h + 4);
            else if (id == CMD_VIEWMENU) show_menu(x, 4, ht->x, ht->y + ht->h + 4);
            else if (id == CMD_MOREMENU) show_menu(x, 5, ht->x, ht->y + ht->h + 4);
            else do_cmd(x, id);
            break;
        }
        case HT_NAV: nav_click(x, ht->arg, (int)mods); break;
        case HT_NAVPC: x->pc_open = !x->pc_open; break;
        case HT_HEAD:
            if (x->sort_key == ht->arg) x->sort_desc = !x->sort_desc;
            else { x->sort_key = ht->arg; x->sort_desc = 0; }
            do_cmd_ui(x, CMD_SORT0 + x->sort_key);
            break;
        case HT_VIEW: if (IS_DIR(x) || x->searching) do_cmd_ui(x, CMD_VIEW0 + ht->arg); break;
        default: break;
        }
        appwin_invalidate(h);
        return;
    }
    if (ch > lh && cx >= sbx && cx < a.x + a.w && cy >= ly && cy < ly + lh) {     /* scrollbar */
        int th = lh * lh / ch; if (th < 24) th = 24;
        int ty = (lh - th) * x->scroll / (ch - lh);
        if (cy - ly >= ty && cy - ly < ty + th) { x->drag_thumb = 1; x->drag_off = cy - ly - ty; }
        else { x->scroll += (cy - ly < ty) ? -lh : lh; clamp_scroll(x); }
        appwin_invalidate(h);
        return;
    }
    if (!in_items) { appwin_invalidate(h); return; }
    if (hi < 0) {                                       /* empty space: clear the selection */
        if (!(mods & (AK_MOD_CTRL | AK_MOD_SHIFT))) select_only(x, -1);
        selection_status(x);
        appwin_invalidate(h);
        return;
    }
    uint64_t now = app_now_ms();
    if (hi == x->last_click_row && now - x->last_click_ms < app_dblclick_ms() && !mods) {
        x->last_click_row = -1;
        open_entry(x, hi);
        appwin_invalidate(h);
        return;
    }
    if (mods & AK_MOD_CTRL) {
        x->ent[hi].selected ^= 1;
        x->sel = hi;
        x->anchor = hi;
    } else if ((mods & AK_MOD_SHIFT) && x->anchor >= 0) {
        select_range(x, x->anchor, hi);
        x->sel = hi;
    } else {
        /* a slow second click on the only selected item renames it */
        int again = x->ent[hi].selected && sel_count(x) == 1 && x->sel == hi &&
                    now - x->last_click_ms >= app_dblclick_ms() && now - x->last_click_ms < 3000 &&
                    x->last_click_row == hi;
        if (again) { start_rename(x, hi); x->last_click_row = -1; appwin_invalidate(h); return; }
        select_only(x, hi);
    }
    x->last_click_row = hi;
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

/* Items per row in the grid views (1 in the lists). */
static int grid_cols(const struct explorer *x)
{
    if (!x->n) return 1;
    struct ex_area a = item_area(x);
    int32_t rx, ry0, rw, rh, ry;
    item_rect(x, 0, a.w, &rx, &ry0, &rw, &rh);
    int c = 1;
    while ((uint32_t)c < x->n) {
        item_rect(x, c, a.w, &rx, &ry, &rw, &rh);
        if (ry != ry0) break;
        c++;
    }
    if (IS_HOME(x) && !x->searching) return 1;
    return c;
}

/* Ctrl+Shift+digit: the digit, from either keyboard layout (0 if none). */
static int view_digit(const appkey_t *k)
{
    if (k->code != AK_CHAR || !(k->mods & AK_MOD_CTRL) || !(k->mods & AK_MOD_SHIFT)) return 0;
    static const char azerty[] = "&\xe9\"'(-\xe8_";
    if (k->ch >= '1' && k->ch <= '8') return k->ch - '0';
    for (int i = 0; i < 8; i++) if (k->ch == azerty[i]) return i + 1;
    return 0;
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
        if (r == APP_CMD_CLOSE) { app_close_window(h); return 1; }
        if (r == APP_CMD_ABOUT) { settings_open(SETP_ABOUT); return 1; }
        if (r == CMD_SORTMENU || r == CMD_VIEWMENU) {
            show_menu(x, r == CMD_SORTMENU ? 3 : 4, x->menu.x, x->menu.y);
            return 1;
        }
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
        if (k->code == AK_ESC) { x->addr.focused = 0; return 1; }
        int r = app_field_key(&x->addr, k);
        if (r == 2) {
            char p[EX_PATH_MAX];
            uint32_t l = x->addr.len < EX_PATH_MAX - 2 ? x->addr.len : EX_PATH_MAX - 2;
            memcpy(p, x->addr.text, l);
            p[l] = 0;
            x->addr.focused = 0;
            if (!name_cmp(p, "Ce PC")) p[0] = 0;
            else if (!name_cmp(p, "Accueil")) memcpy(p, HOME_PATH, sizeof HOME_PATH);
            go(x, p, 1);
        }
        return r != 0;
    }
    if (x->search.focused) {
        if (k->code == AK_ESC) {
            x->search.focused = 0;
            app_field_set(&x->search, "");
            if (x->searching) go_back(x);
            return 1;
        }
        int r = app_field_key(&x->search, k);
        if (r == 2) run_search(x);
        return r != 0;
    }
    int vd = view_digit(k);
    if (vd) {
        static const int map[9] = { -1, V_LARGE, V_LARGE, V_MEDIUM, V_MEDIUM, V_LIST, V_DETAILS, V_TILES, V_TILES };
        if (IS_DIR(x) || x->searching) do_cmd_ui(x, CMD_VIEW0 + map[vd]);
        return 1;
    }
    if (ctrl_key(k, 'l')) { focus_address(x); return 1; }
    if (k->code == AK_CHAR && (k->mods & AK_MOD_ALT) && lc(k->ch) == 'd') { focus_address(x); return 1; }
    if (ctrl_key(k, 'f') || ctrl_key(k, 'e') || k->code == AK_F3) { focus_search(x); return 1; }
    if (k->code == AK_CHAR && (k->mods & AK_MOD_ALT) && lc(k->ch) == 'p') { do_cmd_ui(x, CMD_PANE); return 1; }
    if (ctrl_key(k, 't')) { do_cmd_ui(x, CMD_NEWTAB); return 1; }
    if (ctrl_key(k, 'w')) { tab_close(x, x->ctab); return 1; }
    if (ctrl_key(k, 'n') && (k->mods & AK_MOD_SHIFT)) { do_cmd(x, CMD_NEWDIR); return 1; }
    if (ctrl_key(k, 'n')) { do_cmd_ui(x, CMD_NEWWIN); return 1; }
    if (k->code == AK_TAB && (k->mods & AK_MOD_CTRL)) {
        if (x->ntab > 1)
            tab_switch(x, (x->ctab + ((k->mods & AK_MOD_SHIFT) ? x->ntab - 1 : 1)) % x->ntab);
        return 1;
    }
    if (ctrl_key(k, 'a')) { do_cmd(x, CMD_SELALL); return 1; }
    if (ctrl_key(k, 'c') && (k->mods & AK_MOD_SHIFT)) { do_cmd(x, CMD_COPYPATH); return 1; }
    if (ctrl_key(k, 'c')) { do_cmd(x, CMD_COPY); return 1; }
    if (ctrl_key(k, 'x')) { do_cmd(x, CMD_CUT); return 1; }
    if (ctrl_key(k, 'v')) { do_cmd(x, CMD_PASTE); return 1; }
    if (k->code == AK_ENTER && (k->mods & AK_MOD_ALT)) { do_cmd(x, CMD_PROPS); return 1; }
    int cols = grid_cols(x);
    int32_t rx, ry, rw, rh;
    struct ex_area a = item_area(x);
    item_rect(x, 0, a.w, &rx, &ry, &rw, &rh);
    int page = (a.h - scroll_top(x)) / (rh > 0 ? rh : EX_ROW_H) * cols;
    if (page < 1) page = 1;
    int old = x->sel, moved = 1;
    switch (k->code) {
    case AK_UP:
        if (k->mods & AK_MOD_ALT) { go_up(x); return 1; }
        if (x->sel >= cols) x->sel -= cols; else if (x->n) x->sel = 0;
        break;
    case AK_DOWN: if (x->sel + cols < (int)x->n) x->sel += cols; else if (x->sel < 0 && x->n) x->sel = 0; break;
    case AK_PGUP: x->sel -= page; if (x->sel < 0) x->sel = x->n ? 0 : -1; break;
    case AK_PGDN: x->sel += page; if (x->sel >= (int)x->n) x->sel = (int)x->n - 1; break;
    case AK_HOME: x->sel = x->n ? 0 : -1; break;
    case AK_END: x->sel = (int)x->n - 1; break;
    case AK_ENTER: do_cmd(x, CMD_OPEN); return 1;
    case AK_BACKSPACE: go_back(x); return 1;
    case AK_LEFT:
        if (k->mods & AK_MOD_ALT) { go_back(x); return 1; }
        if (cols == 1) return 0;
        if (x->sel > 0) x->sel--;
        break;
    case AK_RIGHT:
        if (k->mods & AK_MOD_ALT) { go_fwd(x); return 1; }
        if (cols == 1) return 0;
        if (x->sel + 1 < (int)x->n) x->sel++;
        break;
    case AK_F5: do_cmd(x, CMD_REFRESH); return 1;
    case AK_F2: do_cmd(x, CMD_RENAME); return 1;
    case AK_ESC: select_only(x, -1); selection_status(x); return 1;
    case AK_DELETE: do_cmd(x, (k->mods & AK_MOD_SHIFT) ? CMD_DELETE_FOR_GOOD : CMD_DELETE); return 1;
    case AK_CHAR:
        moved = 0;
        if ((unsigned char)k->ch < 32 || (k->mods & (AK_MOD_CTRL | AK_MOD_ALT))) return 0;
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
        } else {
            select_only(x, x->sel);
        }
    }
    selection_status(x);
    ensure_visible(x);
    return 1;
}

static void ex_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct explorer *x = ctx;
    (void)cx; (void)cy;
    if (x->menu.open || x->dlg.open) return;
    if ((cur_mods() & AK_MOD_CTRL) && (IS_DIR(x) || x->searching)) {
        /* Ctrl+wheel: smaller or bigger items, as in Windows */
        static const int order[] = { V_DETAILS, V_LIST, V_TILES, V_MEDIUM, V_LARGE };
        int i = 0;
        while (i < 5 && order[i] != x->view) i++;
        i += notches < 0 ? 1 : -1;
        if (i < 0) i = 0;
        if (i > 4) i = 4;
        do_cmd_ui(x, CMD_VIEW0 + order[i]);
        appwin_invalidate(h);
        return;
    }
    x->scroll += notches * EX_ROW_H * 3;
    clamp_scroll(x);
    appwin_invalidate(h);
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

static const appwin_ops_t ex_ops = {
    .paint = ex_paint, .mouse = ex_mouse, .key = ex_key, .wheel = ex_wheel,
    .tick = ex_tick, .destroyed = ex_destroyed,
};

void explorer_open(const char *path)
{
    struct explorer *x = kmalloc_zeroed(sizeof *x);
    if (!x) return;
    x->tabs = kmalloc_zeroed(EX_TABS * sizeof *x->tabs);
    if (!x->tabs) { kfree(x); return; }
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    int h = wm_create_window("Explorateur de fichiers", 140 + off, 70 + off, 1100, 660, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(x->tabs); kfree(x); return; }
    x->h = h;
    x->refs = 1;
    x->sel = -1; x->anchor = -1; x->hover_hit = -1; x->hover_item = -1;
    x->last_click_row = -1; x->ren = -1;
    x->view = V_DETAILS;
    x->ntab = 1;
    if (appwin_attach(h, &ex_ops, x)) { wm_destroy_window(h); kfree(x->tabs); kfree(x); return; }
    appwin_set_kind(h, APPK_EXPLORER);
    ensure_user_folders();
    if (path && path[0] && !is_home(path)) x->pc_open = 1;
    go(x, path ? path : HOME_PATH, 0);
    wm_raise_window(h);
    wm_focus_window(h);
    klog(LOG_INFO, "explorer", "opened at '%s'", (const char *)(path ? (path[0] ? path : "Ce PC") : "Accueil"));
}

/* explorer.exe [dossier]: no argument opens Accueil, "" opens Ce PC. */
int farfa_app_main(int argc, char **argv)
{
    explorer_open(argc > 1 ? argv[1] : NULL);
    return 0;
}
