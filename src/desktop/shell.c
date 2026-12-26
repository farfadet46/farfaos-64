/* ============================================================================
 * shell.c -- FarfaOS 64 taskbar, tray and the input of the whole shell
 *
 *   Taskbar, centred: Start button, search pill, pinned applications with a
 *   bar under the running ones, then one button per other window. A right
 *   click on a button offers what can be done with it (pin, close...).
 *
 *   Tray, on the right: USB sticks (when there is one), the keyboard layout,
 *   the network and the sound (quick settings), the clock and the bell
 *   (notification centre), and a strip that shows the desktop.
 *
 *   Keyboard: Win opens / closes the Start menu; Win+A quick settings, Win+N
 *   notifications, Win+D desktop, Win+E Explorateur, Win+I Paramètres,
 *   Win+L lock; the sound keys of the keyboard.
 *
 * The Start menu is in startmenu.c, what opens from the tray in flyouts.c.
 * ============================================================================ */

#include "shell_int.h"
#include "desktop/assoc.h"
#include "desktop/gallery.h"
#include "desktop/journal.h"
#include "desktop/lock_screen.h"
#include "desktop/lua_host.h"
#include "desktop/notify.h"
#include "desktop/remote_app.h"
#include "desktop/terminal.h"
#include "desktop/farfa_abi.h"
#include "kernel/acpi.h"
#include "kernel/audio.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/rtc.h"
#include "kernel/drivers/usb_core.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/net/net.h"
#include "kernel/time.h"
#include "kernel/time/wall_clock.h"
#include <kernel/os_logo.h>

extern struct wm_window windows[];

/* ---------------------------------------------------------------- the apps */

#define HOME "C:\\Users\\Default\\"

const struct sh_app sh_apps[PA_COUNT] = {
    [PA_EXPLORER]    = { "explorateur",  "Explorateur",               FI_FILES,    NULL },
    [PA_BROWSER]     = { "navigateur",   "Navigateur",                FI_WEB,      NULL },
    [PA_CHROMIUM]    = { "chromium",     "Chromium",                  FI_WEB2,     NULL },
    [PA_TERMINAL]    = { "terminal",     "Invite de commandes",       FI_TERMINAL, NULL },
    [PA_SETTINGS]    = { "parametres",   "Param\xc3\xa8tres",         FI_SETTINGS, NULL },
    [PA_NOTEPAD]     = { "blocnotes",    "Bloc-notes",                FI_DOC,      NULL },
    [PA_IMAGEVIEWER] = { "visionneuse",  "Visionneuse d'images",      FI_IMAGE,    NULL },
    [PA_PLAYER]      = { "lecteur",      "Lecteur",                   FI_AUDIO,    NULL },
    [PA_TASKMGR]     = { "taches",       "Gestionnaire des t\xc3\xa2" "ches", FI_TASKMGR, NULL },
    [PA_ATELIER]     = { "atelier",      "Atelier Lua",               FI_LUA,      NULL },
    [PA_MYAPPS]      = { "mesapps",      "Mes applications",          FI_LUAAPP,   NULL },
    [PA_GALLERY]     = { "galerie",      "Galerie de contr\xc3\xb4les", FI_APPS,   NULL },
    [PA_JOURNAL]     = { "journal",      "Journal du syst\xc3\xa8me", FI_INFO,     NULL },
    [PA_THISPC]      = { "cepc",         "Ce PC",                     FI_DRIVE,    "" },
    [PA_DOCS]        = { "documents",    "Documents",                 FI_F_DOCS,   HOME "Documents" },
    [PA_DL]          = { "telecharg",    "T\xc3\xa9l\xc3\xa9" "chargements", FI_F_DL, HOME "Downloads" },
    [PA_PICS]        = { "images",       "Images",                    FI_F_PICS,   HOME "Pictures" },
    [PA_MUSIC]       = { "musique",      "Musique",                   FI_F_MUSIC,  HOME "Music" },
    [PA_VIDEOS]      = { "videos",       "Vid\xc3\xa9os",             FI_F_VIDEOS, HOME "Videos" },
    [PA_3D]          = { "modeles3d",    "Mod\xc3\xa8les 3D",         FI_F_3D,     HOME "3D Objects" },
    [PA_TRASH]       = { "corbeille",    "Corbeille",                 FI_TRASH,    "C:\\Recycle" },
};

static void launch(int pa)
{
    switch (pa) {
    case PA_EXPLORER: explorer_open(NULL); break;
    case PA_BROWSER: browser_open(NULL); break;
    case PA_CHROMIUM: chromium_open(NULL); break;
    case PA_TERMINAL:
        if (terminal_launch_from_desktop() != 0) klog(LOG_WARN, "shell", "terminal launch failed");
        break;
    case PA_SETTINGS: settings_open(-1); break;
    case PA_NOTEPAD: notepad_open(NULL); break;
    case PA_IMAGEVIEWER: imageview_open(NULL); break;
    case PA_PLAYER: player_open(NULL); break;
    case PA_TASKMGR: taskmgr_open(); break;
    case PA_ATELIER: atelier_open(NULL); break;
    case PA_MYAPPS: mesapps_open(); break;
    case PA_GALLERY: gallery_open(); break;
    case PA_JOURNAL: journal_open(NULL); break;
    default: if (pa >= 0 && pa < PA_COUNT) explorer_open(sh_apps[pa].path); break;
    }
}

/* the application a window belongs to, or -1 */
static int window_app(int h)
{
    static const struct { uint8_t kind, pa; } map[] = {
        { APPK_EXPLORER, PA_EXPLORER }, { APPK_BROWSER, PA_BROWSER }, { APPK_SETTINGS, PA_SETTINGS },
        { APPK_TASKMGR, PA_TASKMGR }, { APPK_NOTEPAD, PA_NOTEPAD }, { APPK_IMAGEVIEW, PA_IMAGEVIEWER },
        { APPK_ATELIER, PA_ATELIER }, { APPK_MYAPPS, PA_MYAPPS }, { APPK_CHROMIUM, PA_CHROMIUM },
    };
    int k = appwin_kind(h);
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) if (map[i].kind == k) return map[i].pa;
    if (terminal_is_open() && terminal_get_handle() == h) return PA_TERMINAL;
    if (!strncmp(windows[h].title, "Galerie", 7)) return PA_GALLERY;
    uint32_t l = (uint32_t)strlen(windows[h].title);
    if (l >= 7 && !strcmp(windows[h].title + l - 7, "Lecteur")) return PA_PLAYER;
    if (!strncmp(windows[h].title, "Journal", 7)) return PA_JOURNAL;
    return -1;
}

/* ---- items ---- */

void sh_item_app(struct sh_item *it, int pa)
{
    memset(it, 0, sizeof *it);
    it->kind = SI_APP;
    it->id = (int16_t)pa;
    strlcpy(it->name, sh_apps[pa].label, sizeof it->name);
}

void sh_item_path(struct sh_item *it, int kind, const char *path)
{
    const char *b = path;
    memset(it, 0, sizeof *it);
    it->kind = (uint8_t)kind;
    strlcpy(it->path, path, sizeof it->path);
    for (const char *q = path; *q; q++) if (*q == '\\' && q[1]) b = q + 1;
    strlcpy(it->name, b, sizeof it->name);
}

