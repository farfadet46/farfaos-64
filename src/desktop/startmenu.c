/* ============================================================================
 * startmenu.c -- the Start menu
 *
 * Two pages and a search:
 *   - Épinglées: the pinned items, then the files opened recently;
 *   - Toutes les applications: the system's and the installed packages
 *     (C:\Programmes), in alphabetical order;
 *   - typing anywhere searches the applications, the settings, the user's
 *     files, and offers a search on the Web.
 * At the bottom: the account, a few places, and the power menu. A right click
 * on an item pins it, takes it off, or opens its folder. Arrows, Tab and
 * Entrée do everything without the mouse.
 * ============================================================================ */

#include "shell_int.h"
#include "desktop/lua_host.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"

#define SM_W        660
#define SM_H_MAX    652
#define PADX        28
#define INNER       (SM_W - 2 * PADX)
#define COLS        6
#define CELL_W      (INNER / COLS)
#define CELL_H      86
#define ROWS        3
#define Y_FIELD     20
#define Y_HEAD      76
#define Y_GRID      106
#define Y_LIST      106
#define ROW_H       44
#define HEAD_H      30
#define REC_H       48
#define NRES        9
#define NALL        (PA_NAPPS + 48)

enum { V_PINS, V_ALL };

static uint8_t     s_open;
static int         s_view;
static app_field_t s_field;
static int         s_hover = -1;       /* hit code */
static int         s_sel = -1;         /* chosen with the keyboard: index in the current list */
static int32_t     s_scroll;           /* pixels in the list, rows in the grid */
static struct sh_item s_res[NRES], s_all[NALL];
static int         s_nres, s_nall;

/* hit codes */
enum { H_FIELD = 0x400, H_TOGGLE, H_USER, H_POWER, H_DOCS, H_DL, H_SETTINGS };
#define H_PIN(i) (0x100 + (i))
#define H_REC(i) (0x200 + (i))
#define H_RES(i) (0x300 + (i))
#define H_ALL(i) (0x500 + (i))

static int32_t sm_h(void)
{
    int32_t h = (int32_t)fb_get_height() - TASKBAR_HEIGHT - 24;
    return h > SM_H_MAX ? SM_H_MAX : h;
}
static int32_t sm_x(void) { return ((int32_t)fb_get_width() - SM_W) / 2; }
static int32_t sm_y(void) { return (int32_t)fb_get_height() - TASKBAR_HEIGHT - 12 - sm_h(); }
static int32_t y_bottom(void) { return sm_h() - 64; }
static int32_t y_recent(void) { return Y_GRID + ROWS * CELL_H + 14; }

/* ---------------------------------------------------------------- search */

/* lower-case ASCII and fold the common French accents (UTF-8 é è ê ë à â ç î ï ô ù û) */
static int fold_at(const char *s, int *len)
{
    unsigned char c = (unsigned char)s[0];
    *len = 1;
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c == 0xC3 && s[1]) {
        unsigned char d = (unsigned char)s[1] | 0x20;   /* upper -> lower in Latin-1 */
        *len = 2;
        if (d >= 0xA8 && d <= 0xAB) return 'e';
        if (d >= 0xA0 && d <= 0xA5) return 'a';
        if (d == 0xA7) return 'c';
        if (d >= 0xAC && d <= 0xAF) return 'i';
        if (d >= 0xB2 && d <= 0xB6) return 'o';
        if (d >= 0xB9 && d <= 0xBC) return 'u';
        return d;
    }
    return c;
}

static int contains_folded(const char *hay, const char *needle)
{
    for (const char *h = hay; *h; ) {
        const char *a = h, *b = needle;
        int la, lb;
        while (*a && *b && fold_at(a, &la) == fold_at(b, &lb)) { a += la; b += lb; }
        if (!*b) return 1;
        fold_at(h, &la);
        h += la;
    }
    return 0;
}

static int compare_folded(const char *a, const char *b)
{
    int la, lb;
    while (*a && *b) {
        int d = fold_at(a, &la) - fold_at(b, &lb);
        if (d) return d;
        a += la; b += lb;
    }
    return (uint8_t)*a - (uint8_t)*b;
}

