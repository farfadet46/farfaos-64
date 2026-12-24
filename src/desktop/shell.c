/* ============================================================================
 * shell.c -- FarfaOS 64 taskbar and Start menu
 *
 * After the Impossible OS design mockup (resources/brand/desktop-preview.png),
 * in FarfaOS colours and icons:
 *
 *   Taskbar, centred: Start button, search pill, pinned apps (Explorateur,
 *   Navigateur, Invite de commandes) with a bar under the running ones,
 *   then one button per other window. Right: network state and the clock.
 *   A tooltip names the button under the pointer.
 *
 *   Start menu: search field (typing anywhere in the menu goes there; it
 *   filters apps and finds files in the user folders), "Épinglées" grid,
 *   "Recommandés" (files opened recently), user and power buttons.
 *   Keyboard: Win opens / closes, Esc closes, Up / Down / Enter in results.
 * ============================================================================ */

#include "desktop/shell.h"
#include "desktop/farfa_settings.h"
#include "desktop/lock_screen.h"
#include "kernel/mm/heap.h"
#include "desktop/desktop.h"
#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/wm.h"
#include "desktop/terminal.h"
#include "desktop/gallery.h"
#include "desktop/lua_host.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/net/net.h"
#include "kernel/fs/vfs.h"
#include "kernel/acpi.h"
#include "kernel/klog.h"
#include "kernel/time/wall_clock.h"
#include "kernel/time/timezone.h"
#include "kernel/drivers/rtc.h"
#include "font_mgr.h"
#include "icon_store.h"
#include "cursor.h"
#include <kernel/os_logo.h>
#include "libc/string.h"

/* ---------------------------------------------------------------- the apps */

enum {
    PA_EXPLORER, PA_BROWSER, PA_TERMINAL, PA_THISPC, PA_DOCS, PA_DL, PA_PICS, PA_MUSIC,
    PA_VIDEOS, PA_3D, PA_TRASH, PA_GALLERY, PA_SETTINGS, PA_TASKMGR, PA_NOTEPAD, PA_IMAGEVIEWER,
    PA_ATELIER, PA_MYAPPS, PA_COUNT
};

static const struct pin {
    const char *label;
    int         icon;              /* FI_* */
    const char *path;              /* Explorer target, if any */
} pins[PA_COUNT] = {
    { "Explorateur",            FI_FILES,    NULL },
    { "Navigateur",             FI_WEB,      NULL },
    { "Invite de commandes",    FI_TERMINAL, NULL },
    { "Ce PC",                  FI_DRIVE,    NULL },
    { "Documents",              FI_F_DOCS,   "C:\\Users\\Default\\Documents" },
    { "T\xc3\xa9l\xc3\xa9" "chargements", FI_F_DL, "C:\\Users\\Default\\Downloads" },
    { "Images",                 FI_F_PICS,   "C:\\Users\\Default\\Pictures" },
    { "Musique",                FI_F_MUSIC,  "C:\\Users\\Default\\Music" },
    { "Vid\xc3\xa9os",          FI_F_VIDEOS, "C:\\Users\\Default\\Videos" },
    { "Mod\xc3\xa8les 3D",      FI_F_3D,     "C:\\Users\\Default\\3D Objects" },
    { "Corbeille",              FI_TRASH,    "C:\\Recycle" },
    { "Galerie de contr\xc3\xb4les", FI_APPS, NULL },
    { "Param\xc3\xa8tres",       FI_SETTINGS, NULL },
    { "Gestionnaire des t\xc3\xa2" "ches", FI_TASKMGR, NULL },
    { "Bloc-notes",          FI_DOC,      NULL },
    { "Visionneuse d'images", FI_IMAGE,   NULL },
    { "Atelier Lua",         FI_LUA,      NULL },
    { "Mes applications",    FI_LUAAPP,   NULL },
};

/* pinned on the taskbar */
static const int tb_pins[] = { PA_EXPLORER, PA_BROWSER, PA_TERMINAL, PA_SETTINGS };
#define TB_NPINS ((int)(sizeof tb_pins / sizeof tb_pins[0]))

static void launch(int pa)
{
    switch (pa) {
    case PA_EXPLORER: explorer_open(NULL); break;
    case PA_BROWSER: browser_open(NULL); break;
    case PA_TERMINAL:
        if (terminal_launch_from_desktop() != 0) klog(LOG_WARN, "shell", "terminal launch failed");
        break;
    case PA_GALLERY: gallery_open(); break;
    case PA_SETTINGS: settings_open(-1); break;
    case PA_TASKMGR: taskmgr_open(); break;
    case PA_NOTEPAD: notepad_open(NULL); break;
    case PA_IMAGEVIEWER: imageview_open(NULL); break;
    case PA_ATELIER: atelier_open(NULL); break;
    case PA_MYAPPS: mesapps_open(); break;
    default: explorer_open(pins[pa].path); break;
    }
}

/* the pin a window belongs to, or -1 */
static int window_pin(int h)
{
    int k = appwin_kind(h);
    if (k == APPK_EXPLORER) return PA_EXPLORER;
    if (k == APPK_BROWSER) return PA_BROWSER;
    if (k == APPK_IMAGEVIEW) return PA_IMAGEVIEWER;
    if (k == APPK_SETTINGS) return PA_SETTINGS;
    if (terminal_is_open() && terminal_get_handle() == h) return PA_TERMINAL;
    return -1;
}