static int file_icon(const char *name)
{
    static const struct { const char *ext; int icon; } map[] = {
        { "png", FI_IMAGE }, { "jpg", FI_IMAGE }, { "jpeg", FI_IMAGE }, { "bmp", FI_IMAGE }, { "gif", FI_IMAGE },
        { "webp", FI_IMAGE }, { "mp3", FI_AUDIO }, { "wav", FI_AUDIO }, { "ogg", FI_AUDIO }, { "mp4", FI_VIDEO },
        { "avi", FI_VIDEO }, { "mkv", FI_VIDEO }, { "pdf", FI_PDF }, { "lua", FI_LUA }, { "fapp", FI_LUAAPP },
        { "htm", FI_WEB }, { "html", FI_WEB }, { "exe", FI_APPS },
    };
    const char *e = "";
    for (; *name; name++) if (*name == '.') e = name + 1;
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) {
        const char *a = map[i].ext, *b = e;
        while (*a && *a == (*b | 0x20)) { a++; b++; }
        if (!*a && !*b) return map[i].icon;
    }
    return FI_DOC;
}

int sh_item_icon(const struct sh_item *it)
{
    switch (it->kind) {
    case SI_APP: return sh_apps[it->id].icon;
    case SI_PKG: return FI_LUAAPP;
    case SI_DIR: return FI_FOLDER;
    case SI_PAGE: return FI_SETTINGS;
    case SI_WEB: return FI_WEB;
    default: return file_icon(it->path);
    }
}

int sh_item_same(const struct sh_item *a, const struct sh_item *b)
{
    if (a->kind != b->kind) return 0;
    return a->kind == SI_APP || a->kind == SI_PAGE ? a->id == b->id : !strcmp(a->path, b->path);
}

/* The folder holding a path. */
static void open_folder_of(const char *path)
{
    char d[260];
    uint32_t cut = 0;
    strlcpy(d, path, sizeof d);
    for (uint32_t i = 0; d[i]; i++) if (d[i] == '\\') cut = i;
    d[cut > 2 ? cut : 3] = 0;
    explorer_open(d);
}

/* Open a file or folder with its application. */
void shell_open_path(const char *path, int dir)
{
    if (dir) { explorer_open(path); return; }
    /* Paramètres > Applications > Applications par défaut (assoc.h) */
    int app = assoc_get(assoc_type_of(path));
    if (app != ASSOC_NONE && app != ASSOC_EXPLORATEUR) {
        if (app != ASSOC_TERMINAL && app != ASSOC_MESAPPS) app_recent_add(path);
        if (assoc_open_with(path, app) == 0) return;
    }
    open_folder_of(path);                          /* no app for it yet: show where it is */
}

static void web_search(const char *q)
{
    struct vfs_stat st;
    char u[900];
    int chromium = vfs_stat("C:\\Linux\\chromium\\installe", &st) == 0;
    uint32_t n = (uint32_t)snprintf(u, sizeof u, "%s", chromium ? "https://www.google.com/search?q="
                                                                : "http://frogfind.com/?q=");
    for (; *q && n + 4 < sizeof u; q++) {
        uint8_t b = (uint8_t)*q;
        if ((b >= '0' && b <= '9') || ((b | 32) >= 'a' && (b | 32) <= 'z')) u[n++] = (char)b;
        else n += (uint32_t)snprintf(u + n, 4, "%%%02X", b);
    }
    u[n] = 0;
    if (chromium) chromium_open(u);
    else browser_open(u);
}

void sh_item_launch(const struct sh_item *it)
{
    char p[300];
    switch (it->kind) {
    case SI_APP: launch(it->id); break;
    case SI_PKG:
        snprintf(p, sizeof p, "run:%s", it->path);
        (void)farfa_app_launch(FAPP_LUA, p);
        break;
    case SI_FILE: shell_open_path(it->path, 0); break;
    case SI_DIR: explorer_open(it->path); break;
    case SI_PAGE: settings_open(it->id); break;
    case SI_WEB: web_search(it->path); break;
    default: break;
    }
}

/* ---- pins ---- */

static const uint8_t start_stock[] = {
    PA_EXPLORER, PA_BROWSER, PA_CHROMIUM, PA_TERMINAL, PA_SETTINGS, PA_NOTEPAD,
    PA_IMAGEVIEWER, PA_PLAYER, PA_TASKMGR, PA_ATELIER, PA_MYAPPS, PA_THISPC,
    PA_DOCS, PA_DL, PA_PICS, PA_MUSIC, PA_VIDEOS, PA_TRASH,
};
static const uint8_t task_stock[] = { PA_EXPLORER, PA_BROWSER, PA_TERMINAL, PA_SETTINGS };
#define TB_NPINS 10
static struct sh_item start_items[PINS_MAX], task_items[TB_NPINS];
struct sh_pins sh_start_pins = { "StartPin", start_stock, sizeof start_stock, PINS_MAX, -1, start_items };
struct sh_pins sh_task_pins  = { "TaskPin", task_stock, sizeof task_stock, TB_NPINS, -1, task_items };

/* A pin is kept as "a:explorateur", "p:<package>", "f:<file>" or "d:<folder>". */
static void pins_save(struct sh_pins *p)
{
    char key[24], v[270];
    for (int i = 0; i < p->n; i++) {
        const struct sh_item *it = &p->it[i];
        snprintf(key, sizeof key, "%s%u", p->name, (uint32_t)i);
        snprintf(v, sizeof v, "%s%s", it->kind == SI_APP ? "a:" : it->kind == SI_PKG ? "p:" :
                 it->kind == SI_DIR ? "d:" : "f:", it->kind == SI_APP ? sh_apps[it->id].key : it->path);
        farfa_set_str(key, v);
    }
    snprintf(key, sizeof key, "%ss", p->name);
    farfa_set_dword(key, (uint32_t)p->n + 1);      /* 0: never changed */
}

void sh_pins_load(struct sh_pins *p)
{
    char key[24], v[200];
    if (p->n >= 0) return;
    snprintf(key, sizeof key, "%ss", p->name);
    uint32_t n = farfa_get_dword(key, 0);
    p->n = 0;
    if (!n) {
        for (int i = 0; i < p->nstock; i++) sh_item_app(&p->it[p->n++], p->stock[i]);
        return;
    }
    for (uint32_t i = 0; i + 1 < n && p->n < p->max; i++) {
        struct sh_item *it = &p->it[p->n];
        snprintf(key, sizeof key, "%s%u", p->name, i);
        if (!farfa_get_str(key, v, sizeof v) || !v[0] || v[1] != ':') continue;
        if (v[0] == 'a') {
            for (int k = 0; k < PA_COUNT; k++)
                if (!strcmp(sh_apps[k].key, v + 2)) { sh_item_app(it, k); p->n++; break; }
        } else {
            sh_item_path(it, v[0] == 'p' ? SI_PKG : v[0] == 'd' ? SI_DIR : SI_FILE, v + 2);
            if (v[0] == 'p') sh_pkg_name(it);
            p->n++;
        }
    }
}

