/* ============================================================================
 * notepad.c -- FarfaOS "Bloc-notes", a text editor
 *
 * Opens and saves text files (UTF-8; a file that is not valid UTF-8 is read
 * as Latin-1 and saved as UTF-8; Windows line ends are kept). Several windows
 * at once, line numbers, the current line highlighted, selection with the
 * mouse (double-click: a word, triple-click: the line) or Shift+keys,
 * undo/redo, search, the shared clipboard, auto-indent.
 *
 * Keys: arrows (Ctrl: by word), Home/End (Ctrl: the document), Page Up/Down,
 * Tab, Ctrl+A/C/X/V, Ctrl+Z/Y, Ctrl+S (Ctrl+Maj+S: save as), Ctrl+O, Ctrl+N,
 * Ctrl+F, F3 (next), Ctrl+G (go to line).
 * The text is one buffer with '\n' line ends; a line table is rebuilt after
 * each change (fine for the text files this is for, up to NP_MAX bytes).
 *
 * FarfaOS: atelier_open() opens the same editor as the « Atelier Lua »: a
 * Programme menu (Exécuter F5, Arrêter Maj+F5, Vérifier, Créer
 * l'application, Installer), the examples, and a console under the text
 * where print() writes and errors show (a click on « ligne 12 » goes there).
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/fileops.h"
#include "desktop/clipboard.h"
#include "desktop/farfa_icons.h"
#include "desktop/wm.h"
#include "desktop/lua_host.h"
#include "kernel/fs/vfs.h"
#include "kernel/sched/spinlock.h"
#include "kernel/mm/heap.h"
#include "kernel/klog.h"
#include "kernel/input.h"
#include "farfa.h"
#include "libc/string.h"

#define NP_MAX      (4u * 1024u * 1024u)
#define NP_TOOL_H   44
#define NP_STATUS_H 26
#define NP_LINE_H   20
#define NP_FONT     14
#define NP_TAB      4
#define NP_UNDO_MAX 400

struct np_op {
    uint8_t  del;          /* 1: the text was deleted at pos, 0: inserted */
    uint8_t  chain;        /* undone together with the op before it */
    uint32_t pos, n;
    char    *s;
};

enum { DLG_NONE, DLG_SAVEAS, DLG_OPEN, DLG_UNSAVED, DLG_FIND, DLG_GOTO, DLG_OVERWRITE, DLG_INFO };
enum { AFTER_NONE, AFTER_CLOSE, AFTER_NEW, AFTER_OPEN };
enum { CMD_NEW = 1, CMD_OPEN, CMD_SAVE, CMD_SAVEAS, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_UNDO, CMD_REDO,
       CMD_FIND, CMD_SELALL, CMD_GOTO, CMD_DELETE, CMD_FINDNEXT, CMD_NEWWIN,
       CMD_RUN, CMD_STOP, CMD_CHECK, CMD_PACK, CMD_INSTALL, CMD_CLEARCON, CMD_TUTO, CMD_MYAPPS,
       CMD_EX0 = 100 };

#define NP_CON_H    170          /* the Atelier's console */
#define NP_CON_MAX  16384
#define AT_EX_DIR   "C:\\FarfaOS\\Lua\\Exemples"
#define AT_EX_MAX   12

struct notepad {
    int           h;
    char          path[FO_PATH_MAX];      /* "" for a new document */
    char         *t;                      /* the text, NUL-terminated */
    uint32_t      len, cap;
    uint32_t     *ls;                     /* line starts */
    uint32_t      nl, lcap;
    uint32_t      caret, anchor;
    int           has_sel;
    int32_t       want_col;               /* column kept by Up/Down, -1 none */
    int32_t       scroll_y;               /* first line shown */
    int32_t       scroll_x;               /* pixels */
    int           modified, crlf, was_latin1;
    struct np_op *undo;
    int           nundo, nredo_top;       /* undo[0..nundo) done, [nundo..nredo_top) undone */
    uint64_t      last_type_ms;
    app_dialog_t  dlg;
    int           dlg_kind, after;
    char          pending[FO_PATH_MAX];   /* a file to open once the question is answered */
    app_menu_t    menu;
    char          find[128];
    char          status[160];
    uint8_t       prev_buttons;
    int           dragging, drag_thumb, hover_btn;
    int32_t       drag_off;
    uint64_t      last_click_ms;
    int           clicks;
    int32_t       last_click_x, last_click_y;
    /* Atelier Lua */
    int           atelier;
    int           run;                    /* the running program, 0 none */
    spinlock_t    con_lock;
    char         *con;                    /* the console text (NP_CON_MAX) */
    uint32_t      con_len;
    volatile int  con_dirty, run_ended;
    int32_t       con_scroll;             /* lines up from the end */
    int           err_line;
    char          ex[AT_EX_MAX][48];      /* example file names */
    int           nex;
};

static int32_t s_cw;      /* width of a character cell (monospace font) */

static int32_t cellw(void)
{
    if (!s_cw) s_cw = app_text_w("0", NP_FONT, AF_MONO);
    return s_cw > 0 ? s_cw : 8;
}

/* -------------------------------------------------------------- the buffer */

static void reindex(struct notepad *np)
{
    uint32_t n = 1;
    for (uint32_t i = 0; i < np->len; i++) if (np->t[i] == '\n') n++;
    if (n > np->lcap) {
        uint32_t c = n + 256;
        uint32_t *nls = kmalloc(c * sizeof *nls);
        if (!nls) return;
        kfree(np->ls);
        np->ls = nls;
        np->lcap = c;
    }
    uint32_t k = 0;
    np->ls[k++] = 0;
    for (uint32_t i = 0; i < np->len; i++) if (np->t[i] == '\n') np->ls[k++] = i + 1;
    np->nl = k;
}

static int reserve(struct notepad *np, uint32_t need)
{
    if (need + 1 <= np->cap) return 0;
    uint32_t c = np->cap ? np->cap : 4096;
    while (c < need + 1) c *= 2;
    char *n = kmalloc(c);
    if (!n) return -1;
    if (np->len) memcpy(n, np->t, np->len);
    n[np->len] = 0;
    kfree(np->t);
    np->t = n;
    np->cap = c;
    return 0;
}

static uint32_t line_of(const struct notepad *np, uint32_t pos)
{
    uint32_t lo = 0, hi = np->nl;
    while (hi - lo > 1) {
        uint32_t mid = (lo + hi) / 2;
        if (np->ls[mid] <= pos) lo = mid; else hi = mid;
    }
    return lo;
}

static uint32_t line_end(const struct notepad *np, uint32_t line)
{
    return line + 1 < np->nl ? np->ls[line + 1] - 1 : np->len;
}

/* Display column of pos in its line (tabs expanded, one cell per character). */
static uint32_t col_of(const struct notepad *np, uint32_t pos)
{
    uint32_t start = np->ls[line_of(np, pos)], col = 0;
    for (uint32_t i = start; i < pos; i++) {
        unsigned char c = (unsigned char)np->t[i];
        if ((c & 0xC0) == 0x80) continue;
        col = c == '\t' ? (col / NP_TAB + 1) * NP_TAB : col + 1;
    }
    return col;
}

/* The byte in line at display column col (the nearest character boundary). */
static uint32_t pos_at_col(const struct notepad *np, uint32_t line, uint32_t col)
{
    uint32_t i = np->ls[line], e = line_end(np, line), c = 0;
    while (i < e) {
        unsigned char ch = (unsigned char)np->t[i];
        uint32_t nc = ch == '\t' ? (c / NP_TAB + 1) * NP_TAB : c + 1;
            if (nc > col) {
                if (col - c > (nc - c) / 2) {
                    i++;
                    while (i < e && ((unsigned char)np->t[i] & 0xC0) == 0x80) i++;
                }
                break;
            }
        c = nc;
        i++;
        while (i < e && ((unsigned char)np->t[i] & 0xC0) == 0x80) i++;
    }
    return i;
}

static uint32_t next_char(const struct notepad *np, uint32_t p)
{
    if (p >= np->len) return np->len;
    p++;
    while (p < np->len && ((unsigned char)np->t[p] & 0xC0) == 0x80) p++;
    return p;
}

static uint32_t prev_char(const struct notepad *np, uint32_t p)
{
    if (!p) return 0;
    p--;
    while (p && ((unsigned char)np->t[p] & 0xC0) == 0x80) p--;
    return p;
}

    static int is_word(unsigned char c) {
        return c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
               (c >= 'A' && c <= 'Z') || c == '_';
    }

static uint32_t word_left(const struct notepad *np, uint32_t p)
{
    while (p && !is_word((unsigned char)np->t[p - 1]) && np->t[p - 1] != '\n') p--;
    if (p && np->t[p - 1] == '\n' ) return p == np->caret ? p - 1 : p;
    while (p && is_word((unsigned char)np->t[p - 1])) p--;
    return p;
}

static uint32_t word_right(const struct notepad *np, uint32_t p)
{
    if (p < np->len && np->t[p] == '\n') return p + 1;
    while (p < np->len && is_word((unsigned char)np->t[p])) p++;
    while (p < np->len && !is_word((unsigned char)np->t[p]) && np->t[p] != '\n') p++;
    return p;
}

/* --------------------------------------------------------------- undo log */

static void undo_push(struct notepad *np, int del, uint32_t pos, const char *s, uint32_t n, int chain)
{
    if (!np->undo) {
        np->undo = kmalloc_zeroed(NP_UNDO_MAX * sizeof *np->undo);
        if (!np->undo) return;
    }
    for (int i = np->nundo; i < np->nredo_top; i++) kfree(np->undo[i].s);   /* the redo branch goes */
    np->nredo_top = np->nundo;
    /* typing: one op per word or so */
    uint64_t now = app_now_ms();
    if (!del && !chain && np->nundo && n == 1 && s[0] != '\n' && s[0] != ' ' && now - np->last_type_ms < 1500) {
        struct np_op *o = &np->undo[np->nundo - 1];
        if (!o->del && o->pos + o->n == pos && o->n < 4096) {
            char *ns = kmalloc(o->n + 1);
            if (ns) {
                memcpy(ns, o->s, o->n); ns[o->n] = s[0];
                kfree(o->s); o->s = ns; o->n++;
                np->last_type_ms = now;
                return;
            }
        }
    }
    np->last_type_ms = now;
    if (np->nundo == NP_UNDO_MAX) {
        kfree(np->undo[0].s);
        memmove(np->undo, np->undo + 1, (NP_UNDO_MAX - 1) * sizeof *np->undo);
        np->nundo--;
    }
    struct np_op *o = &np->undo[np->nundo];
    o->s = kmalloc(n ? n : 1);
    if (!o->s) return;
    memcpy(o->s, s, n);
    o->del = (uint8_t)del; o->chain = (uint8_t)chain; o->pos = pos; o->n = n;
    np->nundo++;
    np->nredo_top = np->nundo;
}