/* ------------------------------------------------------------- the taskbar */

enum { TBK_START, TBK_SEARCH, TBK_PIN, TBK_WIN };
struct tb_btn { uint8_t kind; int8_t pin; int16_t win; int32_t x; uint32_t w; };
#define TB_MAX (2 + TB_NPINS + WM_MAX_WINDOWS)
#define TB_BTN 44u
#define TB_GAP 4u
#define TB_SEARCH_W 190u
#define TB_RIGHT 150u                  /* room kept for the tray and the clock */

static uint8_t menu_open;
static int tb_hover = -1;              /* index into the last layout */
static uint8_t prev_left;

static int tb_build(struct tb_btn *b)
{
    extern struct wm_window windows[];
    uint32_t sw = fb_get_width();
    int n = 0, nwin = 0;
    int show_search = sw >= 1100;
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && window_pin(i) < 0) nwin++;
    uint32_t fixed = TB_BTN + (show_search ? TB_SEARCH_W + TB_GAP : 0) + (uint32_t)TB_NPINS * (TB_BTN + TB_GAP);
    uint32_t avail = sw > 2 * TB_RIGHT ? sw - 2 * TB_RIGHT : sw;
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
        for (int i = 0; i < TB_NPINS; i++) {
            b[n++] = (struct tb_btn){ TBK_PIN, (int8_t)tb_pins[i], -1, x, TB_BTN };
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
    extern struct wm_window windows[];
    struct tb_btn b[TB_MAX];
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active) return 0;
    int n = tb_build(b), pa = window_pin(handle);
    uint32_t ty = fb_get_height() - TASKBAR_HEIGHT;
    for (int i = 0; i < n; i++)
        if ((b[i].kind == TBK_WIN && b[i].win == handle) || (b[i].kind == TBK_PIN && b[i].pin == pa && pa >= 0)) {
            if (out_x) *out_x = (uint32_t)b[i].x;
            if (out_y) *out_y = ty + 4u;
            if (out_w) *out_w = b[i].w;
            if (out_h) *out_h = TASKBAR_HEIGHT - 8u;
            return 1;
        }
    return 0;
}

static app_canvas_t screen(void)
{
    app_canvas_t c;
    gfx_surface_init(&c.s, fb_get_backbuffer(), fb_get_width(), fb_get_height(), fb_get_stride());
    c.w = fb_get_width(); c.h = fb_get_height();
    return c;
}

static void draw_logo(app_canvas_t *c, int32_t x, int32_t y)
{
    for (uint32_t iy = 0; iy < START_ICON_SIZE; iy++)
        for (uint32_t ix = 0; ix < START_ICON_SIZE; ix++) {
            uint32_t p = os_logo_32_pixels[iy * START_ICON_SIZE + ix];
            if (p >> 24) gfx_blend_pixel(&c->s, x + (int32_t)ix, y + (int32_t)iy, p);
        }
}

static void draw_clock(app_canvas_t *c, int32_t right, int32_t ty)
{
    uint32_t hour = 0, minute = 0, year = 1970, month = 1, day = 1;
    if (wall_clock_ready()) {
        FILETIME local = filetime_to_local(KeQuerySystemTime());
        uint64_t t = filetime_to_unix_seconds(local);
        uint32_t secs = (uint32_t)(t % 86400);
        hour = secs / 3600; minute = secs / 60 % 60;
        uint32_t days = (uint32_t)(t / 86400);
        static const uint8_t dpm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
        year = 1970;
        for (;;) {
            uint32_t yd = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 366 : 365;
            if (days < yd) break;
            days -= yd; year++;
        }
        month = 0;
        for (uint32_t m = 0; m < 12; m++) {
            uint32_t dm = dpm[m] + (m == 1 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)));
            if (days < dm) break;
            days -= dm; month++;
        }
        day = days + 1; month++;
    } else {
        struct rtc_time r;
        rtc_read(&r);
        hour = r.hour; minute = r.minute; year = r.year; month = r.month; day = r.day;
    }
    char tb[12], db[32];
    app_fmt_time(tb, sizeof tb, (int)hour, (int)minute);     /* Paramètres > Date, heure et région */
    app_fmt_date(db, sizeof db, (int)year, (int)month, (int)day);
    int tw = app_text_w(tb, 14, 0), dw = app_text_w(db, 13, 0);
    app_text(c, right - tw, ty + 6, tb, 14, 0, AW_TEXT);
    app_text(c, right - dw, ty + 25, db, 13, 0, AW_TEXT2);
}

static void window_counts(int pa, int *count, int *focused)
{
    extern struct wm_window windows[];
    *count = 0; *focused = 0;
    int f = wm_get_focused_window();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && window_pin(i) == pa) { (*count)++; if (i == f) *focused = 1; }
}