int sh_pins_find(struct sh_pins *p, const struct sh_item *it)
{
    sh_pins_load(p);
    for (int i = 0; i < p->n; i++) if (sh_item_same(&p->it[i], it)) return i;
    return -1;
}

void sh_pins_toggle(struct sh_pins *p, const struct sh_item *it)
{
    int i = sh_pins_find(p, it);
    if (i >= 0) {
        for (; i + 1 < p->n; i++) p->it[i] = p->it[i + 1];
        p->n--;
    } else if (p->n < p->max && strlen(it->path) < 190) {
        p->it[p->n++] = *it;
    }
    pins_save(p);
}

void sh_pins_front(struct sh_pins *p, int i)
{
    if (i <= 0 || i >= p->n) return;
    static struct sh_item t;
    t = p->it[i];
    for (; i > 0; i--) p->it[i] = p->it[i - 1];
    p->it[0] = t;
    pins_save(p);
}

/* ----------------------------------------------------------------- drawing */

app_canvas_t sh_screen(void)
{
    app_canvas_t c;
    gfx_surface_init(&c.s, fb_get_backbuffer(), fb_get_width(), fb_get_height(), fb_get_stride());
    c.w = fb_get_width(); c.h = fb_get_height();
    return c;
}

#define PANEL_R 10
/* Round a panel's corners: put back what was under them, blending the edge. */
static uint32_t corner_save[4][PANEL_R * PANEL_R];
static app_canvas_t pn_scr;
static int32_t pn_x, pn_y, pn_w, pn_h;

static void corners(int restore)
{
    app_canvas_t *c = &pn_scr;
    for (int k = 0; k < 4; k++) {
        int32_t cx = (k & 1) ? pn_x + pn_w - PANEL_R : pn_x, cy = (k & 2) ? pn_y + pn_h - PANEL_R : pn_y;
        for (int yy = 0; yy < PANEL_R; yy++)
            for (int xx = 0; xx < PANEL_R; xx++) {
                int32_t px = cx + xx, py = cy + yy;
                if (px < 0 || py < 0 || (uint32_t)px >= c->w || (uint32_t)py >= c->h) continue;
                uint32_t *pp = &c->s.pixels[(uint32_t)py * c->s.stride + (uint32_t)px];
                uint32_t *sv = &corner_save[k][yy * PANEL_R + xx];
                if (!restore) { *sv = *pp; continue; }
                /* coverage by the rounded rectangle, 4x4 samples, in quarter pixels:
                 * the corner's circle is centred R pixels in from both edges */
                int inside = 0, Q = PANEL_R * 4;
                for (int sy = 0; sy < 4; sy++)
                    for (int sx = 0; sx < 4; sx++) {
                        int u = xx * 4 + sx, v = yy * 4 + sy;
                        if (k & 1) u = Q - 1 - u;
                        if (k & 2) v = Q - 1 - v;
                        int dx = 2 * Q - 2 * u - 1, dy = 2 * Q - 2 * v - 1;   /* doubled units */
                        if (dx * dx + dy * dy <= 4 * Q * Q) inside++;
                    }
                uint32_t a = (uint32_t)inside * 255u / 16u, ia = 255u - a, o = *sv, n = *pp;
                uint32_t r = (((n >> 16) & 255) * a + ((o >> 16) & 255) * ia) / 255;
                uint32_t g = (((n >> 8) & 255) * a + ((o >> 8) & 255) * ia) / 255;
                uint32_t bl = ((n & 255) * a + (o & 255) * ia) / 255;
                *pp = 0xFF000000u | (r << 16) | (g << 8) | bl;
            }
    }
}

int sh_panel_begin(desktop_glass_t glass, int32_t x, int32_t y, int32_t w, int32_t h, app_canvas_t *c)
{
    pn_scr = sh_screen();
    pn_x = x; pn_y = y; pn_w = w; pn_h = h;
    if (app_canvas_sub(&pn_scr, x, y, (uint32_t)w, (uint32_t)h, c)) return -1;
    corners(0);
    desktop_draw_glass(&pn_scr.s, glass, x, y, (uint32_t)w, (uint32_t)h);
    app_fill(c, 0, 0, w, h, 0xB8202024u);
    return 0;
}

void sh_panel_end(void) { corners(1); }

void sh_glyph(app_canvas_t *c, system_icon_t id, uint32_t size, int32_t cx, int32_t cy, uint32_t color)
{
    icon_bitmap_t *b = icon_get_colored(id, size, color);
    if (b) icon_draw(&c->s, b, cx - (int32_t)b->width / 2, cy - (int32_t)b->height / 2);
}

void sh_text_center(app_canvas_t *c, int32_t cx, int32_t y, const char *s, int size, int bold, uint32_t color)
{
    app_text(c, cx - app_text_w(s, size, bold) / 2, y, s, size, bold, color);
}

void sh_tooltip(app_canvas_t *c, int32_t cx, int32_t y, const char *text)
{
    int32_t w = app_text_w(text, 13, 0) + 20, x = cx - w / 2;
    if (x + w > (int32_t)c->w - 4) x = (int32_t)c->w - 4 - w;
    if (x < 4) x = 4;
    app_round(c, x - 1, y - 31, w + 2, 32, 7, 0x40FFFFFFu);
    app_round(c, x, y - 30, w, 30, 6, 0xFF2B2B2Bu);
    app_text(c, x + 10, y - 23, text, 13, 0, AW_TEXT);
}

void sh_ago(uint64_t when, char *out, uint32_t cap)
{
    uint64_t min = (app_now_ms() - when) / 60000;
    if (min == 0) strlcpy(out, "\xc3\x80 l'instant", cap);
    else if (min < 60) snprintf(out, cap, "il y a %u min", (uint32_t)min);
    else if (min < 48 * 60) snprintf(out, cap, "il y a %u h", (uint32_t)(min / 60));
    else snprintf(out, cap, "il y a %u jours", (uint32_t)(min / 1440));
}