static void undo_clear(struct notepad *np)
{
    for (int i = 0; i < np->nredo_top; i++) kfree(np->undo[i].s);
    np->nundo = np->nredo_top = 0;
}

/* ------------------------------------------------------------ editing core */

static void set_title(struct notepad *np);

static int raw_insert(struct notepad *np, uint32_t pos, const char *s, uint32_t n)
{
    if (np->len + n > NP_MAX || reserve(np, np->len + n)) {
        memcpy(np->status, "Le document est trop gros pour le Bloc-notes (4 Mo au plus).", 62);
        return -1;
    }
    memmove(np->t + pos + n, np->t + pos, np->len - pos + 1);
    memcpy(np->t + pos, s, n);
    np->len += n;
    return 0;
}

static void raw_delete(struct notepad *np, uint32_t a, uint32_t b)
{
    memmove(np->t + a, np->t + b, np->len - b + 1);
    np->len -= b - a;
}

static void changed(struct notepad *np)
{
    reindex(np);
    if (!np->modified) { np->modified = 1; set_title(np); }
    np->want_col = -1;
}

static int sel_range(const struct notepad *np, uint32_t *a, uint32_t *b)
{
    if (!np->has_sel || np->anchor == np->caret) return 0;
    *a = np->anchor < np->caret ? np->anchor : np->caret;
    *b = np->anchor < np->caret ? np->caret : np->anchor;
    return 1;
}

static void clear_sel(struct notepad *np) { np->has_sel = 0; np->anchor = np->caret; }

/* Delete the selection (one undo step, chained to what follows if `chain`). */
static int delete_sel(struct notepad *np)
{
    uint32_t a, b;
    if (!sel_range(np, &a, &b)) { clear_sel(np); return 0; }
    undo_push(np, 1, a, np->t + a, b - a, 0);
    raw_delete(np, a, b);
    np->caret = a;
    clear_sel(np);
    changed(np);
    return 1;
}

static void insert_text(struct notepad *np, const char *s, uint32_t n)
{
    int had = delete_sel(np);
    if (!n) return;
    if (raw_insert(np, np->caret, s, n)) return;
    undo_push(np, 0, np->caret, s, n, had);
    np->caret += n;
    clear_sel(np);
    changed(np);
}

static void delete_range(struct notepad *np, uint32_t a, uint32_t b)
{
    if (a >= b) return;
    undo_push(np, 1, a, np->t + a, b - a, 0);
    raw_delete(np, a, b);
    np->caret = a;
    clear_sel(np);
    changed(np);
}

static void apply_op(struct notepad *np, const struct np_op *o, int undoing)
{
    int remove = undoing ? !o->del : o->del;
    if (remove) { raw_delete(np, o->pos, o->pos + o->n); np->caret = o->pos; }
    else { raw_insert(np, o->pos, o->s, o->n); np->caret = o->pos + o->n; }
    clear_sel(np);
}

static void do_undo(struct notepad *np)
{
    if (!np->nundo) return;
    for (;;) {
        struct np_op *o = &np->undo[--np->nundo];
        apply_op(np, o, 1);
        if (!o->chain || !np->nundo) break;
    }
    changed(np);
}

static void do_redo(struct notepad *np)
{
    if (np->nundo >= np->nredo_top) return;
    do {
        apply_op(np, &np->undo[np->nundo], 0);
        np->nundo++;
    } while (np->nundo < np->nredo_top && np->undo[np->nundo].chain);
    changed(np);
}

/* --------------------------------------------------------------- the file */

static const char *doc_name(const struct notepad *np)
{
    return np->path[0] ? fo_base(np->path) : "Sans titre";
}

static void set_title(struct notepad *np)
{
    char t[WM_TITLE_MAX];
    uint32_t o = 0;
    if (np->modified) t[o++] = '*';
    const char *n = doc_name(np);
    uint32_t l = (uint32_t)strlen(n);
    if (l > WM_TITLE_MAX - 16) l = WM_TITLE_MAX - 16;
    memcpy(t + o, n, l); o += l;
    if (np->atelier) memcpy(t + o, " - Atelier Lua", 15);
    else memcpy(t + o, " - Bloc-notes", 14);
    wm_set_title(np->h, t);
}

static int valid_utf8(const char *s, uint32_t n)
{
    for (uint32_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i];
        uint32_t k = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 9;
        if (k == 9 || i + k >= n + (k ? 0 : 1)) return 0;
        for (uint32_t j = 1; j <= k; j++) if (((unsigned char)s[i + j] & 0xC0) != 0x80) return 0;
        i += k + 1;
    }
    return 1;
}

static void reset_doc(struct notepad *np)
{
    np->len = 0;
    if (np->t) np->t[0] = 0;
    np->caret = np->anchor = 0;
    np->has_sel = 0;
    np->scroll_x = np->scroll_y = 0;
    np->modified = 0;
    np->crlf = 0;
    np->was_latin1 = 0;
    np->want_col = -1;
    undo_clear(np);
    reserve(np, 0);
    reindex(np);
}

/* Read path into the window. 0, or -1 with a status line. */
static int load_file(struct notepad *np, const char *path)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) || st.type == VFS_DIRECTORY) {
        memcpy(np->status, "Fichier introuvable.", 21);
        return -1;
    }
    if (st.size > NP_MAX) {
        memcpy(np->status, "Ce fichier est trop gros pour le Bloc-notes (4 Mo au plus).", 60);
        return -1;
    }
    struct vfs_node *f = vfs_open(path, VFS_O_READ);
    if (!f) { memcpy(np->status, "Impossible d'ouvrir ce fichier.", 32); return -1; }
    char *buf = kmalloc((uint32_t)st.size + 1);
    if (!buf) { vfs_close(f); memcpy(np->status, "M\xc3\xa9moire insuffisante.", 23); return -1; }
    uint32_t got = 0;
    while (got < st.size) {
        int n = vfs_read(f, got, (uint32_t)st.size - got, (uint8_t *)buf + got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    vfs_close(f);
    buf[got] = 0;
    for (uint32_t i = 0; i < got && i < 8192; i++)
        if (!buf[i]) {
            kfree(buf);
            memcpy(np->status, "Ce fichier n'est pas du texte (il contient des donn\xc3\xa9" "es binaires).", 70);
            return -1;
        }
    char *src = buf;
    uint32_t n = got;
    if (n >= 3 && (unsigned char)src[0] == 0xEF && (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF) {
        src += 3; n -= 3;                                       /* UTF-8 byte order mark */
    }
    reset_doc(np);
    int latin1 = !valid_utf8(src, n);
    uint32_t need = latin1 ? n * 2 : n;
    if (reserve(np, need)) { kfree(buf); memcpy(np->status, "M\xc3\xa9moire insuffisante.", 23); return -1; }
    uint32_t o = 0, crlf = 0;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r') {
            if (i + 1 < n && src[i + 1] == '\n') { crlf++; continue; }
            c = '\n';                                           /* old Mac line end */
        }
        if (latin1 && c >= 0x80) { np->t[o++] = (char)(0xC0 | (c >> 6)); np->t[o++] = (char)(0x80 | (c & 0x3F)); }
        else np->t[o++] = (char)c;
    }
    np->t[o] = 0;
    np->len = o;
    np->crlf = crlf > 0;
    np->was_latin1 = latin1;
    kfree(buf);
    uint32_t pl = (uint32_t)strlen(path);
    if (pl >= sizeof np->path) pl = sizeof np->path - 1;
    memcpy(np->path, path, pl);
    np->path[pl] = 0;
    reindex(np);
    set_title(np);
    np->status[0] = 0;
    app_recent_add(np->path);
    return 0;
}

static int save_file(struct notepad *np, const char *path)
{
    char dir[FO_PATH_MAX];
    fo_parent(path, dir);
    struct vfs_stat st;
    if (vfs_stat(dir, &st) || st.type != VFS_DIRECTORY) {
        memcpy(np->status, "Le dossier de destination n'existe pas.", 40);
        return -1;
    }
    if (!fo_valid_name(fo_base(path))) {
        memcpy(np->status, "Nom de fichier refus\xc3\xa9 (\\ / : * ? \" < > | interdits).", 56);
        return -1;
    }
    uint32_t extra = 0;
    if (np->crlf) for (uint32_t i = 0; i < np->len; i++) if (np->t[i] == '\n') extra++;
    char *out = kmalloc(np->len + extra + 1);
    if (!out) { memcpy(np->status, "M\xc3\xa9moire insuffisante.", 23); return -1; }
    uint32_t o = 0;
    for (uint32_t i = 0; i < np->len; i++) {
        if (np->crlf && np->t[i] == '\n') out[o++] = '\r';
        out[o++] = np->t[i];
    }
    if (vfs_stat(path, &st) != 0 && vfs_create(path, VFS_FILE) < 0) {
        kfree(out);
        memcpy(np->status, "Impossible de cr\xc3\xa9" "er le fichier (disque en lecture seule ?).", 62);
        return -1;
    }
    struct vfs_node *f = vfs_open(path, VFS_O_WRITE | VFS_O_TRUNC);
    int ok = 0;
    if (f) {
        uint32_t done = 0;
        ok = 1;
        while (done < o) {
            uint32_t chunk = o - done > 65536u ? 65536u : o - done;
            int w = vfs_write(f, done, chunk, (const uint8_t *)out + done);
            if (w != (int)chunk) { ok = 0; break; }
            done += chunk;
        }
        vfs_flush(f);
        vfs_close(f);
    }
    kfree(out);
        if (!ok) {
            memcpy(np->status, "L'enregistrement a échoué "
                               "(disque plein ou en lecture seule ?).", 66);
            return -1;
        }
    if (path != np->path) {
        uint32_t pl = (uint32_t)strlen(path);
        if (pl >= sizeof np->path) pl = sizeof np->path - 1;
        memmove(np->path, path, pl);
        np->path[pl] = 0;
    }
    np->modified = 0;
    np->was_latin1 = 0;
    set_title(np);
    np->status[0] = 0;
    char *s = np->status;
    const char *m = "Enregistr\xc3\xa9 : ";
    uint32_t k = 0;
    while (*m) s[k++] = *m++;
    for (const char *p = np->path; *p && k < sizeof np->status - 1; p++) s[k++] = *p;
    s[k] = 0;
    app_recent_add(np->path);
    return 0;
}