/* The settings that can be found by name, and other words for them. */
static const struct { uint8_t page; const char *name, *words; } s_pages[] = {
    { SETP_SYSTEM,   "Syst\xc3\xa8me",             "processeur m\xc3\xa9moire informations pc" },
    { SETP_DISPLAY,  "\xc3\x89" "cran et veille",
      "affichage r\xc3\xa9solution luminosit\xc3\xa9 \xc3\xa9" "conomiseur" },
    { SETP_SOUND,    "Son",                        "volume audio haut-parleur muet" },
    { SETP_MOUSE,    "Souris",                     "pointeur curseur double-clic gaucher" },
    { SETP_PERSO,    "Personnalisation",           "fond d'\xc3\xa9" "cran couleur accent th\xc3\xa8me" },
    { SETP_ACCESS,   "Accessibilit\xc3\xa9",       "contraste taille du texte" },
    { SETP_NETWORK,  "R\xc3\xa9seau et Internet",  "ip dns connexion wifi" },
    { SETP_ACCOUNT,  "Comptes",                    "mot de passe utilisateur nom verrouillage" },
    { SETP_TIME,     "Date, heure et r\xc3\xa9gion", "horloge fuseau format" },
    { SETP_KEYBOARD, "Clavier",                    "azerty qwerty disposition touches" },
    { SETP_STORAGE,  "Stockage",                   "disque espace place" },
    { SETP_APPS,     "Applications par d\xc3\xa9" "faut", "ouvrir avec association" },
    { SETP_UPDATE,   "Mises \xc3\xa0 jour",        "version update" },
    { SETP_ABOUT,    "\xc3\x80 propos",            "version licence" },
};

static struct sh_item *add_result(void) { return s_nres < NRES - 1 ? &s_res[s_nres++] : NULL; }

/* The names in dir, and one level below when deep. budget: entries to read. */
static void search_dir(const char *dir, const char *q, int deep, int *budget)
{
    struct vfs_node *d = vfs_open_listed(dir);
    if (!d) return;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    for (uint32_t i = 0; de && *budget > 0 && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
        char p[260];
        uint32_t dl = (uint32_t)strlen(dir), nl = (uint32_t)strlen(de->name);
        --*budget;
        if (de->name[0] == '.' || dl + nl + 2 >= sizeof p) continue;
        memcpy(p, dir, dl);
        if (p[dl - 1] != '\\') p[dl++] = '\\';
        memcpy(p + dl, de->name, nl + 1);
        if (contains_folded(de->name, q)) {
            struct sh_item *r = add_result();
            if (!r) break;
            sh_item_path(r, de->type == VFS_DIRECTORY ? SI_DIR : SI_FILE, p);
        }
        if (deep && de->type == VFS_DIRECTORY) search_dir(p, q, 0, budget);
    }
    kfree(de);
    vfs_close(d);
}

static void load_all(void);

static void run_search(void)
{
    const char *q = s_field.text;
    s_nres = 0;
    s_sel = 0;
    s_scroll = 0;
    if (!s_field.len) { s_sel = -1; return; }
    if (!s_nall) load_all();
    for (int i = 0; i < s_nall; i++)
        if (contains_folded(s_all[i].name, q)) { struct sh_item *r = add_result(); if (r) *r = s_all[i]; }
    for (int i = PA_NAPPS; i < PA_COUNT; i++)
        if (contains_folded(sh_apps[i].label, q)) { struct sh_item *r = add_result(); if (r) sh_item_app(r, i); }
    for (int pass = 0; pass < 2; pass++)           /* by name, then by the other words */
        for (unsigned i = 0; i < sizeof s_pages / sizeof s_pages[0]; i++) {
            int by_name = contains_folded(s_pages[i].name, q);
            if (pass ? by_name || s_field.len < 3 || !contains_folded(s_pages[i].words, q) : !by_name) continue;
            struct sh_item *r = add_result();
            if (!r) break;
            memset(r, 0, sizeof *r);
            r->kind = SI_PAGE;
            r->id = s_pages[i].page;
            strlcpy(r->name, s_pages[i].name, sizeof r->name);
        }
    static const char *const dirs[] = { "Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos" };
    int budget = 800;
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char d[64];
        snprintf(d, sizeof d, "C:\\Users\\Default\\%s", dirs[i]);
        search_dir(d, q, 1, &budget);
    }
    search_dir("C:\\", q, 0, &budget);
    struct sh_item *w = &s_res[s_nres++];          /* always the last one */
    memset(w, 0, sizeof *w);
    w->kind = SI_WEB;
    strlcpy(w->path, q, sizeof w->path);
    snprintf(w->name, sizeof w->name, "Rechercher \xc2\xab %.60s \xc2\xbb sur le Web", q);
}