int sh_month_days(int year, int month)
{
    static const uint8_t dpm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return dpm[month - 1] + (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
}

/* 0 is Monday (Sakamoto). */
int sh_weekday(int year, int month, int day)
{
    static const uint8_t t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (month < 3) year--;
    return (year + year / 4 - year / 100 + year / 400 + t[month - 1] + day + 6) % 7;
}

void sh_now(struct sh_time *t)
{
    if (wall_clock_ready()) {
        struct datetime d;
        time_to_datetime(time_now_local(), 0, &d);
        t->year = d.year; t->month = d.month; t->day = d.day; t->hour = d.hour; t->minute = d.minute;
    } else {
        struct rtc_time r;
        rtc_read(&r);
        t->year = r.year; t->month = r.month; t->day = r.day; t->hour = r.hour; t->minute = r.minute;
    }
    if (t->month < 1 || t->month > 12) t->month = 1;
    t->weekday = sh_weekday(t->year, t->month, t->day);
}

/* ------------------------------------------------------------- the taskbar */

enum { TBK_START, TBK_SEARCH, TBK_PIN, TBK_WIN };
struct tb_btn { uint8_t kind; int8_t pin; int16_t win; int32_t x; uint32_t w; };
#define TB_MAX (2 + TB_NPINS + WM_MAX_WINDOWS)
#define TB_BTN 44u
#define TB_GAP 4u
#define TB_SEARCH_W 190u

/* the tray, from right to left */
enum { TR_DESKTOP, TR_CLOCK, TR_QUICK, TR_KEYB, TR_USB, TR_COUNT };
struct tray { int32_t x[TR_COUNT], w[TR_COUNT]; };

static int tb_hover = -1;              /* index into the last layout */
static int tr_hover = -1;              /* TR_* */
static uint8_t prev_btn;
static uint32_t s_usb;                 /* a bit per letter that can be ejected */
static app_menu_t s_menu;
static struct sh_item s_menu_item;
static int s_menu_win = -1;            /* the window a menu is about */

static void clock_texts(char *tb, uint32_t tcap, char *db, uint32_t dcap)
{
    struct sh_time t;
    sh_now(&t);
    app_fmt_time(tb, tcap, t.hour, t.minute);     /* Paramètres > Date, heure et région */
    app_fmt_date(db, dcap, t.year, t.month, t.day);
}

static int32_t tray_build(struct tray *t)
{
    char a[16], b[40];
    clock_texts(a, sizeof a, b, sizeof b);
    int32_t tw = app_text_w(a, 13, 0), dw = app_text_w(b, 13, 0), x = (int32_t)fb_get_width();
    t->w[TR_DESKTOP] = 10;
    t->w[TR_CLOCK] = (tw > dw ? tw : dw) + 48;
    t->w[TR_QUICK] = 64;
    t->w[TR_KEYB] = 40;
    t->w[TR_USB] = s_usb ? 34 : 0;
    for (int i = 0; i < TR_COUNT; i++) { x -= t->w[i]; t->x[i] = x; }
    return x;
}

static int tray_hit(int32_t mx, int32_t my)
{
    struct tray t;
    if (my < (int32_t)(fb_get_height() - TASKBAR_HEIGHT) || mx < tray_build(&t)) return -1;
    for (int i = 0; i < TR_COUNT; i++) if (mx >= t.x[i] && mx < t.x[i] + t.w[i]) return i;
    return -1;
}

/* the pin a window's button is, or -1: a button of its own */
static int window_pin(int h)
{
    int pa = window_app(h);
    for (int i = 0; pa >= 0 && i < sh_task_pins.n; i++)
        if (task_items[i].kind == SI_APP && task_items[i].id == pa) return i;
    return -1;
}

static int tb_build(struct tb_btn *b)
{
    struct tray tr;
    uint32_t sw = fb_get_width();
    uint32_t right = sw - (uint32_t)tray_build(&tr) + 8u;
    int n = 0, nwin = 0;
    int show_search = sw >= 1100;
    sh_pins_load(&sh_task_pins);
    if (right < 150) right = 150;
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && window_pin(i) < 0) nwin++;
    uint32_t fixed = TB_BTN + (show_search ? TB_SEARCH_W + TB_GAP : 0) +
                     (uint32_t)sh_task_pins.n * (TB_BTN + TB_GAP);
    uint32_t avail = sw > 2 * right ? sw - 2 * right : sw;
    uint32_t wbtn = TB_BTN;
    if (nwin && fixed + (uint32_t)nwin * (TB_BTN + TB_GAP) > avail) {
        uint32_t room = avail > fixed ? avail - fixed : 0;
        wbtn = room / (uint32_t)nwin;
        wbtn = wbtn > TB_GAP + 24 ? wbtn - TB_GAP : 24;
    }
    uint32_t total = fixed + (uint32_t)nwin * (wbtn + TB_GAP);
    int32_t x = sw > total ? (int32_t)((sw - total) / 2) : 0;
    b[n++] = (struct tb_btn){ TBK_START, -1, -1, x, TB_BTN };
    x += (int32_t)(TB_BTN + TB_GAP);
    if (show_search) {
        b[n++] = (struct tb_btn){ TBK_SEARCH, -1, -1, x, TB_SEARCH_W };
        x += (int32_t)(TB_SEARCH_W + TB_GAP);
    }
    for (int i = 0; i < sh_task_pins.n; i++) {
        b[n++] = (struct tb_btn){ TBK_PIN, (int8_t)i, -1, x, TB_BTN };
        x += (int32_t)(TB_BTN + TB_GAP);
    }
    for (int i = 0; i < WM_MAX_WINDOWS && n < TB_MAX; i++)
        if (windows[i].active && window_pin(i) < 0) {
            b[n++] = (struct tb_btn){ TBK_WIN, -1, (int16_t)i, x, wbtn };
            x += (int32_t)(wbtn + TB_GAP);
        }
    return n;
}

static int tb_hit(const struct tb_btn *b, int n, int32_t mx, int32_t my)
{
    if (my < (int32_t)(fb_get_height() - TASKBAR_HEIGHT)) return -1;
    for (int i = 0; i < n; i++) if (mx >= b[i].x && mx < b[i].x + (int32_t)b[i].w) return i;
    return -1;
}

int desktop_get_taskbar_button_rect(int handle, uint32_t *out_x, uint32_t *out_y,
                                    uint32_t *out_w, uint32_t *out_h)
{
    struct tb_btn b[TB_MAX];
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active) return 0;
    int n = tb_build(b), pin = window_pin(handle);
    uint32_t ty = fb_get_height() - TASKBAR_HEIGHT;
    for (int i = 0; i < n; i++)
        if ((b[i].kind == TBK_WIN && b[i].win == handle) || (b[i].kind == TBK_PIN && pin >= 0 && b[i].pin == pin)) {
            if (out_x) *out_x = (uint32_t)b[i].x;
            if (out_y) *out_y = ty + 4u;
            if (out_w) *out_w = b[i].w;
            if (out_h) *out_h = TASKBAR_HEIGHT - 8u;
            return 1;
        }
    return 0;
}

static void draw_logo(app_canvas_t *c, int32_t x, int32_t y)
{
    for (uint32_t iy = 0; iy < START_ICON_SIZE; iy++)
        for (uint32_t ix = 0; ix < START_ICON_SIZE; ix++) {
            uint32_t p = os_logo_32_pixels[iy * START_ICON_SIZE + ix];
            if (p >> 24) gfx_blend_pixel(&c->s, x + (int32_t)ix, y + (int32_t)iy, p);
        }
}

static void window_counts(int pin, int *count, int *focused)
{
    *count = 0; *focused = 0;
    int f = wm_get_focused_window();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && window_pin(i) == pin) { (*count)++; if (i == f) *focused = 1; }
}

static int window_icon(int h)
{
    int pa = window_app(h);
    if (pa >= 0) return sh_apps[pa].icon;
    if (appwin_kind(h) == APPK_LUAPROG) return FI_LUAAPP;
    const char *t = windows[h].title;
    return t[0] == '\xc3' || t[0] == 'B' ? FI_INFO : FI_APPS;
}