/* ------------------------------------------------------------- view logic */

static int32_t text_x(const struct notepad *np)
{
    /* the line-number gutter */
    uint32_t d = 1, n = np->nl;
    while (n >= 10) { n /= 10; d++; }
    if (d < 3) d = 3;
    return (int32_t)d * cellw() + 24;
}

static int con_h(const struct notepad *np)
{
    if (!np->atelier) return 0;
    int H = (int)appwin_client_h(np->h);
    return H - NP_TOOL_H - NP_STATUS_H > NP_CON_H + 80 ? NP_CON_H : 0;
}

static int visible_lines(const struct notepad *np)
{
    int vh = (int)appwin_client_h(np->h) - NP_TOOL_H - NP_STATUS_H - con_h(np);
    return vh > 0 ? vh / NP_LINE_H : 1;
}

static void clamp_scroll(struct notepad *np)
{
    int maxy = (int)np->nl - visible_lines(np);
    if (maxy < 0) maxy = 0;
    if (np->scroll_y > maxy) np->scroll_y = maxy;
    if (np->scroll_y < 0) np->scroll_y = 0;
    if (np->scroll_x < 0) np->scroll_x = 0;
}

static void ensure_caret_visible(struct notepad *np)
{
    int line = (int)line_of(np, np->caret), vis = visible_lines(np);
    if (line < np->scroll_y) np->scroll_y = line;
    if (line >= np->scroll_y + vis) np->scroll_y = line - vis + 1;
    int32_t cx = (int32_t)col_of(np, np->caret) * cellw();
    int32_t tw = (int32_t)wm_get_client_width(np->h) - text_x(np) - 24;
    if (cx < np->scroll_x) np->scroll_x = cx - tw / 3;
    if (cx > np->scroll_x + tw) np->scroll_x = cx - tw + tw / 3;
    clamp_scroll(np);
}

/* The text position under a client point. */
static uint32_t pos_at(const struct notepad *np, int32_t cx, int32_t cy)
{
    int32_t line = np->scroll_y + (cy - NP_TOOL_H) / NP_LINE_H;
    if (cy < NP_TOOL_H) line = np->scroll_y - 1;
    if (line < 0) return 0;
    if ((uint32_t)line >= np->nl) return np->len;
    int32_t x = cx - text_x(np) + np->scroll_x;
    uint32_t col = x <= 0 ? 0 : (uint32_t)((x + cellw() / 2) / cellw());
    return pos_at_col(np, (uint32_t)line, col);
}

/* ------------------------------------------------------------------ paint */

static const struct { int cmd; const char *tip; int icon; } tools[] = {
    { CMD_NEW,   "Nouveau (Ctrl+N)",        ICON_NEW },
    { CMD_OPEN,  "Ouvrir (Ctrl+O)",         ICON_OPEN },
    { CMD_SAVE,  "Enregistrer (Ctrl+S)",    ICON_SAVE },
    { CMD_CUT,   "Couper (Ctrl+X)",         ICON_CUT },
    { CMD_COPY,  "Copier (Ctrl+C)",         ICON_COPY },
    { CMD_PASTE, "Coller (Ctrl+V)",         ICON_PASTE },
    { CMD_UNDO,  "Annuler (Ctrl+Z)",        ICON_UNDO },
    { CMD_REDO,  "R\xc3\xa9tablir (Ctrl+Y)", ICON_REDO },
    { CMD_FIND,  "Rechercher (Ctrl+F)",     ICON_SEARCH },
};
#define NTOOLS ((int)(sizeof tools / sizeof tools[0]))

static int32_t tool_x(int i) { return 8 + i * 36 + (i >= 3 ? 12 : 0) + (i >= 6 ? 12 : 0) + (i >= 8 ? 12 : 0); }

static int tool_enabled(const struct notepad *np, int cmd)
{
    uint32_t a, b;
    switch (cmd) {
    case CMD_CUT: case CMD_COPY: return sel_range(np, &a, &b);
    case CMD_PASTE: return clipboard_text_len() != 0;
    case CMD_UNDO: return np->nundo > 0;
    case CMD_REDO: return np->nundo < np->nredo_top;
    default: return 1;
    }
}

/* The console: the last lines of con, con_scroll lines up from the end. */
#define CON_LINE_H 18
static void paint_console(struct notepad *np, app_canvas_t *c, int W, int y0, int ch)
{
    app_fill(c, 0, y0, W, ch, 0xFF141414u);
    app_fill(c, 0, y0, W, 1, AW_BORDER);
    app_fill(c, 0, y0 + 1, W, 25, AW_SIDE);
    app_text(c, 12, y0 + 5, "Console", 13, AF_BOLD, AW_TEXT2);
    const char *st = np->run ? "programme en cours  \xc2\xb7  Maj+F5 : arr\xc3\xaater"
                             : "F5 : ex\xc3\xa9" "cuter le programme  \xc2\xb7  ses print() s'affichent ici";
    app_text_fit(c, 80, y0 + 5, W - 100, st, 13, 0, np->run ? AW_ACCENT : AW_TEXT3);
    app_canvas_t cc;
    int top = y0 + 28, hh = ch - 30;
    if (hh <= 0 || app_canvas_sub(c, 0, top, (uint32_t)W, (uint32_t)hh, &cc)) return;
    uint64_t fl;
    spin_lock_irqsave(&np->con_lock, &fl);
    uint32_t n = np->con_len;
    int rows = hh / CON_LINE_H;
    /* walk back over rows + con_scroll lines from the end */
    uint32_t end = n;
    if (end && np->con[end - 1] == '\n') end--;
    int skip = np->con_scroll;
    uint32_t starts[64];
    int ns = 0;
    uint32_t e = end;
    while (ns < rows && ns < 64) {
        uint32_t b = e;
        while (b > 0 && np->con[b - 1] != '\n') b--;
        if (skip > 0) skip--;
        else starts[ns++] = b;
        if (b == 0) break;
        e = b - 1;
    }
    char line[256];
    for (int i = 0; i < ns; i++) {
        uint32_t b = starts[ns - 1 - i], k = 0;
        for (uint32_t q = b; q < n && np->con[q] != '\n' && k < sizeof line - 5; q++) {
            if (np->con[q] == '\t') { do line[k++] = ' '; while (k % 4 && k < sizeof line - 5); }
            else if ((unsigned char)np->con[q] >= 32 || (np->con[q] & 0x80)) line[k++] = np->con[q];
        }
        line[k] = 0;
        int err = !strncmp(line, "Erreur", 6) || !strncmp(line, "Le programme", 12);
        app_text_fit(&cc, 12, i * CON_LINE_H + 1, W - 24, line, 13, AF_MONO, err ? 0xFFFF7B7Bu : AW_TEXT2);
    }
    spin_unlock_irqrestore(&np->con_lock, fl);
    if (!n)
        app_text(&cc, 12, 2, "(rien pour l'instant)", 13, 0, 0xFF5E5E5Eu);
}

/* The console line under client y, as its text; 0 if none. */
static int console_line_at(struct notepad *np, int32_t cy, char *out, uint32_t cap)
{
    int H = (int)appwin_client_h(np->h), ch = con_h(np);
    int top = H - NP_STATUS_H - ch + 28;
    if (!ch || cy < top) return 0;
    int row = (cy - top) / CON_LINE_H, rows = (ch - 30) / CON_LINE_H;
    uint64_t fl;
    int ok = 0;
    spin_lock_irqsave(&np->con_lock, &fl);
    uint32_t end = np->con_len, starts[64], e;
    if (end && np->con[end - 1] == '\n') end--;
    int skip = np->con_scroll, ns = 0;
    e = end;
    while (np->con_len && ns < rows && ns < 64) {
        uint32_t b = e;
        while (b > 0 && np->con[b - 1] != '\n') b--;
        if (skip > 0) skip--;
        else starts[ns++] = b;
        if (b == 0) break;
        e = b - 1;
    }
    if (row >= 0 && row < ns) {
        uint32_t b = starts[ns - 1 - row], k = 0;
        while (b + k < np->con_len && np->con[b + k] != '\n' && k + 1 < cap) { out[k] = np->con[b + k]; k++; }
        out[k] = 0;
        ok = 1;
    }
    spin_unlock_irqrestore(&np->con_lock, fl);
    return ok;
}