/* ---------------------------------------------------- all the applications */

/* An installed package is shown under its own name (48 bytes at 48 in its
 * header, lua/fapp.c), or the file's when it cannot be read. */
void sh_pkg_name(struct sh_item *it)
{
    uint8_t hdr[96];
    uint32_t l = (uint32_t)strlen(it->name);
    if (l > 5) it->name[l - 5] = 0;
    struct vfs_node *f = vfs_open(it->path, VFS_O_READ);
    if (!f) return;
    if (vfs_read(f, 0, sizeof hdr, hdr) == (int)sizeof hdr && !memcmp(hdr, "FAPP", 4) && hdr[48]) {
        memcpy(it->name, hdr + 48, 47);
        it->name[47] = 0;
    }
    vfs_close(f);
}

static void load_all(void)
{
    s_nall = 0;
    for (int i = 0; i < PA_NAPPS; i++) sh_item_app(&s_all[s_nall++], i);
    struct vfs_node *d = vfs_open_listed(FAPP_DIR);
    struct vfs_dirent *de = d ? kmalloc(sizeof *de) : NULL;
    for (uint32_t i = 0; de && i < 512 && s_nall < NALL && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
        uint32_t l = (uint32_t)strlen(de->name);
        char p[200];
        if (de->type != VFS_FILE || l < 6 || compare_folded(de->name + l - 5, ".fapp")) continue;
        snprintf(p, sizeof p, FAPP_DIR "\\%s", de->name);
        struct sh_item *it = &s_all[s_nall];
        sh_item_path(it, SI_PKG, p);
        sh_pkg_name(it);
        s_nall++;
    }
    kfree(de);
    if (d) vfs_close(d);
    for (int i = 1; i < s_nall; i++) {
        static struct sh_item t;
        int j = i;
        t = s_all[i];
        for (; j > 0 && compare_folded(s_all[j - 1].name, t.name) > 0; j--) s_all[j] = s_all[j - 1];
        s_all[j] = t;
    }
}

static int letter_of(int i)
{
    int l, c = fold_at(s_all[i].name, &l);
    return c >= 'a' && c <= 'z' ? c - 32 : '#';
}

/* Top of row i in the list (its letter, when it starts one, is above it). */
static int32_t all_y(int i)
{
    int32_t y = 0;
    for (int k = 0; k <= i && k < s_nall; k++) {
        if (!k || letter_of(k) != letter_of(k - 1)) y += HEAD_H;
        if (k < i) y += ROW_H;
    }
    return y;
}

static int32_t list_h(void) { return y_bottom() - Y_LIST - 8; }

static int32_t list_max(void)
{
    int32_t m = s_nall ? all_y(s_nall - 1) + ROW_H - list_h() : 0;
    return m > 0 ? m : 0;
}

static int32_t grid_max(void)
{
    int rows = (sh_start_pins.n + COLS - 1) / COLS;
    return rows > ROWS ? rows - ROWS : 0;
}

/* ------------------------------------------------------------ open, close */

void sm_open(void)
{
    s_open = 1;
    s_view = V_PINS;
    s_scroll = 0;
    app_field_set(&s_field, "");
    s_field.focused = 1;
    s_nres = s_nall = 0;
    s_hover = s_sel = -1;
    sh_pins_load(&sh_start_pins);
    wm_mark_dirty();
}

void sm_close(void)
{
    if (!s_open) return;
    s_open = 0;
    s_field.focused = 0;
    wm_mark_dirty();
}

int  sm_is_open(void) { return s_open; }

void sm_refresh(void)
{
    if (s_view == V_PINS && s_scroll > grid_max()) s_scroll = grid_max();
    if (s_view == V_PINS && s_sel >= sh_start_pins.n) s_sel = -1;
    wm_mark_dirty();
}

int sm_inside(int32_t mx, int32_t my)
{
    return mx >= sm_x() && mx < sm_x() + SM_W && my >= sm_y() && my < sm_y() + sm_h();
}

/* --------------------------------------------------------------- hit test */

static const char *toggle_label(void)
{
    return s_view == V_ALL ? "Retour" : "Toutes les applications";
}

static int32_t toggle_w(void) { return app_text_w(toggle_label(), 13, 0) + 40; }