void desktop_draw_taskbar(void)
{
    extern struct wm_window windows[];
    uint32_t sw = fb_get_width(), sh = fb_get_height();
    if (sh < TASKBAR_HEIGHT) return;
    int32_t ty = (int32_t)(sh - TASKBAR_HEIGHT);
    app_canvas_t c = screen();
    desktop_draw_glass(&c.s, GLASS_TASKBAR, 0, ty, sw, TASKBAR_HEIGHT);
    app_fill(&c, 0, ty, (int32_t)sw, 1, 0x30FFFFFFu);

    struct tb_btn b[TB_MAX];
    int n = tb_build(b);
    int f = wm_get_focused_window();
    for (int i = 0; i < n; i++) {
        struct tb_btn *t = &b[i];
        int32_t by = ty + 4, bh = TASKBAR_HEIGHT - 8;
        int active = (t->kind == TBK_START && menu_open);
        if (i == tb_hover || active) app_round(&c, t->x, by, (int32_t)t->w, bh, 6, active ? 0x30FFFFFFu : AW_HOVER);
        int count = 0, foc = 0;
        switch (t->kind) {
        case TBK_START:
                draw_logo(&c, t->x + ((int32_t)t->w - (int32_t)START_ICON_SIZE) / 2,
                          ty + (TASKBAR_HEIGHT - START_ICON_SIZE) / 2);
            break;
        case TBK_SEARCH: {
                app_round(&c, t->x, ty + 8, (int32_t)t->w, TASKBAR_HEIGHT - 16, 16,
                          i == tb_hover ? 0x30FFFFFFu : 0x1CFFFFFFu);
            icon_bitmap_t *ic = icon_get_colored(ICON_SEARCH, 16, AW_TEXT2);
            if (ic) icon_draw(&c.s, ic, t->x + 14, ty + (TASKBAR_HEIGHT - 16) / 2);
            app_text(&c, t->x + 40, ty + 15, "Rechercher", 14, 0, AW_TEXT2);
            break;
        }
        case TBK_PIN:
            app_icon_farfa(&c, pins[t->pin].icon, 24, t->x + ((int32_t)t->w - 24) / 2, ty + 10);
            window_counts(t->pin, &count, &foc);
            break;
        case TBK_WIN: {
            const char *title = windows[t->win].title;
            int icon = (title[0] == '\xc3' || title[0] == 'B') ? FI_INFO : FI_APPS;
            if (!strncmp(title, "Galerie", 7)) icon = FI_APPS;
            int kind = appwin_kind(t->win);
            if (kind == APPK_NOTEPAD) icon = FI_DOC;
            else if (kind == APPK_TASKMGR) icon = FI_TASKMGR;
            else if (kind == APPK_IMAGEVIEW) icon = FI_IMAGE;
            else if (kind == APPK_ATELIER) icon = FI_LUA;
            else if (kind == APPK_MYAPPS || kind == APPK_LUAPROG) icon = FI_LUAAPP;
            app_icon_farfa(&c, icon, 24, t->x + ((int32_t)t->w - 24) / 2, ty + 10);
            count = 1;
            foc = t->win == f;
            if (windows[t->win].flags & WM_FLAG_MINIMIZED) count = 1;
            break;
        }
        default: break;
        }
        if (count) {
            uint32_t bw = foc ? 16u : 6u;
            app_round(&c, t->x + ((int32_t)t->w - (int32_t)bw) / 2, ty + TASKBAR_HEIGHT - 6, (int32_t)bw, 3, 1,
                      foc ? AW_ACCENT : 0xFF9A9A9Au);
        }
    }

    /* tray: network, then the clock */
    int32_t right = (int32_t)sw - 14;
    draw_clock(&c, right, ty);
    int32_t nx = right - 76;
    /* network: the globe when there is an address, a dim dash otherwise */
    if (net_cfg.configured) app_icon_farfa(&c, FI_WEB, 16, nx, ty + (TASKBAR_HEIGHT - 16) / 2);
    else app_round(&c, nx + 2, ty + TASKBAR_HEIGHT / 2 - 1, 12, 3, 1, 0xFF707070u);

    /* tooltip for the button under the pointer */
    int32_t net_x = nx;
    (void)net_x;
    if (tb_hover >= 0 && tb_hover < n && !menu_open) {
        struct tb_btn *t = &b[tb_hover];
        const char *tip = t->kind == TBK_START ? "D\xc3\xa9marrer" :
                          t->kind == TBK_SEARCH ? "Rechercher des applications et des fichiers" :
                          t->kind == TBK_PIN ? pins[t->pin].label : windows[t->win].title;
        int tw = app_text_w(tip, 13, 0) + 20;
        int32_t tx = t->x + (int32_t)t->w / 2 - tw / 2;
        if (tx < 4) tx = 4;
        if (tx + tw > (int32_t)sw - 4) tx = (int32_t)sw - 4 - tw;
        app_round(&c, tx, ty - 38, tw, 30, 6, 0xF02B2B2Bu);
        app_text(&c, tx + 10, ty - 31, tip, 13, 0, AW_TEXT);
    }
}

/* ----------------------------------------------------------- the Start menu */

#define SM_W        660
#define SM_H_MAX    600
#define SM_PADX     28
#define SM_COLS     6
#define SM_CELL_W   ((SM_W - 2 * SM_PADX) / SM_COLS)
#define SM_CELL_H   86
#define SM_RADIUS   10
#define SM_RESULTS  8

static app_field_t sm_field;
static int sm_hover = -1;              /* hit code, see sm_hit */
static int sm_sel;                     /* selected result */