static void np_paint(int h, void *ctx)
{
    struct notepad *np = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    int32_t cw = cellw();
    app_fill(&c, 0, 0, W, H, 0xFF1C1C1Cu);

    /* toolbar */
    app_fill(&c, 0, 0, W, NP_TOOL_H, AW_SIDE);
    for (int i = 0; i < NTOOLS; i++) {
        if (i == 3 || i == 6 || i == 8) app_fill(&c, tool_x(i) - 8, 12, 1, 20, AW_BORDER);
        app_button(&c, tool_x(i), 8, 32, 28, (system_icon_t)tools[i].icon, NULL, np->hover_btn == i,
                   tool_enabled(np, tools[i].cmd));
    }
    if (np->hover_btn >= 0) {
        const char *tip = tools[np->hover_btn].tip;
        app_text(&c, tool_x(NTOOLS - 1) + 48, 14, tip, 13, 0, AW_TEXT2);
    }
    app_fill(&c, 0, NP_TOOL_H - 1, W, 1, AW_BORDER);

    /* text */
    int32_t tx = text_x(np), top = NP_TOOL_H, vh = H - NP_TOOL_H - NP_STATUS_H - con_h(np);
    app_canvas_t ta;
    if (vh > 0 && !app_canvas_sub(&c, 0, top, (uint32_t)W, (uint32_t)vh, &ta)) {
        app_fill(&ta, 0, 0, tx - 8, vh, 0xFF202020u);
        uint32_t sa = 0, sb = 0;
        int sel = sel_range(np, &sa, &sb);
        uint32_t cur_line = line_of(np, np->caret);
        char disp[1024];
        for (int r = 0; r * NP_LINE_H < vh; r++) {
            uint32_t line = (uint32_t)(np->scroll_y + r);
            if (line >= np->nl) break;
            int32_t y = r * NP_LINE_H;
            if (line == cur_line && !sel) app_fill(&ta, tx - 8, y, W - tx + 8, NP_LINE_H, 0xFF262626u);
            /* line number */
            char num[12];
            uint32_t v = line + 1, k = 0;
            char tmp[12];
            do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            uint32_t q = 0;
            while (k) num[q++] = tmp[--k];
            num[q] = 0;
            app_text(&ta, tx - 16 - app_text_w(num, 12, AF_MONO), y + 3, num, 12, AF_MONO,
                     line == cur_line ? AW_TEXT2 : 0xFF5E5E5Eu);
            uint32_t s0 = np->ls[line], e0 = line_end(np, line);
            /* selection on this line */
            if (sel && sb > s0 && sa <= e0) {
                uint32_t a = sa > s0 ? sa : s0, b = sb < e0 ? sb : e0;
                int32_t xa = (int32_t)col_of(np, a) * cw, xb = (int32_t)col_of(np, b) * cw;
                if (sb > e0) xb += cw / 2;                    /* the line end is selected */
                app_fill(&ta, tx + xa - np->scroll_x, y, xb - xa, NP_LINE_H, AW_SEL);
            }
            /* the visible part, tabs expanded */
            uint32_t col = 0, o = 0, first_col = (uint32_t)(np->scroll_x / cw);
            uint32_t max_cols = (uint32_t)((W - tx) / cw) + 2;
            int32_t start_x = -1;
            for (uint32_t i = s0; i < e0 && o < sizeof disp - 8; ) {
                unsigned char ch = (unsigned char)np->t[i];
                uint32_t n = 1;
                while (i + n < e0 && ((unsigned char)np->t[i + n] & 0xC0) == 0x80) n++;
                uint32_t nc = ch == '\t' ? (col / NP_TAB + 1) * NP_TAB : col + 1;
                if (nc > first_col) {
                    if (start_x < 0) start_x = (int32_t)col * cw;
                    if (ch == '\t') { for (uint32_t k2 = col; k2 < nc; k2++) disp[o++] = ' '; }
                    else { memcpy(disp + o, np->t + i, n); o += n; }
                    if (nc > first_col + max_cols) break;
                }
                col = nc;
                i += n;
            }
            disp[o] = 0;
            if (o) app_text(&ta, tx + start_x - np->scroll_x, y + 2, disp, NP_FONT, AF_MONO, AW_TEXT);
            /* caret */
            if (line == cur_line && wm_get_focused_window() == h && !np->dlg.open) {
                int32_t cx = tx + (int32_t)col_of(np, np->caret) * cw - np->scroll_x;
                if (cx >= tx - 1) app_fill(&ta, cx, y + 2, 2, NP_LINE_H - 4, AW_ACCENT);
            }
        }
        app_fill(&ta, tx - 8, 0, 1, vh, AW_BORDER);
        /* vertical scrollbar */
        int vis = vh / NP_LINE_H;
        if ((int)np->nl > vis && vis > 0) {
            int th = vh * vis / (int)np->nl;
            if (th < 24) th = 24;
            int maxy = (int)np->nl - vis;
            int ty = maxy ? (vh - th) * np->scroll_y / maxy : 0;
            app_round(&ta, W - 10, ty + 2, 6, th - 4, 3, 0x60FFFFFFu);
        }
    }

    if (con_h(np)) paint_console(np, &c, W, H - NP_STATUS_H - con_h(np), con_h(np));

    /* status */
    app_fill(&c, 0, H - NP_STATUS_H, W, NP_STATUS_H, AW_SIDE);
    app_fill(&c, 0, H - NP_STATUS_H, W, 1, AW_BORDER);
    char st[160];
    uint32_t o = 0;
    st[0] = 0;
#define PUT(s_) do { const char *q_ = (s_); while (*q_ && o + 1 < sizeof st) st[o++] = *q_++; st[o] = 0; } while (0)
    char n1[16], n2[16];
    uint32_t v = line_of(np, np->caret) + 1, k = 0;
    char tmp[16];
    do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    uint32_t q = 0; while (k) n1[q++] = tmp[--k]; n1[q] = 0;
    v = col_of(np, np->caret) + 1; k = 0;
    do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    q = 0; while (k) n2[q++] = tmp[--k]; n2[q] = 0;
    PUT("Ligne "); PUT(n1); PUT(", colonne "); PUT(n2);
    uint32_t sa, sb;
    if (sel_range(np, &sa, &sb)) {
        uint32_t chars = 0;
        for (uint32_t i = sa; i < sb; i++) if (((unsigned char)np->t[i] & 0xC0) != 0x80) chars++;
        v = chars; k = 0;
        do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        q = 0; while (k) n1[q++] = tmp[--k]; n1[q] = 0;
            PUT("  ·  ");
            PUT(n1);
            PUT(chars > 1 ? " caractères sélectionnés" : " caractère sélectionné");
    }
#undef PUT
    app_text(&c, 12, H - NP_STATUS_H + 5, st, 13, 0, AW_TEXT2);
    const char *right = np->crlf ? "UTF-8  \xc2\xb7  Windows (CRLF)" : "UTF-8  \xc2\xb7  Unix (LF)";
    int rw = app_text_w(right, 13, 0);
    app_text(&c, W - 14 - rw, H - NP_STATUS_H + 5, right, 13, 0, AW_TEXT3);
    if (np->status[0])
        app_text_fit(&c, 320, H - NP_STATUS_H + 5, W - 340 - rw, np->status, 13, 0, AW_ACCENT);
    else if (np->was_latin1)
            app_text_fit(&c, 320, H - NP_STATUS_H + 5, W - 340 - rw,
                         "Lu en Latin-1, sera enregistré en UTF-8", 13, 0, AW_TEXT3);

    app_menu_paint(&c, &np->menu);
    app_dialog_paint(&c, &np->dlg);
}

/* --------------------------------------------------------------- commands */

static void ask(struct notepad *np, int kind, const char *title, const char *text, const char *yes,
                const char *no, const char *field)
{
    app_dialog_show(&np->dlg, kind, title, text, yes, no, 0);
    np->dlg_kind = kind;
    if (field) {
        np->dlg.field_on = 1;
        app_field_set(&np->dlg.field, field);
        np->dlg.field.focused = 1;
    }
}

static void ask_unsaved(struct notepad *np, int after)
{
    char t[300];
    uint32_t o = 0;
    const char *a = "Voulez-vous enregistrer les modifications de \xc2\xab ", *b = " \xc2\xbb ?";
    while (*a) t[o++] = *a++;
    for (const char *p = doc_name(np); *p && o < 250; p++) t[o++] = *p;
    while (*b) t[o++] = *b++;
    t[o] = 0;
    np->after = after;
    app_dialog_show(&np->dlg, DLG_UNSAVED, "Bloc-notes", t, "Enregistrer", "Annuler", 0);
    np->dlg.alt = "Ne pas enregistrer";
    np->dlg_kind = DLG_UNSAVED;
}

static void ask_save_as(struct notepad *np, int after)
{
    np->after = after;
    char p[FO_PATH_MAX];
    if (np->path[0]) memcpy(p, np->path, strlen(np->path) + 1);
    else memcpy(p, "C:\\Users\\Default\\Documents\\Sans titre.txt", 42);
    ask(np, DLG_SAVEAS, "Enregistrer sous",
        "Le chemin complet du fichier (par exemple C:\\Users\\Default\\Documents\\notes.txt) :",
        "Enregistrer", "Annuler", p);
    /* select the name without its extension */
    app_field_t *f = &np->dlg.field;
    uint32_t base = (uint32_t)(fo_base(f->text) - f->text), dot = f->len;
    for (uint32_t i = f->len; i > base; i--) if (f->text[i - 1] == '.') { dot = i - 1; break; }
    f->select_all = 0; f->anchor = base; f->caret = dot; f->has_sel = dot > base;
}

static void run_after(struct notepad *np);
static void at_new(struct notepad *np);

/* Save, then do what was waiting. 0 when saved. */
static int do_save(struct notepad *np, int after)
{
    if (!np->path[0]) { ask_save_as(np, after); return -1; }
    if (save_file(np, np->path)) return -1;
    np->after = after;
    run_after(np);
    return 0;
}

static void new_doc(struct notepad *np)
{
    np->path[0] = 0;
    reset_doc(np);
    set_title(np);
    np->status[0] = 0;
}

static void run_after(struct notepad *np)
{
    int a = np->after;
    np->after = AFTER_NONE;
    if (a == AFTER_CLOSE) {
        /* through the window manager's queue: this window goes after the
         * current event, and asks nothing more (no unsaved change now) */
        np->modified = 0;
        wm_close_window_if_gen(np->h, wm_get_window_generation(np->h));
    }
    else if (a == AFTER_NEW) { if (np->atelier) at_new(np); else new_doc(np); }
    else if (a == AFTER_OPEN) {
            if (np->pending[0]) {
                char p[FO_PATH_MAX];
                memcpy(p, np->pending, sizeof p);
                np->pending[0] = 0;
                load_file(np, p);
            }
        else ask(np, DLG_OPEN, "Ouvrir un fichier", "Le chemin complet du fichier \xc3\xa0 ouvrir :",
                 "Ouvrir", "Annuler", "C:\\Users\\Default\\Documents\\");
    }
}