static int sm_hit(int32_t rx, int32_t ry)
{
    if (ry >= Y_FIELD && ry < Y_FIELD + 38 && rx >= PADX && rx < SM_W - PADX) return H_FIELD;
    if (ry >= y_bottom()) {
        int32_t i = (SM_W - PADX - rx) / 44;
        static const int b[] = { H_POWER, H_SETTINGS, H_DL, H_DOCS };
        if (rx < SM_W - PADX && i >= 0 && i < 4) return b[i];
        return rx >= PADX - 8 && rx < SM_W / 2 ? H_USER : -1;
    }
    if (s_field.len) {
        int32_t i = (ry - Y_LIST) / ROW_H;
        return ry >= Y_LIST && i < s_nres && rx >= PADX - 8 && rx < SM_W - PADX + 8 ? H_RES(i) : -1;
    }
    if (ry >= Y_HEAD - 8 && ry < Y_HEAD + 22) return rx >= SM_W - PADX - toggle_w() && rx < SM_W - PADX ? H_TOGGLE : -1;
    if (s_view == V_ALL) {
        int32_t y = ry - Y_LIST + s_scroll;
        if (ry < Y_LIST || ry >= Y_LIST + list_h()) return -1;
        for (int i = 0; i < s_nall; i++) {
            int32_t t = all_y(i);
            if (y >= t && y < t + ROW_H) return H_ALL(i);
        }
        return -1;
    }
    if (ry >= Y_GRID && ry < Y_GRID + ROWS * CELL_H) {
        int32_t col = (rx - PADX) / CELL_W, i = ((ry - Y_GRID) / CELL_H + s_scroll) * COLS + col;
        return rx >= PADX && col < COLS && i < sh_start_pins.n ? H_PIN(i) : -1;
    }
    int32_t yr = y_recent() + 30;
    if (ry >= yr) {
        int32_t i = (ry - yr) / REC_H * 2 + (rx >= SM_W / 2);
        char p[260];
        if (i < APP_RECENT_MAX && yr + (i / 2 + 1) * REC_H <= y_bottom() + 6 && app_recent_get(i, p, sizeof p, NULL))
            return H_REC(i);
    }
    return -1;
}

static int item_at(int hit, struct sh_item *it)
{
    char p[260];
    if (hit >= 0x500 && hit < 0x500 + s_nall) *it = s_all[hit - 0x500];
    else if (hit >= 0x300 && hit < 0x300 + s_nres) *it = s_res[hit - 0x300];
    else if (hit >= 0x200 && hit < 0x200 + APP_RECENT_MAX) {
        if (!app_recent_get(hit - 0x200, p, sizeof p, NULL)) return 0;
        sh_item_path(it, SI_FILE, p);
    } else if (hit >= 0x100 && hit < 0x100 + sh_start_pins.n) *it = sh_start_pins.it[hit - 0x100];
    else return 0;
    return 1;
}

/* ---------------------------------------------------------------- drawing */

/* A grid label: one centred line, or two when it does not fit (cut at a space). */
static void draw_label(app_canvas_t *c, int32_t cx, int32_t y, const char *label)
{
    int max = CELL_W - 6, cut = 0;
    char a[64];
    if (app_text_w(label, 13, 0) <= max) { sh_text_center(c, cx, y, label, 13, 0, AW_TEXT); return; }
    strlcpy(a, label, sizeof a);
    for (int i = 0; a[i]; i++) {
        if (a[i] != ' ') continue;
        a[i] = 0;
        if (app_text_w(a, 13, 0) <= max) cut = i;
        a[i] = ' ';
    }
    if (!cut) { app_text_fit(c, cx - max / 2, y, max, label, 13, 0, AW_TEXT); return; }
    a[cut] = 0;
    sh_text_center(c, cx, y, a, 13, 0, AW_TEXT);
    const char *rest = a + cut + 1;
    if (app_text_w(rest, 13, 0) > max) app_text_fit(c, cx - max / 2, y + 16, max, rest, 13, 0, AW_TEXT);
    else sh_text_center(c, cx, y + 16, rest, 13, 0, AW_TEXT);
}

static void back(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, int hit, int sel)
{
    if (sel) app_round(c, x, y, w, h, 6, AW_SEL);
    else if (s_hover == hit) app_round(c, x, y, w, h, 6, AW_HOVER);
}