static void draw_tray(app_canvas_t *c, int32_t ty)
{
    struct tray t;
    char a[16], b[40];
    int32_t mid = ty + TASKBAR_HEIGHT / 2;
    tray_build(&t);
    for (int i = TR_CLOCK; i < TR_COUNT; i++) {
        int on = (i == TR_QUICK && fly_which() == FLY_QUICK) || (i == TR_CLOCK && fly_which() == FLY_CENTRE);
        if (t.w[i] && (i == tr_hover || on))
            app_round(c, t.x[i] + 1, ty + 4, t.w[i] - 2, TASKBAR_HEIGHT - 8, 6, on ? 0x30FFFFFFu : AW_HOVER);
    }
    if (tr_hover == TR_DESKTOP) app_fill(c, t.x[TR_DESKTOP] + 4, ty + 14, 1, TASKBAR_HEIGHT - 28, 0x80FFFFFFu);

    /* the clock, then the bell */
    clock_texts(a, sizeof a, b, sizeof b);
    int32_t right = t.x[TR_CLOCK] + t.w[TR_CLOCK] - 36;
    app_text(c, right - app_text_w(a, 13, 0), ty + 7, a, 13, 0, AW_TEXT);
    app_text(c, right - app_text_w(b, 13, 0), ty + 25, b, 13, 0, AW_TEXT2);
    int32_t bx = right + 18;
    int unread = notify_unread();
    sh_glyph(c, notify_quiet() ? ICON_ALERT_SNOOZE : ICON_ALERT, 18, bx, mid, unread ? AW_TEXT : AW_TEXT2);
    if (unread) {
        char n[4];
        snprintf(n, sizeof n, "%u", (uint32_t)(unread > 9 ? 9 : unread));
        app_round(c, bx + 1, mid - 13, 14, 14, 7, AW_ACCENT);
        sh_text_center(c, bx + 8, mid - 12, n, 10, AF_BOLD, 0xFF101820u);
    }

    /* the network and the sound */
    int32_t qx = t.x[TR_QUICK];
    sh_glyph(c, net_cfg.configured ? ICON_GLOBE : ICON_GLOBE_OFF, 18, qx + 20, mid,
             net_cfg.configured ? AW_TEXT : AW_TEXT3);
    sh_glyph(c, fly_volume_icon(), 18, qx + 44, mid, audio_present() ? AW_TEXT : AW_TEXT3);

    sh_text_center(c, t.x[TR_KEYB] + t.w[TR_KEYB] / 2, mid - app_text_h(12, 0) / 2,
                   keyboard_get_layout() == KB_LAYOUT_FR ? "FRA" : "ENG", 12, 0, AW_TEXT);
    if (s_usb) sh_glyph(c, ICON_USB_STICK, 18, t.x[TR_USB] + t.w[TR_USB] / 2, mid, AW_TEXT);
}

static void tray_tip(app_canvas_t *c, int32_t ty)
{
    struct tray t;
    char v[120];
    v[0] = 0;
    tray_build(&t);
    switch (tr_hover) {
    case TR_DESKTOP: strlcpy(v, "Afficher le bureau (Win+D)", sizeof v); break;
    case TR_CLOCK: {
        int n = notify_unread();
        if (n) snprintf(v, sizeof v, "%u nouvelle%s notification%s", (uint32_t)n, n > 1 ? "s" : "", n > 1 ? "s" : "");
        else strlcpy(v, "Notifications et calendrier (Win+N)", sizeof v);
        break;
    }
    case TR_QUICK: {
        const char *net = net_cfg.configured ? "R\xc3\xa9seau connect\xc3\xa9" : "Pas de r\xc3\xa9seau";
        if (!audio_present()) snprintf(v, sizeof v, "%s, pas de sortie audio", net);
        else if (audio_muted()) snprintf(v, sizeof v, "%s, son coup\xc3\xa9", net);
        else snprintf(v, sizeof v, "%s, volume %u %%", net, audio_volume());
        break;
    }
    case TR_KEYB:
        strlcpy(v, keyboard_get_layout() == KB_LAYOUT_FR ? "Clavier fran\xc3\xa7" "ais (AZERTY)"
                                                          : "Clavier am\xc3\xa9ricain (QWERTY)", sizeof v);
        break;
    case TR_USB: strlcpy(v, "Cl\xc3\xa9s USB", sizeof v); break;
    default: return;
    }
    sh_tooltip(c, t.x[tr_hover] + t.w[tr_hover] / 2, ty - 8, v);
}

void desktop_draw_taskbar(void)
{
    uint32_t sw = fb_get_width(), sh = fb_get_height();
    if (sh < TASKBAR_HEIGHT) return;
    int32_t ty = (int32_t)(sh - TASKBAR_HEIGHT);
    app_canvas_t c = sh_screen();
    desktop_draw_glass(&c.s, GLASS_TASKBAR, 0, ty, sw, TASKBAR_HEIGHT);
    app_fill(&c, 0, ty, (int32_t)sw, 1, 0x30FFFFFFu);

    struct tb_btn b[TB_MAX];
    int n = tb_build(b);
    int f = wm_get_focused_window();
    for (int i = 0; i < n; i++) {
        struct tb_btn *t = &b[i];
        int32_t mid = t->x + (int32_t)t->w / 2;
        int active = t->kind == TBK_START && sm_is_open();
        if (i == tb_hover || active)
            app_round(&c, t->x, ty + 4, (int32_t)t->w, TASKBAR_HEIGHT - 8, 6, active ? 0x30FFFFFFu : AW_HOVER);
        int count = 0, foc = 0;
        switch (t->kind) {
        case TBK_START:
            draw_logo(&c, mid - START_ICON_SIZE / 2, ty + (TASKBAR_HEIGHT - START_ICON_SIZE) / 2);
            break;
        case TBK_SEARCH:
            app_round(&c, t->x, ty + 8, (int32_t)t->w, TASKBAR_HEIGHT - 16, 16,
                      i == tb_hover ? 0x30FFFFFFu : 0x1CFFFFFFu);
            sh_glyph(&c, ICON_SEARCH, 16, t->x + 22, ty + TASKBAR_HEIGHT / 2, AW_TEXT2);
            app_text(&c, t->x + 40, ty + 15, "Rechercher", 14, 0, AW_TEXT2);
            break;
        case TBK_PIN:
            window_counts(t->pin, &count, &foc);
            if (foc && i != tb_hover) app_round(&c, t->x, ty + 4, (int32_t)t->w, TASKBAR_HEIGHT - 8, 6, AW_HOVER);
            app_icon_farfa(&c, sh_item_icon(&task_items[t->pin]), 24, mid - 12, ty + 10);
            break;
        default:
            count = 1;
            foc = t->win == f;
            if (foc && i != tb_hover) app_round(&c, t->x, ty + 4, (int32_t)t->w, TASKBAR_HEIGHT - 8, 6, AW_HOVER);
            app_icon_farfa(&c, window_icon(t->win), 24, mid - 12, ty + 10);
            break;
        }
        if (count) {
            int32_t bw = foc ? 16 : count > 1 ? 10 : 6;
            app_round(&c, mid - bw / 2, ty + TASKBAR_HEIGHT - 6, bw, 3, 1, foc ? AW_ACCENT : 0xFF9A9A9Au);
        }
    }
    draw_tray(&c, ty);

    /* the name of what is under the pointer */
    if (sm_is_open() || fly_which() || s_menu.open) return;
    if (tb_hover >= 0 && tb_hover < n) {
        struct tb_btn *t = &b[tb_hover];
        const char *tip = t->kind == TBK_START ? "D\xc3\xa9marrer" :
                          t->kind == TBK_SEARCH ? "Rechercher des applications et des fichiers" :
                          t->kind == TBK_PIN ? task_items[t->pin].name : windows[t->win].title;
        sh_tooltip(&c, t->x + (int32_t)t->w / 2, ty - 8, tip);
    } else {
        tray_tip(&c, ty);
    }
}