static int find_next(struct notepad *np, int from_start_if_missing)
{
    uint32_t fl = (uint32_t)strlen(np->find);
    if (!fl) return 0;
    uint32_t start = np->has_sel ? (np->anchor > np->caret ? np->anchor : np->caret) : np->caret;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = pass ? 0 : start; i + fl <= np->len; i++) {
            uint32_t k = 0;
            while (k < fl) {
                char a = np->t[i + k], b = np->find[k];
                if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
                if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
                if (a != b) break;
                k++;
            }
            if (k == fl) {
                np->anchor = i; np->caret = i + fl; np->has_sel = 1;
                np->status[0] = 0;
                if (pass) memcpy(np->status, "Recherche reprise au d\xc3\xa9" "but.", 30);
                ensure_caret_visible(np);
                return 1;
            }
        }
        if (!from_start_if_missing) break;
    }
    memcpy(np->status, "Introuvable.", 13);
    return 0;
}

static void copy_sel(struct notepad *np)
{
    uint32_t a, b;
    if (!sel_range(np, &a, &b)) return;
    if (!np->crlf) { clipboard_set_text(np->t + a, b - a); return; }
    /* on the clipboard, Windows line ends (they paste everywhere) */
    uint32_t extra = 0;
    for (uint32_t i = a; i < b; i++) if (np->t[i] == '\n') extra++;
    char *t = kmalloc(b - a + extra + 1);
    if (!t) return;
    uint32_t o = 0;
    for (uint32_t i = a; i < b; i++) { if (np->t[i] == '\n') t[o++] = '\r'; t[o++] = np->t[i]; }
    clipboard_set_text(t, o);
    kfree(t);
}

static void paste(struct notepad *np)
{
    uint32_t n = clipboard_text_len();
    if (!n) return;
    if (n > NP_MAX) n = NP_MAX;
    char *t = kmalloc(n + 1);
    if (!t) return;
    clipboard_get_text(t, n + 1);
    uint32_t o = 0;
    for (uint32_t i = 0; t[i]; i++) {
        if (t[i] == '\r') { if (t[i + 1] == '\n') continue; t[o++] = '\n'; continue; }
        t[o++] = t[i];
    }
    insert_text(np, t, o);
    kfree(t);
}

/* ------------------------------------------------------- Atelier Lua */

static void con_append(struct notepad *np, const char *t, uint32_t n)
{
    uint64_t fl;
    if (!np->con) return;
    if (n > NP_CON_MAX / 2) { t += n - NP_CON_MAX / 2; n = NP_CON_MAX / 2; }
    spin_lock_irqsave(&np->con_lock, &fl);
    if (np->con_len + n > NP_CON_MAX) {             /* drop the oldest half, at a line end */
        uint32_t cut = np->con_len / 2;
        while (cut < np->con_len && np->con[cut] != '\n') cut++;
        if (cut < np->con_len) cut++;
        memmove(np->con, np->con + cut, np->con_len - cut);
        np->con_len -= cut;
    }
    memcpy(np->con + np->con_len, t, n);
    np->con_len += n;
    np->con_scroll = 0;
    spin_unlock_irqrestore(&np->con_lock, fl);
    np->con_dirty = 1;
}

static void con_puts(struct notepad *np, const char *t) { con_append(np, t, (uint32_t)strlen(t)); }

static void sk_print(void *ctx, const char *s, uint32_t n) { con_append(ctx, s, n); }
static void sk_error(void *ctx, const char *msg, int line)
{
    struct notepad *np = ctx;
    con_puts(np, "Erreur : ");
    con_puts(np, msg);
    con_puts(np, "\n");
    np->err_line = line;
}
static void sk_ended(void *ctx) { struct notepad *np = ctx; np->run_ended = 1; np->con_dirty = 1; }

static void go_line(struct notepad *np, uint32_t n)
{
    if (n < 1) n = 1;
    if (n > np->nl) n = np->nl;
    np->caret = np->ls[n - 1];
    np->anchor = line_end(np, n - 1);
    np->has_sel = np->anchor != np->caret;
    np->scroll_y = (int32_t)n - 1 - visible_lines(np) / 2;
    clamp_scroll(np);
}

static void at_stop(struct notepad *np)
{
    if (!np->run) return;
    int r = np->run;
    np->run = 0;
    lua_app_detach(r);
    lua_app_stop(r);
    con_puts(np, "Le programme a \xc3\xa9t\xc3\xa9 arr\xc3\xaat\xc3\xa9.\n");
}

static void at_run(struct notepad *np)
{
    at_stop(np);
    struct lua_manifest m;
    (void)lua_manifest_parse(np->t, np->len, &m);
    if (!m.name[0]) {
        const char *b = doc_name(np);
        uint32_t k = 0;
        while (b[k] && b[k] != '.' && k + 1 < sizeof m.name) { m.name[k] = b[k]; k++; }
        m.name[k] = 0;
    }
    np->err_line = 0;
    np->run_ended = 0;
    con_puts(np, "\xe2\x96\xb6 ");
    con_puts(np, m.name);
    con_puts(np, "\n");
    lua_sink_t sk = { sk_print, sk_error, sk_ended, np };
    char err[200];
    int r = lua_app_start(m.name, m.id, np->t, np->len, &sk, err, sizeof err);
    if (r < 0) { con_puts(np, "Erreur : "); con_puts(np, err); con_puts(np, "\n"); return; }
    np->run = r;
    if (!lua_app_running(r)) np->run = 0;
    if (np->err_line > 0) go_line(np, (uint32_t)np->err_line);
}

static void at_check(struct notepad *np)
{
    char err[400];
    int line = 0;
    if (lua_check(np->t, np->len, err, sizeof err, &line) == 0) {
        con_puts(np, "Syntaxe correcte : pas d'erreur trouv\xc3\xa9" "e avant l'ex\xc3\xa9" "cution.\n");
        return;
    }
    con_puts(np, "Erreur : ");
    con_puts(np, err);
    con_puts(np, "\n");
    if (line > 0) go_line(np, (uint32_t)line);
}

/* Build the package: 0 and *out (kmalloc'd), *m filled. */
static int at_package(struct notepad *np, struct lua_manifest *m, uint8_t **out, uint32_t *n)
{
    char err[300];
    int line = 0;
    if (lua_check(np->t, np->len, err, sizeof err, &line)) {
        con_puts(np, "Erreur : "); con_puts(np, err); con_puts(np, "\n");
        if (line > 0) go_line(np, (uint32_t)line);
        return -1;
    }
    (void)lua_manifest_parse(np->t, np->len, m);
    uint8_t *icon = NULL;
    uint32_t il = 0;
    if (m->icon[0]) {
        char d[FO_PATH_MAX], p[FO_PATH_MAX];
        if (np->path[0]) {
            fo_parent(np->path, d);
            if (!fo_join(d, m->icon, p)) icon = lua_read_file(p, &il, 1u << 20);
        }
        if (!icon || il < 4 || !((icon[0] == 0x89 && icon[1] == 'P') || (icon[0] == 0xFF && icon[1] == 0xD8))) {
            kfree(icon); icon = NULL; il = 0;
            con_puts(np, "Ic\xc3\xb4ne introuvable (une image PNG ou JPEG \xc3\xa0 c\xc3\xb4t\xc3\xa9 du programme) : "
                         "l'ic\xc3\xb4ne Lua sera utilis\xc3\xa9" "e.\n");
        }
    }
    int r = fapp_build(m, np->t, np->len, icon, il, out, n, err, sizeof err);
    kfree(icon);
    if (r) { con_puts(np, "Erreur : "); con_puts(np, err); con_puts(np, "\n"); }
    return r;
}

static void at_pack(struct notepad *np, int install)
{
    struct lua_manifest m;
    uint8_t *pk;
    uint32_t n;
    if (at_package(np, &m, &pk, &n)) return;
    char d[FO_PATH_MAX], name[48], p[FO_PATH_MAX];
    if (install) {
        struct vfs_stat st;
        if (vfs_stat(FAPP_DIR, &st) != 0) (void)vfs_create(FAPP_DIR, VFS_DIRECTORY);
        memcpy(d, FAPP_DIR, sizeof FAPP_DIR);
    } else if (np->path[0]) fo_parent(np->path, d);
    else memcpy(d, "C:\\Users\\Default\\Documents", 27);
    uint32_t l = (uint32_t)strlen(m.id);
    memcpy(name, m.id, l);
    memcpy(name + l, ".fapp", 6);
    int r = fo_join(d, name, p) ? -1 : lua_write_file(p, pk, n);
    kfree(pk);
    if (r) {
        con_puts(np, "Erreur : impossible d'\xc3\xa9" "crire le paquet (disque plein ou en lecture seule ?).\n");
        return;
    }
    if (install) {
        con_puts(np, "Install\xc3\xa9" "e : \xc2\xab ");
        con_puts(np, m.name);
        con_puts(np, " \xc2\xbb est dans Mes applications (menu D\xc3\xa9marrer).\n");
    } else {
        con_puts(np, "Paquet cr\xc3\xa9\xc3\xa9 : ");
        con_puts(np, p);
        con_puts(np, " (\xc3\xa0 copier sur un autre FarfaOS : un double-clic l'installe).\n");
    }
}

static void at_scan_examples(struct notepad *np)
{
    np->nex = 0;
    struct vfs_node *d = vfs_open(AT_EX_DIR, VFS_O_READ);
    if (!d) return;
    struct vfs_dirent e;
    for (uint32_t i = 0; i < 64 && np->nex < AT_EX_MAX; i++) {
        if (vfs_readdir_entry(d, i, &e) != VFS_DIR_ENTRY) break;
        uint32_t l = (uint32_t)strlen(e.name);
        if (e.type != VFS_FILE || l < 5 || l >= sizeof np->ex[0]) continue;
        const char *x = e.name + l - 4;
        if ((x[0] != '.') || (x[1] | 0x20) != 'l' || (x[2] | 0x20) != 'u' || (x[3] | 0x20) != 'a') continue;
        memcpy(np->ex[np->nex++], e.name, l + 1);
    }
    vfs_close(d);
    /* sorted by name (they start with a number) */
    for (int i = 1; i < np->nex; i++)
        for (int j = i; j > 0 && strcmp(np->ex[j - 1], np->ex[j]) > 0; j--) {
            char t[48];
            memcpy(t, np->ex[j], sizeof t);
            memcpy(np->ex[j], np->ex[j - 1], sizeof t);
            memcpy(np->ex[j - 1], t, sizeof t);
        }
}