struct sm_result { char name[96]; char path[260]; int pin; int dir; };
static struct sm_result results[SM_RESULTS];
static int nresults;

static int32_t sm_h(void)
{
    int32_t h = (int32_t)fb_get_height() - TASKBAR_HEIGHT - 24;
    return h > SM_H_MAX ? SM_H_MAX : h;
}
static int32_t sm_x(void) { return ((int32_t)fb_get_width() - SM_W) / 2; }
static int32_t sm_y(void) { return (int32_t)fb_get_height() - TASKBAR_HEIGHT - 12 - sm_h(); }

/* hit codes */
#define H_FIELD   0x400
#define H_POWER   0x500
#define H_RESTART 0x501
#define H_LOCK    0x502
#define H_USER    0x502
#define H_PIN(i)  (0x100 + (i))
#define H_REC(i)  (0x200 + (i))
#define H_RES(i)  (0x300 + (i))

/* layout (relative to the menu) */
#define Y_FIELD   20
#define Y_PINNED  80
#define Y_GRID    112
static int32_t y_recommended(void) { return Y_GRID + 3 * SM_CELL_H + 18; }
static int32_t y_bottom(void) { return sm_h() - 64; }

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

static void add_result(const char *name, const char *path, int pin, int dir)
{
    if (nresults >= SM_RESULTS) return;
    struct sm_result *r = &results[nresults++];
    uint32_t n = (uint32_t)strlen(name);
    if (n >= sizeof r->name) n = sizeof r->name - 1;
    memcpy(r->name, name, n); r->name[n] = 0;
    n = path ? (uint32_t)strlen(path) : 0;
    if (n >= sizeof r->path) n = sizeof r->path - 1;
    if (path) memcpy(r->path, path, n);
    r->path[n] = 0;
    r->pin = pin; r->dir = dir;
}

static void search_dir(const char *dir, const char *q)
{
    struct vfs_node *d = vfs_open_listed(dir);
    if (!d) return;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (de) {
        for (uint32_t i = 0; i < 400 && nresults < SM_RESULTS && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
            if (de->name[0] == '.' || !contains_folded(de->name, q)) continue;
            char p[260];
            uint32_t dl = (uint32_t)strlen(dir), nl = (uint32_t)strlen(de->name);
            if (dl + nl + 2 >= sizeof p) continue;
            memcpy(p, dir, dl);
            if (p[dl - 1] != '\\') p[dl++] = '\\';
            memcpy(p + dl, de->name, nl + 1);
            add_result(de->name, p, -1, de->type == VFS_DIRECTORY);
        }
        kfree(de);
    }
    vfs_close(d);
}

static void run_search(void)
{
    nresults = 0;
    sm_sel = 0;
    if (!sm_field.len) return;
    for (int i = 0; i < PA_COUNT; i++)
        if (contains_folded(pins[i].label, sm_field.text)) add_result(pins[i].label, pins[i].path, i, 0);
    static const char *dirs[] = { "C:\\Users\\Default\\Desktop", "C:\\Users\\Default\\Documents",
        "C:\\Users\\Default\\Downloads", "C:\\Users\\Default\\Pictures", "C:\\Users\\Default\\Music",
        "C:\\Users\\Default\\Videos", "C:\\" };
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) search_dir(dirs[i], sm_field.text);
}

static const char *ext_of(const char *n)
{
    const char *d = NULL;
    for (; *n; n++) if (*n == '.') d = n + 1;
    return d ? d : "";
}

static int is_page(const char *name)
{
    static const char *w[] = { "htm", "html", "txt", "md", "log", "ini", "cfg", "conf", "json", "xml",
                               "csv", "c", "h", "lua", "sh" };
    const char *e = ext_of(name);
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
        const char *a = e, *b = w[i];
        while (*a && *b && (*a | 0x20) == *b) { a++; b++; }
        if (!*a && !*b) return 1;
    }
    return 0;
}

static int file_icon(const char *name, int dir)
{
    if (dir) return FI_FOLDER;
    const char *e = ext_of(name);
        if (!strcmp(e, "png") || !strcmp(e, "jpg") || !strcmp(e, "jpeg") ||
            !strcmp(e, "bmp") || !strcmp(e, "gif"))
            return FI_IMAGE;
    if (!strcmp(e, "mp3") || !strcmp(e, "wav") || !strcmp(e, "ogg")) return FI_AUDIO;
    if (!strcmp(e, "mp4") || !strcmp(e, "avi") || !strcmp(e, "mkv")) return FI_VIDEO;
    if (!strcmp(e, "pdf")) return FI_PDF;
    return FI_DOC;
}

static int is_image_path(const char *path)
{
    static const char *w[] = { "png", "jpg", "jpeg", "bmp", "gif", "tga" };
    const char *e = ext_of(path);
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
        const char *a = e, *b = w[i];
        while (*a && *b && (*a | 0x20) == *b) { a++; b++; }
        if (!*a && !*b) return 1;
    }
    return 0;
}

/* Open a file or folder found in the menu. */
/* FarfaOS: default apps chosen in Parametres (REG_SZ values under
 * HKLM\SOFTWARE\FarfaOS\Settings); absent/unknown value = stock routing. */