static const char *what(const struct sh_item *it)
{
    switch (it->kind) {
    case SI_APP: return it->id < PA_NAPPS ? "Application" : "Dossier";
    case SI_PKG: return "Application install\xc3\xa9" "e";
    case SI_PAGE: return "Param\xc3\xa8tres";
    case SI_WEB: return "Web";
    default: return it->path;
    }
}

static void draw_results(app_canvas_t *c)
{
    app_text(c, PADX + 4, Y_HEAD, s_nres > 1 ? "Meilleurs r\xc3\xa9sultats" : "Rien sur ce PC", 14, AF_BOLD, AW_TEXT);
    for (int i = 0; i < s_nres; i++) {
        int32_t y = Y_LIST + i * ROW_H;
        back(c, PADX - 6, y, INNER + 12, ROW_H - 2, H_RES(i), i == s_sel);
        app_icon_farfa(c, sh_item_icon(&s_res[i]), 24, PADX + 4, y + 9);
        app_text_fit(c, PADX + 42, y + 4, INNER - 60, s_res[i].name, 14, 0, AW_TEXT);
        app_text_fit(c, PADX + 42, y + 23, INNER - 60, what(&s_res[i]), 12, 0, AW_TEXT3);
    }
}

static void draw_all(app_canvas_t *c)
{
    app_canvas_t l;
    if (app_canvas_sub(c, PADX - 6, Y_LIST, INNER + 12, (uint32_t)list_h(), &l)) return;
    for (int i = 0; i < s_nall; i++) {
        int32_t y = all_y(i) - s_scroll;
        if (y > list_h() || y + ROW_H < 0) continue;
        if (!i || letter_of(i) != letter_of(i - 1)) {
            char h[2] = { (char)letter_of(i), 0 };
            app_text(&l, 18, y - HEAD_H + 7, h, 13, AF_BOLD, AW_ACCENT);
        }
        back(&l, 0, y, INNER - 4, ROW_H - 2, H_ALL(i), i == s_sel);
        app_icon_farfa(&l, sh_item_icon(&s_all[i]), 24, 12, y + 9);
        app_text_fit(&l, 50, y + 12, INNER - 80, s_all[i].name, 14, 0, AW_TEXT);
    }
    int32_t m = list_max();
    if (m > 0) {
        int32_t h = list_h(), th = h * h / (h + m);
        app_round(&l, INNER + 6, (h - th) * s_scroll / m, 4, th, 2, 0x60FFFFFFu);
    }
}

static void draw_pins(app_canvas_t *c)
{
    for (int i = s_scroll * COLS; i < sh_start_pins.n && i < (s_scroll + ROWS) * COLS; i++) {
        int32_t cx = PADX + (i % COLS) * CELL_W, cy = Y_GRID + (i / COLS - s_scroll) * CELL_H;
        back(c, cx + 2, cy, CELL_W - 4, CELL_H - 4, H_PIN(i), i == s_sel);
        app_icon_farfa(c, sh_item_icon(&sh_start_pins.it[i]), 40, cx + (CELL_W - 40) / 2, cy + 7);
        draw_label(c, cx + CELL_W / 2, cy + 50, sh_start_pins.it[i].name);
    }
    if (!sh_start_pins.n)
        app_text(c, PADX + 4, Y_GRID + 8, "Clic droit sur une application, puis \xc2\xab \xc3\x89pingler \xc2\xbb.",
                 13, 0, AW_TEXT3);
    for (int r = 0, m = grid_max(); m && r <= m; r++)               /* one dot per position */
        app_round(c, SM_W - 16, Y_GRID + ROWS * CELL_H / 2 - m * 6 + r * 12, 6, 6, 3,
                  r == s_scroll ? AW_ACCENT : 0x50FFFFFFu);

    int32_t yr = y_recent();
    app_text(c, PADX + 4, yr, "Recommand\xc3\xa9s", 14, AF_BOLD, AW_TEXT);
    char p[260], a[32];
    uint64_t when;
    int n = 0;
    for (; n < APP_RECENT_MAX && app_recent_get(n, p, sizeof p, &when); n++) {
        int32_t w = INNER / 2, rx = PADX + (n % 2) * w, ry = yr + 30 + n / 2 * REC_H;
        if (ry + REC_H > y_bottom() + 6) break;
        static struct sh_item it;
        sh_item_path(&it, SI_FILE, p);
        back(c, rx - 6, ry, w - 4, REC_H - 4, H_REC(n), 0);
        app_icon_farfa(c, sh_item_icon(&it), 24, rx + 4, ry + 10);
        app_text_fit(c, rx + 40, ry + 4, w - 60, it.name, 14, 0, AW_TEXT);
        sh_ago(when, a, sizeof a);
        app_text(c, rx + 40, ry + 24, a, 12, 0, AW_TEXT3);
    }
    if (!n)
        app_text(c, PADX + 4, yr + 32, "Les fichiers que vous ouvrez appara\xc3\xaetront ici.", 13, 0, AW_TEXT3);
}