static const char at_template[] =
    "-- @nom: Mon application\n"
    "-- @id: mon-application\n"
    "-- @version: 1.0\n"
    "-- @auteur: Moi\n"
    "-- @description: Ce que fait mon application.\n"
    "\n"
    "local f = fenetre.ouvrir(\"Mon application\", 420, 240)\n"
    "local clics = 0\n"
    "\n"
    "function f:dessiner()\n"
    "  local t = theme()\n"
    "  dessin.fond(t.fond)\n"
    "  dessin.texte(24, 24, \"Bonjour !\", t.texte, \"titre\")\n"
    "  dessin.texte(24, 70, \"Clics : \" .. clics, t.texte2)\n"
    "  dessin.bouton(24, 120, 160, 36, \"Cliquez-moi\", \"accent\")\n"
    "end\n"
    "\n"
    "function f:souris(evt, x, y)\n"
    "  if evt == \"appui\" and x >= 24 and x < 184 and y >= 120 and y < 156 then\n"
    "    clics = clics + 1\n"
    "    print(\"clic n\xc2\xb0\", clics)\n"
    "    return true            -- redessiner la fen\xc3\xaatre\n"
    "  end\n"
    "end\n";

static void at_new(struct notepad *np)
{
    np->path[0] = 0;
    reset_doc(np);
    uint32_t n = sizeof at_template - 1;
    if (reserve(np, n) == 0) {
        memcpy(np->t, at_template, n);
        np->t[n] = 0;
        np->len = n;
        reindex(np);
    }
    set_title(np);
}

static void do_cmd(struct notepad *np, int cmd)
{
    switch (cmd) {
    case CMD_NEW:
        if (np->modified) ask_unsaved(np, AFTER_NEW); else new_doc(np);
        break;
    case CMD_OPEN:
        np->pending[0] = 0;
        if (np->modified) ask_unsaved(np, AFTER_OPEN);
        else { np->after = AFTER_OPEN; run_after(np); }
        break;
    case CMD_SAVE: do_save(np, AFTER_NONE); break;
    case CMD_SAVEAS: ask_save_as(np, AFTER_NONE); break;
    case CMD_CUT: copy_sel(np); delete_sel(np); break;
    case CMD_COPY: copy_sel(np); break;
    case CMD_PASTE: paste(np); break;
    case CMD_DELETE: delete_sel(np); break;
    case CMD_UNDO: do_undo(np); break;
    case CMD_REDO: do_redo(np); break;
    case CMD_SELALL: np->anchor = 0; np->caret = np->len; np->has_sel = np->len > 0; break;
    case CMD_FIND: {
        uint32_t a, b;
        if (sel_range(np, &a, &b) && b - a < sizeof np->find && !memchr(np->t + a, '\n', b - a)) {
            memcpy(np->find, np->t + a, b - a);
            np->find[b - a] = 0;
        }
        ask(np, DLG_FIND, "Rechercher", "Le texte \xc3\xa0 chercher (sans tenir compte des majuscules). "
            "F3 cherche la suite.", "Suivant", "Fermer", np->find);
        np->dlg.field.select_all = 1;
        break;
    }
    case CMD_FINDNEXT:
        if (np->find[0]) find_next(np, 1); else { do_cmd(np, CMD_FIND); return; }
        break;
    case CMD_NEWWIN: if (np->atelier) atelier_open(NULL); else notepad_open(NULL); return;
    case CMD_RUN: at_run(np); break;
    case CMD_STOP: at_stop(np); break;
    case CMD_CHECK: at_check(np); break;
    case CMD_PACK: at_pack(np, 0); break;
    case CMD_INSTALL: at_pack(np, 1); break;
    case CMD_CLEARCON: { uint64_t fl; spin_lock_irqsave(&np->con_lock, &fl); np->con_len = 0; np->con_scroll = 0;
                         spin_unlock_irqrestore(&np->con_lock, fl); break; }
    case CMD_TUTO: browser_open("file:C:\\FarfaOS\\Web\\Aide\\creer-une-application.html"); return;
    case CMD_MYAPPS: mesapps_open(); return;
    case CMD_GOTO:
        ask(np, DLG_GOTO, "Aller \xc3\xa0 la ligne", "Le num\xc3\xa9ro de la ligne :", "Aller", "Annuler", "");
        break;
    default:
        if (cmd >= CMD_EX0 && cmd < CMD_EX0 + np->nex) {
            char p[FO_PATH_MAX];
            if (fo_join(AT_EX_DIR, np->ex[cmd - CMD_EX0], p)) break;
            memcpy(np->pending, p, sizeof p);
            if (np->modified) ask_unsaved(np, AFTER_OPEN);
            else { np->after = AFTER_OPEN; run_after(np); }
        }
        break;
    }
    ensure_caret_visible(np);
    appwin_invalidate(np->h);
}

static void dialog_answer(struct notepad *np, int r)
{
    int kind = np->dlg_kind;
    np->dlg_kind = DLG_NONE;
    char v[FO_PATH_MAX];
    uint32_t l = np->dlg.field.len < sizeof v - 1 ? np->dlg.field.len : sizeof v - 1;
    memcpy(v, np->dlg.field.text, l);
    v[l] = 0;
    switch (kind) {
    case DLG_UNSAVED:
        if (r == APP_DLG_YES) do_save(np, np->after);
        else if (r == APP_DLG_ALT) { np->modified = 0; run_after(np); }
        else np->after = AFTER_NONE;
        break;
    case DLG_SAVEAS:
        if (r != APP_DLG_YES) { np->after = AFTER_NONE; break; }
        if (v[0] && v[1] == ':' && v[2] == '\\' && strcmp(v, np->path) && fo_exists(v)) {
            memcpy(np->pending, v, sizeof v);
            app_dialog_show(&np->dlg, DLG_OVERWRITE, "Remplacer le fichier ?",
                            "Un fichier porte d\xc3\xa9j\xc3\xa0 ce nom. Le remplacer par ce document ?",
                            "Remplacer", "Annuler", 1);
            np->dlg_kind = DLG_OVERWRITE;
            break;
        }
            if (!(v[0] && v[1] == ':' && v[2] == '\\')) {
                memcpy(np->status, "Donnez un chemin complet, comme "
                                   "C:\\dossier\\nom.txt", 52);
                np->after = AFTER_NONE;
                break;
            }
        if (save_file(np, v) == 0) run_after(np); else np->after = AFTER_NONE;
        break;
    case DLG_OVERWRITE:
        if (r == APP_DLG_YES) { char p[FO_PATH_MAX]; memcpy(p, np->pending, sizeof p); np->pending[0] = 0;
                                if (save_file(np, p) == 0) run_after(np); else np->after = AFTER_NONE; }
        else { np->pending[0] = 0; np->after = AFTER_NONE; }
        break;
    case DLG_OPEN:
        if (r == APP_DLG_YES && v[0]) load_file(np, v);
        break;
    case DLG_FIND:
        if (r == APP_DLG_YES) {
            uint32_t fl = l < sizeof np->find - 1 ? l : sizeof np->find - 1;
            memcpy(np->find, v, fl);
            np->find[fl] = 0;
            find_next(np, 1);
        }
        break;
    case DLG_GOTO:
        if (r == APP_DLG_YES) {
            uint32_t n = 0;
            for (char *p = v; *p >= '0' && *p <= '9'; p++) n = n * 10 + (uint32_t)(*p - '0');
            if (n < 1) n = 1;
            if (n > np->nl) n = np->nl;
            np->caret = np->ls[n - 1];
            clear_sel(np);
            np->scroll_y = (int32_t)n - 1 - visible_lines(np) / 2;
            clamp_scroll(np);
        }
        break;
    default: break;
    }
    ensure_caret_visible(np);
    appwin_invalidate(np->h);
}

/* ------------------------------------------------------------------ input */