/* Everything of the shell over the taskbar, bottom to top. */
void desktop_draw_start_menu(void)
{
    sm_draw();
    fly_draw();
    fly_draw_cards();
    if (s_menu.open) {
        app_canvas_t c = sh_screen();
        app_menu_paint(&c, &s_menu);
    }
}

/* -------------------------------------------------------------- the menus */

void sh_menu_open(int32_t x, int32_t y, const app_menu_item_t *items, int n, const struct sh_item *about)
{
    if (about) s_menu_item = *about;
    else s_menu_item.kind = SI_NONE;
    s_menu_win = -1;
    app_menu_show(&s_menu, x, y, items, n, (int32_t)fb_get_width(), (int32_t)(fb_get_height() - TASKBAR_HEIGHT));
    wm_mark_dirty();
}

int sh_menu_is_open(void) { return s_menu.open; }

static const char *const s_pin_start[2] = { "\xc3\x89pingler au menu D\xc3\xa9marrer",
                                            "D\xc3\xa9tacher du menu D\xc3\xa9marrer" };
static const char *const s_pin_task[2] = { "\xc3\x89pingler \xc3\xa0 la barre des t\xc3\xa2" "ches",
                                           "D\xc3\xa9tacher de la barre des t\xc3\xa2" "ches" };

static int pinnable(const struct sh_item *it) { return it->kind != SI_PAGE && it->kind != SI_WEB; }

static app_menu_item_t mi(const char *label, int id, int icon, int sep)
{
    return (app_menu_item_t){ label, id, 1, (uint8_t)sep, icon, NULL };
}

/* Right click on an application or a file of the Start menu. */
void sh_item_menu(int32_t x, int32_t y, const struct sh_item *it, int recent)
{
    app_menu_item_t m[8];
    int n = 0;
    m[n++] = mi("Ouvrir", SMC_OPEN, APP_ICON(ICON_OPEN), 0);
    if (it->kind == SI_FILE || it->kind == SI_DIR)
        m[n++] = mi("Ouvrir l'emplacement", SMC_FOLDER, APP_ICON(ICON_LIST), 0);
    if (pinnable(it)) {
        int at = sh_pins_find(&sh_start_pins, it), tk = sh_pins_find(&sh_task_pins, it) >= 0;
        m[n++] = mi(s_pin_start[at >= 0], SMC_PIN_START, APP_ICON(at >= 0 ? ICON_PIN_OFF : ICON_PIN), 1);
        if (at > 0) m[n++] = mi("D\xc3\xa9placer au d\xc3\xa9" "but", SMC_FRONT, APP_ICON(ICON_UP), 0);
        m[n++] = mi(s_pin_task[tk], SMC_PIN_TASK, APP_ICON(tk ? ICON_PIN_OFF : ICON_PIN), 0);
    }
    if (recent) m[n++] = mi("Retirer de la liste", SMC_FORGET, APP_ICON(ICON_CLOSE), 1);
    sh_menu_open(x, y, m, n, it);
}

void sh_power_menu(int32_t x, int32_t y)
{
    app_menu_item_t m[3];
    int n = 0;
    if (lock_has_password()) m[n++] = mi("Verrouiller", SMC_LOCK, APP_ICON(ICON_LOCK), 0);
    m[n++] = mi("Red\xc3\xa9marrer", SMC_RESTART, APP_ICON(ICON_REFRESH), 0);
    m[n++] = mi("Arr\xc3\xaater", SMC_OFF, APP_ICON(ICON_POWER), 0);
    sh_menu_open(x, y, m, n, NULL);
}

/* Right click on the taskbar: on a button, on the tray, on the rest. */
static void taskbar_menu(const struct tb_btn *b, int hit, int tray, int32_t mx)
{
    app_menu_item_t m[APP_MENU_MAX];
    int n = 0, win = -1;
    struct sh_item it;
    int32_t y = (int32_t)(fb_get_height() - TASKBAR_HEIGHT);
    it.kind = SI_NONE;
    if (hit >= 0 && b[hit].kind == TBK_PIN) {
        int count, foc;
        it = task_items[b[hit].pin];
        window_counts(b[hit].pin, &count, &foc);
        m[n++] = mi(count ? "Nouvelle fen\xc3\xaatre" : "Ouvrir", SMC_OPEN, APP_ICON(count ? ICON_ADD : ICON_OPEN), 0);
        m[n++] = mi(s_pin_task[1], SMC_PIN_TASK, APP_ICON(ICON_PIN_OFF), 0);
        if (count)
            m[n++] = mi(count > 1 ? "Fermer toutes les fen\xc3\xaatres" : "Fermer la fen\xc3\xaatre", SMC_CLOSE_ALL,
                        APP_ICON(ICON_CLOSE), 1);
    } else if (hit >= 0 && b[hit].kind == TBK_WIN) {
        win = b[hit].win;
        int pa = window_app(win), min = (windows[win].flags & WM_FLAG_MINIMIZED) != 0;
        if (pa >= 0) {
            sh_item_app(&it, pa);
            m[n++] = mi(s_pin_task[0], SMC_PIN_TASK, APP_ICON(ICON_PIN), 0);
        }
        m[n++] = min ? mi("Restaurer", SMC_RESTORE, APP_ICON(ICON_RESTORE), 0)
                     : mi("R\xc3\xa9" "duire", SMC_MINIMIZE, APP_ICON(ICON_MINIMIZE), 0);
        m[n++] = mi("Fermer la fen\xc3\xaatre", SMC_CLOSE, APP_ICON(ICON_CLOSE), 0);
    } else if (tray == TR_CLOCK) {
        m[n++] = mi(notify_quiet() ? "R\xc3\xa9" "activer les notifications" : "Ne pas d\xc3\xa9ranger", SMC_QUIET,
                    APP_ICON(notify_quiet() ? ICON_ALERT : ICON_ALERT_SNOOZE), 0);
        m[n++] = mi("R\xc3\xa9gler la date et l'heure", SMC_SET_TIME, APP_ICON(ICON_CLOCK), 0);
    } else if (tray == TR_QUICK) {
        m[n++] = mi("Param\xc3\xa8tres du son", SMC_SET_SOUND, APP_ICON(ICON_SPEAKER_2), 0);
        m[n++] = mi("Param\xc3\xa8tres du r\xc3\xa9seau", SMC_SET_NET, APP_ICON(ICON_GLOBE), 0);
    } else if (hit >= 0 && b[hit].kind == TBK_START) {
        m[n++] = mi("Explorateur", SMC_EXPLORER, APP_ICON(ICON_OPEN), 0);
        m[n++] = mi("Invite de commandes", SMC_TERMINAL, 0, 0);
        m[n++] = mi("Gestionnaire des t\xc3\xa2" "ches", SMC_TASKMGR, 0, 0);
        m[n++] = mi("Journal du syst\xc3\xa8me", SMC_JOURNAL, 0, 0);
        m[n++] = mi("Param\xc3\xa8tres", SMC_SETTINGS, APP_ICON(ICON_SETTINGS), 0);
        m[n++] = mi("Afficher le bureau", SMC_DESKTOP, APP_ICON(ICON_DESKTOP), 1);
        if (lock_has_password()) m[n++] = mi("Verrouiller", SMC_LOCK, APP_ICON(ICON_LOCK), 0);
        m[n++] = mi("Red\xc3\xa9marrer", SMC_RESTART, APP_ICON(ICON_REFRESH), 1);
        m[n++] = mi("Arr\xc3\xaater", SMC_OFF, APP_ICON(ICON_POWER), 0);
    } else {
        m[n++] = mi("Gestionnaire des t\xc3\xa2" "ches", SMC_TASKMGR, 0, 0);
        m[n++] = mi("Afficher le bureau", SMC_DESKTOP, APP_ICON(ICON_DESKTOP), 0);
        m[n++] = mi("Param\xc3\xa8tres", SMC_SETTINGS, APP_ICON(ICON_SETTINGS), 0);
    }
    sm_close();
    fly_close();
    sh_menu_open(mx - 20, y, m, n, it.kind ? &it : NULL);
    s_menu_win = win;
}