static int default_app_is(const char *key, const char *want)
{
    char v[24];
    v[0] = 0;
    (void)farfa_get_str(key, v, sizeof v);
    return !strcmp(v, want);
}

static void open_in_browser(const char *path)
{
    char url[280];
    uint32_t n = (uint32_t)strlen(path);
    if (n > sizeof url - 6) n = sizeof url - 6;
    memcpy(url, "file:", 5);
    memcpy(url + 5, path, n);
    url[5 + n] = 0;
    browser_open(url);
}

static void open_path(const char *path, int dir)
{
    if (dir) { explorer_open(path); return; }
    {
        const char *e = ext_of(path);
        if (!strcmp(e, "lua") || !strcmp(e, "LUA")) { app_recent_add(path); atelier_open(path); return; }
        if ((e[0] | 0x20) == 'f' && (e[1] | 0x20) == 'a' && (e[2] | 0x20) == 'p' && (e[3] | 0x20) == 'p' && !e[4]) {
            fapp_open_file(path);
            return;
        }
    }
    {
        const char *e = ext_of(path);
        char x[5] = { 0 };
        for (int i = 0; i < 4 && e[i]; i++) x[i] = (char)(e[i] | 0x20);
        if (!e[3] && (!strcmp(x, "wav") || !strcmp(x, "mp4") || !strcmp(x, "m4v") || !strcmp(x, "m4a") ||
                      !strcmp(x, "mov"))) {
            app_recent_add(path); player_open(path); return;
        }
    }
    if (is_image_path(path) && !default_app_is("DefautImage", "explorateur")) {
        app_recent_add(path); imageview_open(path); return;
    }
    {
        /* routing by kind, with the Parametres defaults on top:
         * text -> Bloc-notes, web pages -> Navigateur (stock) */
        const char *e = ext_of(path);
        int web = (e[0] | 0x20) == 'h' && (e[1] | 0x20) == 't' && (e[2] | 0x20) == 'm';
        if (is_page(path) && !web) {
            if (default_app_is("DefautTexte", "navigateur")) { app_recent_add(path); open_in_browser(path); return; }
            if (!default_app_is("DefautTexte", "explorateur")) { app_recent_add(path); notepad_open(path); return; }
        } else if (is_page(path)) {
            if (default_app_is("DefautHtml", "blocnotes")) { app_recent_add(path); notepad_open(path); return; }
            if (!default_app_is("DefautHtml", "explorateur")) { app_recent_add(path); open_in_browser(path); return; }
        }
    }
    /* no app for it yet: show it in its folder */
    char d[260];
    uint32_t n = (uint32_t)strlen(path), cut = 0;
    if (n >= sizeof d) n = sizeof d - 1;
    memcpy(d, path, n); d[n] = 0;
    for (uint32_t i = 0; i < n; i++) if (d[i] == '\\') cut = i;
    d[cut > 2 ? cut : 3] = 0;
    explorer_open(d);
}

void shell_open_path(const char *path, int dir)
{
    open_path(path, dir);
}

static void close_menu(void)
{
    if (!menu_open) return;
    menu_open = 0;
    sm_field.focused = 0;
    wm_mark_dirty();
}

static void open_menu(int focus_search)
{
    menu_open = 1;
    app_field_set(&sm_field, "");
    sm_field.focused = 1;
    (void)focus_search;
    nresults = 0;
    sm_hover = -1;
    wm_mark_dirty();
}

static int sm_hit(int32_t rx, int32_t ry)
{
    if (rx < 0 || ry < 0 || rx >= SM_W || ry >= sm_h()) return -1;
    if (ry >= Y_FIELD && ry < Y_FIELD + 38 && rx >= SM_PADX && rx < SM_W - SM_PADX) return H_FIELD;
    int32_t yb = y_bottom();
    if (ry >= yb) {
        if (rx >= SM_W - SM_PADX - 40 && rx < SM_W - SM_PADX) return H_POWER;
        if (rx >= SM_W - SM_PADX - 88 && rx < SM_W - SM_PADX - 48) return H_RESTART;
        if (rx >= SM_W - SM_PADX - 136 && rx < SM_W - SM_PADX - 96 && lock_has_password()) return H_LOCK;
        return -1;
    }
    if (sm_field.len) {                                    /* search results */
        int32_t i = (ry - Y_PINNED - 30) / 40;
        if (ry >= Y_PINNED + 30 && i >= 0 && i < nresults) return H_RES(i);
        return -1;
    }
    if (ry >= Y_GRID && ry < Y_GRID + 3 * SM_CELL_H) {
        int32_t col = (rx - SM_PADX) / SM_CELL_W, row = (ry - Y_GRID) / SM_CELL_H;
        int32_t i = row * SM_COLS + col;
        if (rx >= SM_PADX && col < SM_COLS && i < PA_COUNT) return H_PIN(i);
        return -1;
    }
    int32_t yr = y_recommended() + 34;
    if (ry >= yr) {
        int32_t col = rx < SM_W / 2 ? 0 : 1, row = (ry - yr) / 52;
        int32_t i = row * 2 + col;
        char p[260];
        if (row < 3 && app_recent_get(i, p, sizeof p, NULL)) return H_REC(i);
    }
    return -1;
}