static void np_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct notepad *np = ctx;
    int pressed = (buttons & 1) && !(np->prev_buttons & 1);
    int rpressed = (buttons & 2) && !(np->prev_buttons & 2);
    np->prev_buttons = buttons;
    int W = (int)wm_get_client_width(h), H = (int)appwin_client_h(h);
    if (np->dlg.open) {
        int hv = np->dlg.hover;
        int r = app_dialog_mouse(&np->dlg, W, H, cx, cy, pressed);
        if (r != APP_DLG_NONE) dialog_answer(np, r);
        else if (hv != np->dlg.hover) appwin_invalidate(h);
        return;
    }
    if (np->menu.open) {
        int hv = np->menu.hover;
        int r = app_menu_mouse(&np->menu, cx, cy, pressed || rpressed);
        if (r >= 0) do_cmd(np, r);
        if (r != APP_MENU_NONE || hv != np->menu.hover) appwin_invalidate(h);
        return;
    }
    if (con_h(np) && cy >= H - NP_STATUS_H - con_h(np) && cy < H - NP_STATUS_H && !np->dragging && !np->drag_thumb) {
        char line[256];
        if (pressed && console_line_at(np, cy, line, sizeof line)) {
            /* « ... ligne 12 : ... » : go there */
            const char *q = strstr(line, "ligne ");
            uint32_t n = 0;
            if (q) for (q += 6; *q >= '0' && *q <= '9'; q++) n = n * 10 + (uint32_t)(*q - '0');
            if (n) { go_line(np, n); ensure_caret_visible(np); appwin_invalidate(h); }
        }
        return;
    }
    int hb = -1;
    if (cy >= 8 && cy < 36) for (int i = 0; i < NTOOLS; i++) if (cx >= tool_x(i) && cx < tool_x(i) + 32) hb = i;
    if (hb != np->hover_btn) { np->hover_btn = hb; appwin_invalidate(h); }
    int vh = H - NP_TOOL_H - NP_STATUS_H - con_h(np), vis = visible_lines(np);
    if (np->drag_thumb) {
        if (!(buttons & 1)) np->drag_thumb = 0;
        else if ((int)np->nl > vis) {
            int th = vh * vis / (int)np->nl; if (th < 24) th = 24;
            int maxy = (int)np->nl - vis;
            np->scroll_y = (vh - th) > 0 ? (cy - NP_TOOL_H - np->drag_off) * maxy / (vh - th) : 0;
            clamp_scroll(np);
            appwin_invalidate(h);
        }
        return;
    }
    if (np->dragging) {
        if (!(buttons & 1)) { np->dragging = 0; return; }
        if (cy < NP_TOOL_H && np->scroll_y > 0) np->scroll_y--;
        else if (cy >= NP_TOOL_H + vh) np->scroll_y++;
        clamp_scroll(np);
        np->caret = pos_at(np, cx, cy);
        np->has_sel = np->caret != np->anchor;
        np->want_col = -1;
        ensure_caret_visible(np);
        appwin_invalidate(h);
        return;
    }
    if (rpressed && cy >= NP_TOOL_H && cy < NP_TOOL_H + vh) {
        uint32_t a, b;
        if (!sel_range(np, &a, &b)) { np->caret = pos_at(np, cx, cy); clear_sel(np); }
        int has = sel_range(np, &a, &b);
        app_menu_item_t it[] = {
            { "Annuler", CMD_UNDO, (uint8_t)(np->nundo > 0), 0, APP_ICON(ICON_UNDO), "Ctrl+Z" },
            { "Couper", CMD_CUT, (uint8_t)has, 1, APP_ICON(ICON_CUT), "Ctrl+X" },
            { "Copier", CMD_COPY, (uint8_t)has, 0, APP_ICON(ICON_COPY), "Ctrl+C" },
            { "Coller", CMD_PASTE, (uint8_t)(clipboard_text_len() != 0), 0, APP_ICON(ICON_PASTE), "Ctrl+V" },
            { "Supprimer", CMD_DELETE, (uint8_t)has, 0, APP_ICON(ICON_DELETE), "Suppr" },
            { "Tout s\xc3\xa9lectionner", CMD_SELALL, 1, 1, APP_ICON(ICON_CHECK), "Ctrl+A" },
            { "Rechercher...", CMD_FIND, 1, 0, APP_ICON(ICON_SEARCH), "Ctrl+F" },
        };
        app_menu_show(&np->menu, cx, cy, it, (int)(sizeof it / sizeof it[0]), W, H);
        appwin_invalidate(h);
        return;
    }
    if (!pressed) return;
    if (hb >= 0) { if (tool_enabled(np, tools[hb].cmd)) do_cmd(np, tools[hb].cmd); return; }
    if (cy < NP_TOOL_H || cy >= NP_TOOL_H + vh) return;
    if ((int)np->nl > vis && cx >= W - 14) {                 /* scrollbar */
        int th = vh * vis / (int)np->nl; if (th < 24) th = 24;
        int maxy = (int)np->nl - vis;
        int ty = maxy ? (vh - th) * np->scroll_y / maxy : 0;
            if (cy - NP_TOOL_H >= ty && cy - NP_TOOL_H < ty + th) {
                np->drag_thumb = 1;
                np->drag_off = cy - NP_TOOL_H - ty;
            }
        else { np->scroll_y += (cy - NP_TOOL_H < ty) ? -vis : vis; clamp_scroll(np); }
        appwin_invalidate(h);
        return;
    }
    /* clicks: one places the caret (Shift extends), two pick a word, three the line */
    uint64_t now = app_now_ms();
    int32_t dx = cx - np->last_click_x, dy = cy - np->last_click_y;
    np->clicks = (now - np->last_click_ms < app_dblclick_ms() && dx * dx + dy * dy < 36) ? np->clicks + 1 : 1;
    np->last_click_ms = now;
    np->last_click_x = cx; np->last_click_y = cy;
    uint32_t p = pos_at(np, cx, cy);
    np->want_col = -1;
    if (np->clicks == 2) {
        uint32_t a = p, b = p;
        while (a && is_word((unsigned char)np->t[a - 1])) a--;
        while (b < np->len && is_word((unsigned char)np->t[b])) b++;
        if (a == b && b < np->len && np->t[b] != '\n') b = next_char(np, b);
        np->anchor = a; np->caret = b; np->has_sel = b > a;
    } else if (np->clicks >= 3) {
        uint32_t line = line_of(np, p);
        np->anchor = np->ls[line];
        np->caret = line + 1 < np->nl ? np->ls[line + 1] : np->len;
        np->has_sel = 1;
        np->clicks = 0;
    } else {
        uint16_t m = input_get_modifiers();
        if (m & MOD_SHIFT) { if (!np->has_sel) np->anchor = np->caret; np->caret = p; np->has_sel = 1; }
        else { np->caret = p; clear_sel(np); }
        np->dragging = 1;
        if (!(m & MOD_SHIFT)) np->anchor = p;
    }
    np->status[0] = 0;
    appwin_invalidate(h);
}

static void move_caret(struct notepad *np, uint32_t to, int shift)
{
    if (shift) { if (!np->has_sel) { np->anchor = np->caret; np->has_sel = 1; } }
    else clear_sel(np);
    np->caret = to;
    if (np->has_sel && np->anchor == np->caret) np->has_sel = 0;
}

static int np_key(int h, void *ctx, const appkey_t *k)
{
    struct notepad *np = ctx;
    (void)h;
    if (np->dlg.open) {
        int r = app_dialog_key(&np->dlg, k);
        if (r != APP_DLG_NONE) dialog_answer(np, r);
        return 1;
    }
    if (np->menu.open) {
        int r = app_menu_key(&np->menu, k);
        if (r >= 0) do_cmd(np, r);
        return 1;
    }
    int shift = (k->mods & AK_MOD_SHIFT) != 0, ctrl = (k->mods & AK_MOD_CTRL) != 0;
    uint32_t a, b;
    np->status[0] = 0;
    switch (k->code) {
    case AK_LEFT:
        if (!shift && sel_range(np, &a, &b)) move_caret(np, a, 0);
        else move_caret(np, ctrl ? word_left(np, np->caret) : prev_char(np, np->caret), shift);
        np->want_col = -1;
        break;
    case AK_RIGHT:
        if (!shift && sel_range(np, &a, &b)) move_caret(np, b, 0);
        else move_caret(np, ctrl ? word_right(np, np->caret) : next_char(np, np->caret), shift);
        np->want_col = -1;
        break;
    case AK_UP: case AK_DOWN: case AK_PGUP: case AK_PGDN: {
        uint32_t line = line_of(np, np->caret);
        if (np->want_col < 0) np->want_col = (int32_t)col_of(np, np->caret);
        int step = (k->code == AK_UP || k->code == AK_DOWN) ? 1 : visible_lines(np) - 1;
        if (step < 1) step = 1;
        int64_t nl = (int64_t)line + ((k->code == AK_UP || k->code == AK_PGUP) ? -step : step);
        if (nl < 0) { move_caret(np, 0, shift); break; }
        if (nl >= (int64_t)np->nl) { move_caret(np, np->len, shift); break; }
        if (k->code == AK_PGUP || k->code == AK_PGDN) np->scroll_y += (int32_t)(nl - (int64_t)line);
        int32_t keep = np->want_col;
        move_caret(np, pos_at_col(np, (uint32_t)nl, (uint32_t)np->want_col), shift);
        np->want_col = keep;
        break;
    }
    case AK_HOME: {
        uint32_t ls = np->ls[line_of(np, np->caret)], fi = ls;
        while (fi < np->len && (np->t[fi] == ' ' || np->t[fi] == '\t')) fi++;   /* first the indent end */
        move_caret(np, ctrl ? 0 : (np->caret == fi ? ls : fi), shift);
        np->want_col = -1;
        break;
    }
    case AK_END:
        move_caret(np, ctrl ? np->len : line_end(np, line_of(np, np->caret)), shift);
        np->want_col = -1;
        break;
    case AK_BACKSPACE:
        if (!delete_sel(np) && np->caret) {
            uint32_t from = ctrl ? word_left(np, np->caret) : prev_char(np, np->caret);
            delete_range(np, from, np->caret);
        }
        break;
    case AK_DELETE:
        if (!delete_sel(np) && np->caret < np->len) {
            uint32_t to = ctrl ? word_right(np, np->caret) : next_char(np, np->caret);
            uint32_t at = np->caret;
            delete_range(np, at, to);
        }
        break;
    case AK_ENTER: {
        /* a new line keeps the indent of this one */
        char buf[130];
        uint32_t n = 0, i = np->ls[line_of(np, np->caret)];
        buf[n++] = '\n';
        while (i < np->caret && (np->t[i] == ' ' || np->t[i] == '\t') && n < sizeof buf - 1) buf[n++] = np->t[i++];
        insert_text(np, buf, n);
        break;
    }
    case AK_TAB: insert_text(np, "\t", 1); break;
    case AK_ESC: clear_sel(np); break;
    case AK_F3: if (np->find[0]) find_next(np, 1); else do_cmd(np, CMD_FIND); break;
    case AK_F5:
        if (np->atelier) { do_cmd(np, shift ? CMD_STOP : CMD_RUN); return 1; }
        break;
    case AK_CHAR: {
        char c = k->ch;
        int cc = (unsigned char)c >= 1 && (unsigned char)c <= 26;
        if (cc || ctrl) {
            char l = cc ? (char)('a' + c - 1) : (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
            switch (l) {
            case 'a': do_cmd(np, CMD_SELALL); return 1;
            case 'c': do_cmd(np, CMD_COPY); return 1;
            case 'x': do_cmd(np, CMD_CUT); return 1;
            case 'v': do_cmd(np, CMD_PASTE); return 1;
            case 'z': do_cmd(np, CMD_UNDO); return 1;
            case 'y': do_cmd(np, CMD_REDO); return 1;
            case 's': do_cmd(np, shift ? CMD_SAVEAS : CMD_SAVE); return 1;
            case 'o': do_cmd(np, CMD_OPEN); return 1;
            case 'n': do_cmd(np, CMD_NEW); return 1;
            case 'f': do_cmd(np, CMD_FIND); return 1;
            case 'g': do_cmd(np, CMD_GOTO); return 1;
            default: return 0;
            }
        }
        if ((unsigned char)c < 32) return 0;
        char u[4];
        uint32_t n = app_key_utf8(c, u);
        if (!n) return 0;
        insert_text(np, u, n);
        break;
    }
    default:
        return 0;
    }
    ensure_caret_visible(np);
    return 1;
}

static void np_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct notepad *np = ctx;
    (void)h; (void)cx;
    if (np->menu.open || np->dlg.open) return;
    int H = (int)appwin_client_h(np->h);
    if (con_h(np) && cy >= H - NP_STATUS_H - con_h(np)) {
        np->con_scroll -= notches * 2;
        if (np->con_scroll < 0) np->con_scroll = 0;
        if (np->con_scroll > 2000) np->con_scroll = 2000;
        appwin_invalidate(np->h);
        return;
    }
    np->scroll_y += notches * 3;
    clamp_scroll(np);
}