static void usb_menu(int32_t mx)
{
    static char label[8][2][32];
    app_menu_item_t m[APP_MENU_MAX];
    int n = 0;
    for (int i = 0; i < 26 && n + 1 < APP_MENU_MAX; i++) {
        if (!(s_usb >> i & 1)) continue;
        snprintf(label[n / 2][0], sizeof label[0][0], "Ouvrir la cl\xc3\xa9 (%c:)", 'A' + i);
        snprintf(label[n / 2][1], sizeof label[0][1], "\xc3\x89jecter la cl\xc3\xa9 (%c:)", 'A' + i);
        m[n] = mi(label[n / 2][0], SMC_USB_OPEN + i, APP_ICON(ICON_OPEN), n > 0);
        m[n + 1] = mi(label[n / 2][1], SMC_USB_EJECT + i, APP_ICON(ICON_UP), 0);
        n += 2;
    }
    if (n) sh_menu_open(mx - 60, (int32_t)(fb_get_height() - TASKBAR_HEIGHT), m, n, NULL);
}

static void show_window(int h)
{
    wm_raise_window(h);
    wm_focus_window(h);
    wm_mark_dirty();
}

/* Win+D and the strip at the end of the taskbar: every window out of the
 * way, then all back. */
void sh_show_desktop(void)
{
    static uint32_t hidden[WM_MAX_WINDOWS];        /* generation of a window hidden here, 0: not */
    int any = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && !(windows[i].flags & WM_FLAG_MINIMIZED)) any = 1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        if (any) {
            hidden[i] = 0;
            if (!windows[i].active || (windows[i].flags & WM_FLAG_MINIMIZED)) continue;
            hidden[i] = windows[i].generation;
            wm_minimize(i);
        } else if (hidden[i] && windows[i].active && windows[i].generation == hidden[i]) {
            show_window(i);
            hidden[i] = 0;
        }
    }
    wm_mark_dirty();
}

static void menu_command(int id)
{
    static struct sh_item it;
    int win = s_menu_win;
    it = s_menu_item;
    if (id >= SMC_USB_EJECT && id < SMC_USB_EJECT + 26) { usb_eject((char)('A' + id - SMC_USB_EJECT)); return; }
    if (id >= SMC_USB_OPEN && id < SMC_USB_OPEN + 26) {
        char p[4] = { (char)('A' + id - SMC_USB_OPEN), ':', '\\', 0 };
        explorer_open(p);
        return;
    }
    switch (id) {
    case SMC_OPEN: sm_close(); sh_item_launch(&it); break;
    case SMC_PIN_START: sh_pins_toggle(&sh_start_pins, &it); sm_refresh(); break;
    case SMC_PIN_TASK: sh_pins_toggle(&sh_task_pins, &it); break;
    case SMC_FRONT: sh_pins_front(&sh_start_pins, sh_pins_find(&sh_start_pins, &it)); break;
    case SMC_FOLDER: sm_close(); open_folder_of(it.path); break;
    case SMC_FORGET: app_recent_forget(it.path); sm_refresh(); break;
    case SMC_CLOSE_ALL: {
        int pin = sh_pins_find(&sh_task_pins, &it);
        for (int i = 0; i < WM_MAX_WINDOWS; i++)
            if (windows[i].active && pin >= 0 && window_pin(i) == pin) wm_close_window_if_gen(i, windows[i].generation);
        break;
    }
    case SMC_RESTORE: if (win >= 0 && windows[win].active) show_window(win); break;
    case SMC_MINIMIZE: if (win >= 0 && windows[win].active) wm_minimize(win); break;
    case SMC_CLOSE: if (win >= 0 && windows[win].active) wm_close_window_if_gen(win, windows[win].generation); break;
    case SMC_EXPLORER: launch(PA_EXPLORER); break;
    case SMC_TERMINAL: launch(PA_TERMINAL); break;
    case SMC_TASKMGR: launch(PA_TASKMGR); break;
    case SMC_JOURNAL: launch(PA_JOURNAL); break;
    case SMC_SETTINGS: launch(PA_SETTINGS); break;
    case SMC_DESKTOP: sh_show_desktop(); break;
    case SMC_SET_TIME: settings_open(SETP_TIME); break;
    case SMC_SET_SOUND: settings_open(SETP_SOUND); break;
    case SMC_SET_NET: settings_open(SETP_NETWORK); break;
    case SMC_QUIET: notify_set_quiet(!notify_quiet()); break;
    case SMC_LOCK: sm_close(); (void)lock_now(); break;
    case SMC_RESTART: sm_close(); acpi_reboot(); break;
    case SMC_OFF: sm_close(); acpi_shutdown(); break;
    default: break;
    }
}

/* ----------------------------------------------------------------- input */