static void draw_bottom(app_canvas_t *c)
{
    int32_t yb = y_bottom(), mid = yb + 32;
    app_fill(c, 0, yb, SM_W, sm_h() - yb, 0x40000000u);
    app_fill(c, 0, yb, SM_W, 1, AW_BORDER);
    /* the account (Paramètres > Comptes): its colour, its initial, its name */
    char uname[48], ini[5] = { 0 };
    if (!farfa_get_str("UserName", uname, sizeof uname) || !uname[0]) strlcpy(uname, "Utilisateur", sizeof uname);
    uint32_t n = ((uint8_t)uname[0] & 0xE0) == 0xC0 ? 2 : ((uint8_t)uname[0] & 0xF0) == 0xE0 ? 3 : 1;
    memcpy(ini, uname, n);
    if (n == 1 && ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
    int32_t nw = app_text_w(uname, 14, 0);
    if (nw > SM_W / 2 - PADX - 60) nw = SM_W / 2 - PADX - 60;
    if (s_hover == H_USER) app_round(c, PADX - 8, yb + 10, nw + 64, 44, 6, AW_HOVER);
    app_round(c, PADX, yb + 16, 32, 32, 16, farfa_get_dword("UserColor", AW_ACCENT) | 0xFF000000u);
    sh_text_center(c, PADX + 16, mid - app_text_h(16, AF_BOLD) / 2, ini, 16, AF_BOLD, 0xFF102030u);
    app_text_fit(c, PADX + 44, mid - app_text_h(14, 0) / 2, SM_W / 2 - PADX - 50, uname, 14, 0, AW_TEXT);

    static const struct { int hit; int icon; const char *tip; } b[] = {
        { H_POWER, -1, "Marche/Arr\xc3\xaat" }, { H_SETTINGS, FI_SETTINGS, "Param\xc3\xa8tres" },
        { H_DL, FI_F_DL, "T\xc3\xa9l\xc3\xa9" "chargements" }, { H_DOCS, FI_F_DOCS, "Documents" },
    };
    for (int i = 0; i < 4; i++) {
        int32_t cx = SM_W - PADX - 22 - i * 44;
        if (s_hover == b[i].hit) app_round(c, cx - 20, yb + 12, 40, 40, 6, AW_HOVER);
        if (b[i].icon < 0) sh_glyph(c, ICON_POWER, 18, cx, mid, AW_TEXT);
        else app_icon_farfa(c, b[i].icon, 24, cx - 12, mid - 12);
        if (s_hover == b[i].hit && !sh_menu_is_open()) sh_tooltip(c, cx, yb + 8, b[i].tip);
    }
}

void sm_draw(void)
{
    app_canvas_t c;
    if (!s_open) { desktop_release_glass(GLASS_START); return; }
    if (sh_panel_begin(GLASS_START, sm_x(), sm_y(), SM_W, sm_h(), &c)) return;
    app_field_paint(&c, &s_field, PADX, Y_FIELD, INNER, 38,
                    "Rechercher des applications, des r\xc3\xa9glages et des documents");
    if (s_field.len) {
        draw_results(&c);
    } else {
        int32_t w = toggle_w(), x = SM_W - PADX - w;
        app_text(&c, PADX + 4, Y_HEAD, s_view == V_ALL ? "Toutes les applications" : "\xc3\x89pingl\xc3\xa9" "es", 14,
                 AF_BOLD, AW_TEXT);
        app_round(&c, x, Y_HEAD - 6, w, 28, 5, s_hover == H_TOGGLE ? 0x30FFFFFFu : 0x18FFFFFFu);
        app_text(&c, x + (s_view == V_ALL ? 28 : 12), Y_HEAD, toggle_label(), 13, 0, AW_TEXT);
        sh_glyph(&c, s_view == V_ALL ? ICON_CHEVRON_LEFT : ICON_CHEVRON_RIGHT, 14,
                 s_view == V_ALL ? x + 14 : x + w - 14, Y_HEAD + 8, AW_TEXT);
        if (s_view == V_ALL) draw_all(&c);
        else draw_pins(&c);
    }
    draw_bottom(&c);
    sh_panel_end();
}

/* ------------------------------------------------------------------ input */

static void toggle_view(void)
{
    s_view = s_view == V_ALL ? V_PINS : V_ALL;
    s_scroll = 0;
    s_sel = -1;
    if (s_view == V_ALL) load_all();
    wm_mark_dirty();
}

static void activate(int hit)
{
    static struct sh_item it;
    if (item_at(hit, &it)) { sm_close(); sh_item_launch(&it); return; }
    switch (hit) {
    case H_TOGGLE: toggle_view(); break;
    case H_USER: sm_close(); settings_open(SETP_ACCOUNT); break;
    case H_SETTINGS: sm_close(); settings_open(-1); break;
    case H_DOCS: sm_close(); explorer_open(sh_apps[PA_DOCS].path); break;
    case H_DL: sm_close(); explorer_open(sh_apps[PA_DL].path); break;
    case H_POWER: sh_power_menu(sm_x() + SM_W - PADX - 160, sm_y() + y_bottom() - 100); break;
    default: break;
    }
}

void sm_click(int32_t mx, int32_t my, int right)
{
    int32_t rx = mx - sm_x(), ry = my - sm_y();
    int h = sm_hit(rx, ry);
    static struct sh_item it;
    if (right) {
        if (item_at(h, &it)) sh_item_menu(mx, my, &it, h >= 0x200 && h < 0x300);
        return;
    }
    if (h == H_FIELD) { app_field_click(&s_field, rx - PADX); wm_mark_dirty(); }
    else if (h >= 0) activate(h);
}

void sm_hover(int32_t mx, int32_t my, cursor_shape_t *shape)
{
    int h = sm_inside(mx, my) ? sm_hit(mx - sm_x(), my - sm_y()) : -1;
    if (h != s_hover) { s_hover = h; wm_mark_dirty(); }
    if (h >= 0 && h != H_FIELD) *shape = CURSOR_HAND;
}

void sm_wheel(int32_t notches)
{
    int32_t max = s_view == V_ALL ? list_max() : grid_max();
    if (s_field.len) return;
    s_scroll += notches * (s_view == V_ALL ? ROW_H * 2 : 1);
    if (s_scroll > max) s_scroll = max;
    if (s_scroll < 0) s_scroll = 0;
    wm_mark_dirty();
}

/* Keep the chosen item in sight. */
static void show_sel(void)
{
    if (s_field.len || s_sel < 0) return;
    if (s_view == V_ALL) {
        int32_t y = all_y(s_sel);
        if (y - HEAD_H < s_scroll) s_scroll = y - HEAD_H;
        if (y + ROW_H > s_scroll + list_h()) s_scroll = y + ROW_H - list_h();
    } else {
        int r = s_sel / COLS;
        if (r < s_scroll) s_scroll = r;
        if (r >= s_scroll + ROWS) s_scroll = r - ROWS + 1;
    }
}

void sm_key(const appkey_t *k)
{
    int grid = !s_field.len && s_view == V_PINS;
    int n = s_field.len ? s_nres : s_view == V_ALL ? s_nall : sh_start_pins.n;
    int step = 0;
    if (k->code == AK_ESC) {
        if (s_field.len) { app_field_set(&s_field, ""); run_search(); }
        else sm_close();
        return;
    }
    if (k->code == AK_TAB && !s_field.len) { toggle_view(); return; }
    if (k->code == AK_DOWN) step = grid ? COLS : 1;
    if (k->code == AK_UP) step = grid ? -COLS : -1;
    if (grid && k->code == AK_RIGHT) step = 1;
    if (grid && k->code == AK_LEFT) step = -1;
    if (step) {
        if (s_sel < 0) s_sel = n ? 0 : -1;
        else if (s_sel + step >= 0 && s_sel + step < n) s_sel += step;
        show_sel();
        return;
    }
    s_field.focused = 1;
    int r = app_field_key(&s_field, k);
    if (r == 2) {
        if (s_sel >= 0 && s_sel < n)
            activate(s_field.len ? H_RES(s_sel) : s_view == V_ALL ? H_ALL(s_sel) : H_PIN(s_sel));
        return;
    }
    if (r) run_search();
}