static void ago(uint64_t when, char *out)
{
    uint64_t min = (app_now_ms() - when) / 60000;
    if (min == 0) { memcpy(out, "\xc3\x80 l'instant", 14); return; }
    char t[24]; int n = 0, o = 0;
    uint64_t v = min < 60 ? min : min / 60;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    memcpy(out, "il y a ", 7); o = 7;
    while (n) out[o++] = t[--n];
    const char *u = min < 60 ? " min" : " h";
    memcpy(out + o, u, strlen(u) + 1);
}

/* Round the menu's corners: put back what was under them, blending the edge. */
static uint32_t corner_save[4][SM_RADIUS * SM_RADIUS];

static void corners(app_canvas_t *c, int32_t x0, int32_t y0, int32_t w, int32_t h, int restore)
{
    for (int k = 0; k < 4; k++) {
        int32_t cx = (k & 1) ? x0 + w - SM_RADIUS : x0, cy = (k & 2) ? y0 + h - SM_RADIUS : y0;
        for (int yy = 0; yy < SM_RADIUS; yy++)
            for (int xx = 0; xx < SM_RADIUS; xx++) {
                int32_t px = cx + xx, py = cy + yy;
                if (px < 0 || py < 0 || (uint32_t)px >= c->w || (uint32_t)py >= c->h) continue;
                uint32_t *pp = &c->s.pixels[(uint32_t)py * c->s.stride + (uint32_t)px];
                uint32_t *sv = &corner_save[k][yy * SM_RADIUS + xx];
                if (!restore) { *sv = *pp; continue; }
                /* coverage by the rounded rectangle, 4x4 samples, in quarter pixels:
                 * the corner's circle is centred R pixels in from both edges */
                int inside = 0, Q = SM_RADIUS * 4;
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

/* A grid label: one centred line, or two when it does not fit (cut at a space). */
static void draw_label(app_canvas_t *c, int32_t cx, int32_t y, const char *label)
{
    int max = SM_CELL_W - 6;
    int tw = app_text_w(label, 13, 0);
    if (tw <= max) { app_text(c, cx + (SM_CELL_W - tw) / 2, y, label, 13, 0, AW_TEXT); return; }
    char a[64];
    uint32_t n = (uint32_t)strlen(label), cut = 0;
    if (n >= sizeof a) n = sizeof a - 1;
    memcpy(a, label, n); a[n] = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != ' ') continue;
        a[i] = 0;
        if (app_text_w(a, 13, 0) <= max) cut = i;
        a[i] = ' ';
    }
    if (!cut) { app_text_fit(c, cx + 3, y, max, label, 13, 0, AW_TEXT); return; }
    a[cut] = 0;
    int w1 = app_text_w(a, 13, 0);
    app_text(c, cx + (SM_CELL_W - w1) / 2, y, a, 13, 0, AW_TEXT);
    const char *rest = a + cut + 1;
    int w2 = app_text_w(rest, 13, 0);
    if (w2 > max) app_text_fit(c, cx + 3, y + 16, max, rest, 13, 0, AW_TEXT);
    else app_text(c, cx + (SM_CELL_W - w2) / 2, y + 16, rest, 13, 0, AW_TEXT);
}

void desktop_draw_start_menu(void)
{
    if (!menu_open) { desktop_release_glass(GLASS_START); return; }
    app_canvas_t scr = screen();
    int32_t x0 = sm_x(), y0 = sm_y(), H = sm_h();
    corners(&scr, x0, y0, SM_W, H, 0);
    desktop_draw_glass(&scr.s, GLASS_START, x0, y0, SM_W, (uint32_t)H);
    app_canvas_t c;
    if (app_canvas_sub(&scr, x0, y0, SM_W, (uint32_t)H, &c)) return;
    app_fill(&c, 0, 0, SM_W, H, 0xB8202024u);

    /* search */
    app_field_paint(&c, &sm_field, SM_PADX, Y_FIELD, SM_W - 2 * SM_PADX, 38,
                    "Rechercher des applications, des r\xc3\xa9glages et des documents");

    if (sm_field.len) {
            app_text(&c, SM_PADX + 4, Y_PINNED,
                     nresults ? "Meilleurs résultats" : "Aucun résultat", 14, AF_BOLD, AW_TEXT);
        for (int i = 0; i < nresults; i++) {
            int32_t y = Y_PINNED + 30 + i * 40;
            if (i == sm_sel || sm_hover == H_RES(i))
                app_round(&c, SM_PADX - 6, y, SM_W - 2 * SM_PADX + 12, 38, 6, i == sm_sel ? AW_SEL : AW_HOVER);
            int icon = results[i].pin >= 0 ? pins[results[i].pin].icon : file_icon(results[i].name, results[i].dir);
            app_icon_farfa(&c, icon, 24, SM_PADX + 4, y + 7);
            app_text_fit(&c, SM_PADX + 40, y + 3, SM_W - 2 * SM_PADX - 60, results[i].name, 14, 0, AW_TEXT);
            const char *sub = results[i].pin < 0 ? results[i].path : results[i].path[0] ? "Dossier" : "Application";
            app_text_fit(&c, SM_PADX + 40, y + 21, SM_W - 2 * SM_PADX - 60, sub, 12, 0, AW_TEXT3);
        }
    } else {
        app_text(&c, SM_PADX + 4, Y_PINNED, "\xc3\x89pingl\xc3\xa9" "es", 14, AF_BOLD, AW_TEXT);
        for (int i = 0; i < PA_COUNT; i++) {
            int32_t cx = SM_PADX + (i % SM_COLS) * SM_CELL_W, cy = Y_GRID + (i / SM_COLS) * SM_CELL_H;
            if (sm_hover == H_PIN(i)) app_round(&c, cx + 2, cy, SM_CELL_W - 4, SM_CELL_H - 6, 6, AW_HOVER);
            app_icon_farfa(&c, pins[i].icon, 40, cx + (SM_CELL_W - 40) / 2, cy + 8);
            draw_label(&c, cx, cy + 54, pins[i].label);
        }
        int32_t yr = y_recommended();
        app_text(&c, SM_PADX + 4, yr, "Recommand\xc3\xa9s", 14, AF_BOLD, AW_TEXT);
        char p[260];
        uint64_t when;
        int any = 0;
        for (int i = 0; i < 6 && app_recent_get(i, p, sizeof p, &when); i++) {
            any = 1;
            int32_t rx = SM_PADX + (i % 2) * ((SM_W - 2 * SM_PADX) / 2), ry = yr + 34 + (i / 2) * 52;
            if (sm_hover == H_REC(i)) app_round(&c, rx - 6, ry - 4, (SM_W - 2 * SM_PADX) / 2 - 4, 48, 6, AW_HOVER);
            const char *name = p;
            for (const char *q = p; *q; q++) if (*q == '\\') name = q + 1;
            app_icon_farfa(&c, file_icon(name, 0), 24, rx, ry + 6);
            app_text_fit(&c, rx + 36, ry, (SM_W - 2 * SM_PADX) / 2 - 50, name, 14, 0, AW_TEXT);
            char a[32];
            ago(when, a);
            app_text(&c, rx + 36, ry + 20, a, 12, 0, AW_TEXT3);
        }
        if (!any)
                app_text(&c, SM_PADX + 4, yr + 34,
                         "Les fichiers que vous ouvrez apparaî" "tront ici.", 13, 0, AW_TEXT3);
    }

    /* bottom bar: user and power */
    int32_t yb = y_bottom();
    app_fill(&c, 0, yb, SM_W, H - yb, 0x40000000u);
    app_fill(&c, 0, yb, SM_W, 1, AW_BORDER);
    {
        /* the account (Paramètres > Comptes): its colour, its initial, its name */
        char uname[48], ini[5] = { 0 };
        if (!farfa_get_str("UserName", uname, sizeof uname) || !uname[0]) memcpy(uname, "Utilisateur", 12);
        uint32_t n = ((uint8_t)uname[0] & 0xE0) == 0xC0 ? 2 : ((uint8_t)uname[0] & 0xF0) == 0xE0 ? 3 : 1;
        memcpy(ini, uname, n);
        if (n == 1 && ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
        app_round(&c, SM_PADX, yb + 16, 32, 32, 16, farfa_get_dword("UserColor", AW_ACCENT) | 0xFF000000u);
        app_text(&c, SM_PADX + 16 - app_text_w(ini, 16, AF_BOLD) / 2, yb + 22, ini, 16, AF_BOLD, 0xFF102030u);
        app_text_fit(&c, SM_PADX + 44, yb + 22, SM_W - SM_PADX * 2 - 200, uname, 14, 0, AW_TEXT);
    }
    int32_t px = SM_W - SM_PADX - 40;
    if (sm_hover == H_POWER) app_round(&c, px, yb + 12, 40, 40, 6, AW_HOVER);
    if (sm_hover == H_RESTART) app_round(&c, px - 48, yb + 12, 40, 40, 6, AW_HOVER);
    if (sm_hover == H_LOCK) app_round(&c, px - 96, yb + 12, 40, 40, 6, AW_HOVER);
    if (lock_has_password()) {
        icon_bitmap_t *lk = icon_get_colored(ICON_LOCK, 16, AW_TEXT);
        if (lk) icon_draw(&c.s, lk, px - 84, yb + 24);
    }
    icon_bitmap_t *pw = icon_get_colored(ICON_POWER, 16, AW_TEXT);
    if (pw) icon_draw(&c.s, pw, px + 12, yb + 24);
    icon_bitmap_t *rs = icon_get_colored(ICON_REFRESH, 16, AW_TEXT);
    if (rs) icon_draw(&c.s, rs, px - 36, yb + 24);
    if (sm_hover == H_POWER || sm_hover == H_RESTART || sm_hover == H_LOCK) {
        const char *tip = sm_hover == H_POWER ? "Arr\xc3\xaater"
                        : sm_hover == H_LOCK ? "Verrouiller (Win+L)" : "Red\xc3\xa9marrer";
        int tw = app_text_w(tip, 12, 0);
        int32_t bx = sm_hover == H_POWER ? px : sm_hover == H_LOCK ? px - 96 : px - 48;
        app_text(&c, bx + 20 - tw / 2, yb - 4, tip, 12, 0, AW_TEXT2);
    }
    corners(&scr, x0, y0, SM_W, H, 1);
}

/* ----------------------------------------------------------------- input */

static void activate(int hit)
{
    char p[260];
    if (hit >= 0x100 && hit < 0x100 + PA_COUNT) { close_menu(); launch(hit - 0x100); return; }
    if (hit >= 0x200 && hit < 0x200 + APP_RECENT_MAX) {
        if (app_recent_get(hit - 0x200, p, sizeof p, NULL)) { close_menu(); open_path(p, 0); }
        return;
    }
    if (hit >= 0x300 && hit < 0x300 + nresults) {
        struct sm_result r = results[hit - 0x300];
        close_menu();
        if (r.pin >= 0) launch(r.pin);
        else open_path(r.path, r.dir);
        return;
    }
    if (hit == H_POWER) { close_menu(); acpi_shutdown(); return; }
    if (hit == H_RESTART) { close_menu(); acpi_reboot(); return; }
    if (hit == H_LOCK) { close_menu(); (void)lock_now(); return; }
}

static void click_taskbar_button(const struct tb_btn *t)
{
    extern struct wm_window windows[];
    int f = wm_get_focused_window();
    if (t->kind == TBK_START) { if (menu_open) close_menu(); else open_menu(0); return; }
    if (t->kind == TBK_SEARCH) { if (menu_open) close_menu(); else open_menu(1); return; }
    close_menu();
    if (t->kind == TBK_WIN) {
        int h = t->win;
        if (h == f && !(windows[h].flags & WM_FLAG_MINIMIZED)) wm_minimize(h);
        else { wm_raise_window(h); wm_focus_window(h); }
        wm_mark_dirty();
        return;
    }
    /* pinned app: launch, or bring its windows forward (cycling) */
    int list[WM_MAX_WINDOWS], n = 0, at = -1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active && window_pin(i) == t->pin) { if (i == f) at = n; list[n++] = i; }
    if (!n) { launch(t->pin); return; }
        if (at >= 0 && n == 1 && !(windows[list[0]].flags & WM_FLAG_MINIMIZED)) {
            wm_minimize(list[0]);
            wm_mark_dirty();
            return;
        }
    int h = list[(at + 1) % n];
    wm_raise_window(h);
    wm_focus_window(h);
    wm_mark_dirty();
}

int shell_handle_click(int32_t mx, int32_t my, uint8_t buttons)
{
    uint8_t left = buttons & 1;
    int pressed = left && !prev_left;
    prev_left = left;
    if (!pressed) return 0;
    struct tb_btn b[TB_MAX];
    int n = tb_build(b);
    int hit = tb_hit(b, n, mx, my);
    if (hit >= 0) { click_taskbar_button(&b[hit]); return 1; }
    if (menu_open) {
        int32_t rx = mx - sm_x(), ry = my - sm_y();
        if (rx >= 0 && ry >= 0 && rx < SM_W && ry < sm_h()) {
            int h = sm_hit(rx, ry);
            if (h == H_FIELD) { sm_field.focused = 1; app_field_click(&sm_field, rx - SM_PADX); wm_mark_dirty(); }
            else if (h >= 0) activate(h);
            return 1;
        }
        close_menu();
        return my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT);   /* elsewhere: the click also goes on */
    }
    return my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT);       /* taskbar background */
}