static void click_taskbar_button(const struct tb_btn *t)
{
    int f = wm_get_focused_window();
    fly_close();
    if (t->kind == TBK_START || t->kind == TBK_SEARCH) {
        if (sm_is_open()) sm_close();
        else sm_open();
        return;
    }
    sm_close();
    if (t->kind == TBK_WIN) {
        int h = t->win;
        if (h == f && !(windows[h].flags & WM_FLAG_MINIMIZED)) { wm_minimize(h); wm_mark_dirty(); }
        else show_window(h);
        return;
    }
    /* pinned: launch, or bring its windows forward (cycling) */
    int list[WM_MAX_WINDOWS], n = 0, at = -1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && window_pin(i) == t->pin) { if (i == f) at = n; list[n++] = i; }
    if (!n) { sh_item_launch(&task_items[t->pin]); return; }
    if (at >= 0 && n == 1 && !(windows[list[0]].flags & WM_FLAG_MINIMIZED)) {
        wm_minimize(list[0]);
        wm_mark_dirty();
        return;
    }
    show_window(list[(at + 1) % n]);
}

static void click_tray(int hit, int32_t mx)
{
    sm_close();
    switch (hit) {
    case TR_CLOCK: fly_open(FLY_CENTRE); return;
    case TR_QUICK: fly_open(FLY_QUICK); return;
    case TR_KEYB: {
        int k = keyboard_get_layout() == KB_LAYOUT_FR ? KB_LAYOUT_US : KB_LAYOUT_FR;
        keyboard_set_layout(k);
        farfa_set_dword("KeyboardLayout", (uint32_t)k);
        break;
    }
    case TR_USB: fly_close(); usb_menu(mx); return;
    case TR_DESKTOP: fly_close(); sh_show_desktop(); return;
    default: break;
    }
    wm_mark_dirty();
}

int shell_handle_click(int32_t mx, int32_t my, uint8_t buttons)
{
    int left = (buttons & 1) && !(prev_btn & 1);
    int right = (buttons & 3) == 2 && !(prev_btn & 3);      /* the right button alone */
    int on_bar = my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT);
    prev_btn = buttons;
    if (fly_drag(mx, my, buttons & 1)) return 1;
    if (s_menu.open) {
        if (!left && !right) return 0;
        int r = app_menu_mouse(&s_menu, mx, my, 1);
        wm_mark_dirty();
        if (r >= 0) menu_command(r);
        return 1;
    }
    if (!left && !right) return 0;
    if (left && fly_card_click(mx, my)) return 1;
    if (on_bar) {
        struct tb_btn b[TB_MAX];
        int n = tb_build(b), hit = tb_hit(b, n, mx, my), tr = hit < 0 ? tray_hit(mx, my) : -1;
        if (right) taskbar_menu(b, hit, tr, mx);
        else if (hit >= 0) click_taskbar_button(&b[hit]);
        else if (tr >= 0) click_tray(tr, mx);
        else { sm_close(); fly_close(); }
        return 1;
    }
    if (sm_is_open() && sm_inside(mx, my)) { sm_click(mx, my, right); return 1; }
    if (fly_which() && fly_inside(mx, my)) { if (left) fly_click(mx, my); return 1; }
    sm_close();                                    /* elsewhere: the click also goes on */
    fly_close();
    return 0;
}

int shell_cursor(int32_t mx, int32_t my, cursor_shape_t *shape)
{
    struct tb_btn b[TB_MAX];
    int n = tb_build(b);
    int menu = s_menu.open;
    int hit = menu ? -1 : tb_hit(b, n, mx, my), tr = menu || hit >= 0 ? -1 : tray_hit(mx, my);
    if (menu) {
        int was = s_menu.hover;
        (void)app_menu_mouse(&s_menu, mx, my, 0);
        if (was != s_menu.hover) wm_mark_dirty();
    }
    if (hit != tb_hover || tr != tr_hover) {
        tb_hover = hit;
        tr_hover = tr;
        wm_mark_dirty();
    }
    *shape = CURSOR_ARROW;
    if (menu) {
        if (s_menu.hover < 0) return 0;
        *shape = CURSOR_HAND;
        return 1;
    }
    if (fly_card_hover(mx, my)) { *shape = CURSOR_HAND; return 1; }
    if (hit >= 0 || tr >= 0) { *shape = CURSOR_HAND; return 1; }
    if (sm_is_open()) sm_hover(mx, my, shape);
    if (fly_which()) fly_hover(mx, my, shape);
    return (sm_is_open() && sm_inside(mx, my)) || (fly_which() && fly_inside(mx, my)) ||
           my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT);
}

int shell_wheel(int32_t mx, int32_t my, int32_t notches)
{
    if (s_menu.open) return 1;
    if (sm_is_open() && sm_inside(mx, my)) { sm_wheel(notches); return 1; }
    if (fly_which() && fly_inside(mx, my)) return fly_wheel(mx, my, notches);
    int tr = tray_hit(mx, my);
    if (tr == TR_QUICK) { fly_volume_step(-5 * notches); return 1; }
    return my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT);
}

/* Win + a letter. */
static int win_combo(char ch)
{
    switch (ch | 0x20) {
    case 'a': sm_close(); fly_open(FLY_QUICK); return 1;
    case 'n': sm_close(); fly_open(FLY_CENTRE); return 1;
    case 'd': sm_close(); fly_close(); sh_show_desktop(); return 1;
    case 'e': sm_close(); launch(PA_EXPLORER); return 1;
    case 'i': sm_close(); launch(PA_SETTINGS); return 1;
    case 'r': sm_close(); launch(PA_TERMINAL); return 1;
    default: return 0;
    }
}

int shell_handle_key(const struct key_event *ev)
{
    int win_key = ev->extended && (ev->scancode == 0x5B || ev->scancode == 0x5C);
    if (ev->extended && (ev->scancode == 0x30 || ev->scancode == 0x2E || ev->scancode == 0x20)) {
        if (ev->pressed) fly_volume_step(ev->scancode == 0x30 ? 5 : ev->scancode == 0x2E ? -5 : 0);
        return 1;                                  /* louder, quieter, mute */
    }
    if (ev->pressed && !ev->extended && (ev->modifiers & MOD_WIN) && ev->ascii && win_combo(ev->ascii)) return 1;
    if (win_key) {
        if (!ev->pressed) return sm_is_open();
        s_menu.open = 0;
        fly_close();
        if (sm_is_open()) sm_close();
        else sm_open();
        return 1;
    }
    if (!s_menu.open && !sm_is_open() && !fly_which()) return 0;
    appkey_t k = appwin_decode_key(ev);
    if (k.code == AK_NONE) return s_menu.open || sm_is_open();
    wm_mark_dirty();
    if (s_menu.open) {
        int r = app_menu_key(&s_menu, &k);
        if (r >= 0) menu_command(r);
        return 1;
    }
    if (sm_is_open()) { sm_key(&k); return 1; }
    return fly_key(&k);
}

int shell_menu_open(void) { return sm_is_open() || fly_which() || s_menu.open; }

/* The compositor, at each turn of its loop. */
void shell_tick(void)
{
    static uint64_t last;
    uint64_t now = app_now_ms();
    if (now - last >= 1000) {
        uint32_t usb = 0;
        last = now;
        notify_watch();
        for (int i = 0; i < 26; i++)
            if (vfs_is_mounted((char)('A' + i)) && usb_can_eject((char)('A' + i))) usb |= 1u << i;
        if (usb != s_usb) { s_usb = usb; wm_mark_dirty(); }
    }
    fly_tick();
}