static int np_close_request(int h, void *ctx)
{
    struct notepad *np = ctx;
    (void)h;
    if (!np->modified) return 1;
    if (np->dlg.open) return 0;
    ask_unsaved(np, AFTER_CLOSE);
    wm_raise_window(np->h);
    wm_focus_window(np->h);
    appwin_invalidate(np->h);
    return 0;
}

static void np_destroyed(int h, void *ctx)
{
    struct notepad *np = ctx;
    (void)h;
    if (np->run) { lua_app_detach(np->run); lua_app_stop(np->run); np->run = 0; }
    undo_clear(np);
    kfree(np->undo);
    kfree(np->t);
    kfree(np->ls);
    kfree(np->con);
    kfree(np);
}

static void np_tick(int h, void *ctx)
{
    struct notepad *np = ctx;
    if (np->run_ended) {
        np->run_ended = 0;
        if (np->run && !lua_app_running(np->run)) np->run = 0;
        appwin_invalidate(h);
    }
    if (np->run && !lua_app_running(np->run)) { np->run = 0; appwin_invalidate(h); }
    if (np->con_dirty) {
        np->con_dirty = 0;
        if (np->err_line > 0 && !np->run) {
            go_line(np, (uint32_t)np->err_line);
            np->err_line = 0;
            ensure_caret_visible(np);
            wm_raise_window(h);
            wm_focus_window(h);
        }
        appwin_invalidate(h);
    }
}

/* ---- menu bar ---- */
static const app_menubar_entry_t np_bar[] = {
    { "Fichier", 'f' }, { "\xc3\x89" "dition", 'e' }, { "Aide", 'a' },
};
static const app_menubar_entry_t at_bar[] = {
    { "Fichier", 'f' }, { "\xc3\x89" "dition", 'e' }, { "Programme", 'p' }, { "Exemples", 'x' }, { "Aide", 'a' },
};

static int np_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct notepad *np = ctx;
    uint32_t a, b;
    uint8_t has = (uint8_t)(sel_range(np, &a, &b) && b > a);
    int n = 0;
    (void)h;
    if (max < 12) return 0;
    np->menu.open = 0;                      /* its right-click menu, if open */
    switch (menu) {
    case 0:
        it[n++] = (app_menu_item_t){ "Nouveau", CMD_NEW, 1, 0, APP_ICON(ICON_NEW), "Ctrl+N" };
        it[n++] = (app_menu_item_t){ "Nouvelle fen\xc3\xaatre", CMD_NEWWIN, 1, 0, 0, NULL };
        it[n++] = (app_menu_item_t){ "Ouvrir...", CMD_OPEN, 1, 0, APP_ICON(ICON_OPEN), "Ctrl+O" };
        it[n++] = (app_menu_item_t){ "Enregistrer", CMD_SAVE, 1, 1, APP_ICON(ICON_SAVE), "Ctrl+S" };
        it[n++] = (app_menu_item_t){ "Enregistrer sous...", CMD_SAVEAS, 1, 0, 0, NULL };
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), "Alt+F4" };
        break;
    case 1:
        it[n++] = (app_menu_item_t){ "Annuler", CMD_UNDO, (uint8_t)(np->nundo > 0), 0, APP_ICON(ICON_UNDO), "Ctrl+Z" };
        it[n++] = (app_menu_item_t){ "R\xc3\xa9tablir", CMD_REDO, (uint8_t)(np->nredo_top > np->nundo),
                                     0, APP_ICON(ICON_REDO), "Ctrl+Y" };
        it[n++] = (app_menu_item_t){ "Couper", CMD_CUT, has, 1, APP_ICON(ICON_CUT), "Ctrl+X" };
        it[n++] = (app_menu_item_t){ "Copier", CMD_COPY, has, 0, APP_ICON(ICON_COPY), "Ctrl+C" };
        it[n++] = (app_menu_item_t){ "Coller", CMD_PASTE, (uint8_t)(clipboard_text_len() != 0), 0,
                                     APP_ICON(ICON_PASTE), "Ctrl+V" };
        it[n++] = (app_menu_item_t){ "Supprimer", CMD_DELETE, has, 0, APP_ICON(ICON_DELETE), "Suppr" };
        it[n++] = (app_menu_item_t){ "Rechercher...", CMD_FIND, 1, 1, APP_ICON(ICON_SEARCH), "Ctrl+F" };
        it[n++] = (app_menu_item_t){ "Rechercher le suivant", CMD_FINDNEXT, 1, 0, 0, "F3" };
        it[n++] = (app_menu_item_t){ "Atteindre la ligne...", CMD_GOTO, 1, 0, 0, "Ctrl+G" };
        it[n++] = (app_menu_item_t){ "Tout s\xc3\xa9lectionner", CMD_SELALL, 1, 1, APP_ICON(ICON_CHECK), "Ctrl+A" };
        break;
    default:
        if (np->atelier && menu == 2) {
            it[n++] = (app_menu_item_t){ "Ex\xc3\xa9" "cuter", CMD_RUN, 1, 0, APP_ICON(ICON_FORWARD), "F5" };
            it[n++] = (app_menu_item_t){ "Arr\xc3\xaater", CMD_STOP, (uint8_t)(np->run != 0), 0, 0, "Maj+F5" };
            it[n++] = (app_menu_item_t){ "V\xc3\xa9rifier la syntaxe", CMD_CHECK, 1, 1, APP_ICON(ICON_CHECK), NULL };
            it[n++] = (app_menu_item_t){ "Cr\xc3\xa9" "er l'application (.fapp)", CMD_PACK, 1, 1,
                                         APP_ICON(ICON_SAVE), NULL };
            it[n++] = (app_menu_item_t){ "Installer dans Mes applications", CMD_INSTALL, 1, 0, 0, NULL };
            it[n++] = (app_menu_item_t){ "Ouvrir Mes applications", CMD_MYAPPS, 1, 0, 0, NULL };
            it[n++] = (app_menu_item_t){ "Effacer la console", CMD_CLEARCON, 1, 1, 0, NULL };
            break;
        }
        if (np->atelier && menu == 3) {
            at_scan_examples(np);
            for (int i = 0; i < np->nex && n < max; i++)
                it[n++] = (app_menu_item_t){ np->ex[i], CMD_EX0 + i, 1, 0, 0, NULL };
            if (!n) it[n++] = (app_menu_item_t){ "(aucun exemple trouv\xc3\xa9)", 0, 0, 0, 0, NULL };
            break;
        }
        if (np->atelier)
            it[n++] = (app_menu_item_t){ "Tutoriel : cr\xc3\xa9" "er une application", CMD_TUTO, 1, 0,
                                         APP_ICON(ICON_INFO), NULL };
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, (uint8_t)np->atelier,
                                     APP_ICON(ICON_INFO), NULL };
        break;
    }
    return n;
}

static void np_menu_cmd(int h, void *ctx, int id)
{
    (void)h;
    do_cmd((struct notepad *)ctx, id);
}

static const appwin_ops_t np_ops = {
    .paint = np_paint, .mouse = np_mouse, .key = np_key, .wheel = np_wheel,
    .tick = np_tick, .destroyed = np_destroyed, .close_request = np_close_request,
    .menu_items = np_menu_items, .menu_cmd = np_menu_cmd,
};

static void np_open_ex(const char *path, int atelier)
{
    struct notepad *np = kmalloc_zeroed(sizeof *np);
    if (!np) return;
    np->atelier = atelier;
    np->con_lock = (spinlock_t)SPINLOCK_INIT;
    if (atelier && !(np->con = kmalloc(NP_CON_MAX))) { kfree(np); return; }
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    int h = wm_create_window(atelier ? "Atelier Lua" : "Sans titre - Bloc-notes", 260 + off, 100 + off,
                             atelier ? 1000u : 900u, atelier ? 760u : 620u, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(np); return; }
    np->h = h;
    np->hover_btn = -1;
    np->want_col = -1;
    reset_doc(np);
    if (!np->t || !np->ls || appwin_attach(h, &np_ops, np)) {
        wm_destroy_window(h);
        kfree(np->t); kfree(np->ls); kfree(np->con); kfree(np);
        return;
    }
    appwin_set_kind(h, atelier ? APPK_ATELIER : APPK_NOTEPAD);
    if (atelier) appwin_set_menubar(h, at_bar, 5);
    else appwin_set_menubar(h, np_bar, 3);
    if (path && path[0]) load_file(np, path);
    else if (atelier) at_new(np);
    set_title(np);
    wm_raise_window(h);
    wm_focus_window(h);
    klog(LOG_INFO, "notepad", "opened '%s'%s", (const char *)(path && path[0] ? path : "(new)"),
         (const char *)(atelier ? " (Atelier Lua)" : ""));
}

void notepad_open(const char *path) { np_open_ex(path, 0); }
void atelier_open(const char *path) { np_open_ex(path, 1); }

/* notepad.exe [fichier], or notepad.exe atelier:[fichier] for the Atelier Lua. */
int farfa_app_main(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : NULL;
    if (a && !strncmp(a, "atelier:", 8)) atelier_open(a[8] ? a + 8 : NULL);
    else notepad_open(a && a[0] ? a : NULL);
    return 0;
}