int shell_cursor(int32_t mx, int32_t my, cursor_shape_t *shape)
{
    struct tb_btn b[TB_MAX];
    int n = tb_build(b);
    int hit = tb_hit(b, n, mx, my);
    int smh = -1;
    if (menu_open) smh = sm_hit(mx - sm_x(), my - sm_y());
    if (hit != tb_hover || smh != sm_hover) {
        tb_hover = hit;
        sm_hover = smh;
        wm_mark_dirty();
    }
    if (hit >= 0 || (smh >= 0 && smh != H_FIELD)) { *shape = CURSOR_HAND; return 1; }
    if (menu_open && mx >= sm_x() && mx < sm_x() + SM_W && my >= sm_y() && my < sm_y() + sm_h()) {
        *shape = CURSOR_ARROW;
        return 1;
    }
    if (my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT)) { *shape = CURSOR_ARROW; return 1; }
    return 0;
}

int shell_handle_key(const struct key_event *ev)
{
    int win_key = ev->extended && (ev->scancode == 0x5B || ev->scancode == 0x5C);
    if (!menu_open) {
        if (win_key && ev->pressed) { open_menu(0); return 1; }
        return 0;
    }
    if (win_key) { if (ev->pressed) close_menu(); return 1; }
    appkey_t k = appwin_decode_key(ev);
    if (k.code == AK_NONE) return 1;
    if (k.code == AK_ESC) { close_menu(); return 1; }
    if (sm_field.len && (k.code == AK_DOWN || k.code == AK_UP)) {
        if (k.code == AK_DOWN && sm_sel + 1 < nresults) sm_sel++;
        if (k.code == AK_UP && sm_sel > 0) sm_sel--;
        wm_mark_dirty();
        return 1;
    }
    sm_field.focused = 1;
    int r = app_field_key(&sm_field, &k);
    if (r == 2) {
        if (nresults) activate(H_RES(sm_sel));
        return 1;
    }
    if (r) run_search();
    wm_mark_dirty();
    return 1;
}

int shell_menu_open(void) { return menu_open; }
