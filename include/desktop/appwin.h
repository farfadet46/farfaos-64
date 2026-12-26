/* ============================================================================
 * appwin.h -- FarfaOS application windows (desktop-side, kernel mode)
 *
 * A window created with wm_create_window() becomes an "app window" once it
 * is attached with appwin_attach(): the compositor then calls its paint()
 * when it was invalidated, and the WM hands it mouse presses in its client
 * area, moves/releases while it is focused, keys while it is focused and
 * wheel notches while the pointer is over it. Every callback runs on the
 * compositor thread: an app never blocks in one (network fetches run on a
 * worker thread and call appwin_invalidate() when done).
 *
 * Also here: the small drawing kit the FarfaOS apps share (dark FarfaOS
 * palette, TrueType text, system icons, buttons) and a one-line text field.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/input.h"
#include "gfx.h"
#include "icon_store.h"

/* ---- palette (FarfaOS dark theme, or high contrast: Paramètres >
 * Accessibilité, aw_set_contrast) ---- */
struct aw_palette {
    uint32_t bg, side, card, field, text, text2, text3, link, border, hover, press;
};
extern struct aw_palette aw_pal;
#define AW_BG        (aw_pal.bg)
#define AW_SIDE      (aw_pal.side)
#define AW_CARD      (aw_pal.card)
#define AW_FIELD     (aw_pal.field)
#define AW_TEXT      (aw_pal.text)
#define AW_TEXT2     (aw_pal.text2)
#define AW_TEXT3     (aw_pal.text3)   /* secondary text: kept readable on AW_CARD */
/* The accent colour can be changed in Paramètres (Personnalisation). */
extern uint32_t aw_accent;
#define AW_ACCENT    (aw_accent)
#define AW_LINK      (aw_pal.link)
#define AW_BORDER    (aw_pal.border)
#define AW_HOVER     (aw_pal.hover)
#define AW_PRESS     (aw_pal.press)
#define AW_SEL       ((aw_accent & 0x00FFFFFFu) | 0x46000000u)
void aw_set_contrast(int on);

/* ---- what Paramètres chose for every application ---- */
enum { AW_DATE_SLASH, AW_DATE_ISO, AW_DATE_DOTS, AW_DATE_LONG, AW_DATE_COUNT };
struct aw_prefs {
    uint32_t dblclick_ms;     /* two clicks closer than this are a double click */
    int32_t  contrast;        /* 1: high contrast */
    int32_t  clock_24h;       /* 0: 2:05 PM, 1: 14:05 */
    int32_t  date_fmt;        /* AW_DATE_* */
};
extern struct aw_prefs aw_prefs;
uint32_t app_dblclick_ms(void);
/* A date (day 1-31, month 1-12) as Paramètres > Date, heure et région says:
 * 24/12/2026, 2026-12-24, 24.12.2026 or jeu. 24 déc. 2026. */
void app_fmt_date(char *out, uint32_t cap, int year, int month, int day);
/* 14:05 or 2:05 PM. */
void app_fmt_time(char *out, uint32_t cap, int hour, int minute);

/* ---- keys ---- */
enum {
    AK_NONE = 0, AK_CHAR, AK_ENTER, AK_BACKSPACE, AK_DELETE, AK_TAB, AK_ESC,
    AK_LEFT, AK_RIGHT, AK_UP, AK_DOWN, AK_HOME, AK_END, AK_PGUP, AK_PGDN, AK_F5, AK_F2, AK_F3,
    AK_F10, AK_F12,
};
#define AK_MOD_SHIFT 1u
#define AK_MOD_CTRL  2u
#define AK_MOD_ALT   4u

typedef struct {
    int      code;      /* AK_* */
    char     ch;        /* for AK_CHAR: ASCII, or an ISO-8859-15 byte (French layout) */
    uint32_t mods;      /* AK_MOD_* */
} appkey_t;

/* Decode a pressed key event; AK_NONE for releases and keys apps ignore. */
appkey_t appwin_decode_key(const struct key_event *ev);
/* AK_CHAR's ch as UTF-8 into out (4 bytes); the length, 0 for none. */
uint32_t app_key_utf8(char ch, char *out);

/* ---- app windows ---- */
struct app_menu_item;
typedef struct appwin_ops {
    void (*paint)(int h, void *ctx);
    /* cx, cy: client coordinates; buttons: MOUSE_BTN_* bitmap now. */
    void (*mouse)(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons);
    /* Return 1 if the key was used. */
    int  (*key)(int h, void *ctx, const appkey_t *k);
    /* notches > 0: scroll down. */
    void (*wheel)(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches);
    /* Called by the compositor every frame (cheap: poll a worker's result). */
    void (*tick)(int h, void *ctx);
    /* The window is gone: free ctx. */
    void (*destroyed)(int h, void *ctx);
    /* The user asked to close the window (close button, Alt+F4): return 0 to
     * keep it open (to ask first, then close it with wm_destroy_window).
     * NULL: it closes. */
    int  (*close_request)(int h, void *ctx);
    /* Menu bar (see appwin_set_menubar): fill out[] with the items of menu
     * number `menu` (built each time it opens, so enabled states are
     * current) and return how many; then menu_cmd() gets the chosen id. */
    int  (*menu_items)(int h, void *ctx, int menu, struct app_menu_item *out, int max);
    void (*menu_cmd)(int h, void *ctx, int id);
    /* Every key event as the WM has it, presses and releases, before any
     * decoding (a window whose program decodes it itself). Return 1 if used. */
    int  (*raw_key)(int h, void *ctx, const struct key_event *ev);
} appwin_ops_t;

#define APPWIN_MAX 32

int  appwin_attach(int h, const appwin_ops_t *ops, void *ctx);   /* 0 or -1 */
/* 1 if window h may close now (not an app, or its close_request agrees). */
int  appwin_close_request(int h);
int  appwin_is_app(int h);
void appwin_invalidate(int h);       /* repaint on the next frame (any thread) */

/* Hooks called by the compositor and the WM. */
/* The windows' tick handlers alone, once a second (compositor). */
void appwin_tick_all(void);
void appwin_render_all(void);
int  appwin_handle_mouse(int h, int32_t cx, int32_t cy, uint8_t buttons);
int  appwin_handle_key(int h, const struct key_event *ev);
void appwin_handle_wheel(int32_t mx, int32_t my, int32_t notches);
void appwin_on_window_destroyed(int h);

/* ---- drawing kit ---- */
typedef struct {
    gfx_surface_t s;
    uint32_t w, h;
} app_canvas_t;

int  app_canvas(int h, app_canvas_t *c);                         /* 0 or -1 */
/* A clipped sub-area: coordinates inside it start at 0,0. */
int  app_canvas_sub(const app_canvas_t *parent, int32_t x, int32_t y, uint32_t w, uint32_t h,
                    app_canvas_t *out);
void app_fill(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color);
void app_round(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t r, uint32_t color);
void app_frame(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color);
/* Text (UTF-8). Returns the width drawn. size in pixels; bold: AF_* flags
 * (0 regular, AF_BOLD, AF_MONO, both). */
#define AF_BOLD 1
#define AF_MONO 2
int  app_text(app_canvas_t *c, int32_t x, int32_t y, const char *s, int size, int bold, uint32_t color);
int  app_text_w(const char *s, int size, int bold);
int  app_text_h(int size, int bold);
/* FarfaOS: global text scale in percent (100 = stock), seen by font(). */
void app_set_text_scale(int percent);
int  app_text_scale(void);
/* Draw at most max_w pixels, ending with "…" when cut. */
int  app_text_fit(app_canvas_t *c, int32_t x, int32_t y, int32_t max_w, const char *s, int size,
                  int bold, uint32_t color);
void app_icon(app_canvas_t *c, system_icon_t id, uint32_t size, int32_t x, int32_t y);
/* A FarfaOS icon (FI_* from desktop/farfa_icons.h) at 16, 24 or 40 px. */
void app_icon_farfa(app_canvas_t *c, int id, uint32_t size, int32_t x, int32_t y);
/* Flat toolbar button; hover/pressed from the caller's state. */
void app_button(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, system_icon_t icon,
                const char *label, int hover, int enabled);

/* ---- one-line text field ---- */
#define APP_FIELD_MAX 1024
typedef struct {
    char     text[APP_FIELD_MAX];
    uint32_t len, caret, scroll_px;
    int      focused;
    int      select_all;      /* everything is selected (the next key replaces it) */
    uint32_t anchor;          /* the other end of the selection (caret is one end) */
    int      has_sel;         /* anchor..caret is selected */
} app_field_t;

void app_field_set(app_field_t *f, const char *s);
/* Returns 1 if the key changed or moved something, 2 for Enter, 0 if unused. */
int  app_field_key(app_field_t *f, const appkey_t *k);
void app_field_paint(app_canvas_t *c, app_field_t *f, int32_t x, int32_t y, int32_t w, int32_t h,
                     const char *placeholder);
/* Put the caret under client x (relative to the field's left edge). */
void app_field_click(app_field_t *f, int32_t rel_x);
/* The pointer moved with the button held after a click: select up to it. */
void app_field_drag(app_field_t *f, int32_t rel_x);
/* Keys: Shift+arrows/Home/End select, Ctrl+A/C/X/V. These two do the copy
 * and the paste (the shared clipboard); 1 if something was done. */
int  app_field_copy(const app_field_t *f);
int  app_field_paste(app_field_t *f);

/* Word-wrapped text (UTF-8, '\n' starts a line). With c NULL nothing is
 * drawn. Returns the number of lines. */
int  app_text_wrap(app_canvas_t *c, int32_t x, int32_t y, int32_t max_w, const char *s, int size,
                   int bold, uint32_t color, int line_h);

/* ---- popup menu, drawn inside the window (right-click menus) ----
 * While open it takes the mouse and the keys: a press picks an item or
 * closes it. */
#define APP_MENU_MAX    16
#define APP_ICON(id)    ((int)(id) + 1)
#define APP_MENU_NONE   (-1)          /* nothing chosen yet */
#define APP_MENU_CLOSED (-2)          /* closed without a choice */
typedef struct app_menu_item {
    const char    *label;
    int            id;                /* >= 0 */
    uint8_t        enabled;
    uint8_t        sep;               /* a separator line above this item */
    int            icon;              /* APP_ICON(ICON_x), or 0 for none */
    const char    *hint;              /* shortcut shown on the right, or NULL */
} app_menu_item_t;
typedef struct {
    int             open;
    int32_t         x, y, w, h;
    int             n, hover;
    app_menu_item_t it[APP_MENU_MAX];
} app_menu_t;
void app_menu_show(app_menu_t *m, int32_t x, int32_t y, const app_menu_item_t *items, int n,
                   int32_t client_w, int32_t client_h);
void app_menu_paint(app_canvas_t *c, const app_menu_t *m);
int  app_menu_mouse(app_menu_t *m, int32_t cx, int32_t cy, int pressed);  /* id or APP_MENU_* */
int  app_menu_key(app_menu_t *m, const appkey_t *k);

/* ---- modal dialog inside the window: a question, and optionally a field ---- */
#define APP_DLG_NONE (-1)
#define APP_DLG_NO   0
#define APP_DLG_YES  1
#define APP_DLG_ALT  2
typedef struct {
    int          open, id, hover, danger, field_on;
    char         title[64];
    char         text[320];
    const char  *yes, *no;
    const char  *alt;             /* a third button between them, or NULL (APP_DLG_ALT) */
    app_field_t  field;
} app_dialog_t;
/* danger: the "yes" button is red (a deletion). */
void app_dialog_show(app_dialog_t *d, int id, const char *title, const char *text,
                     const char *yes, const char *no, int danger);
void app_dialog_paint(app_canvas_t *c, app_dialog_t *d);
int  app_dialog_mouse(app_dialog_t *d, int32_t client_w, int32_t client_h, int32_t cx, int32_t cy,
                      int pressed);                                   /* APP_DLG_* */
int  app_dialog_key(app_dialog_t *d, const appkey_t *k);

/* Which app a window belongs to (taskbar grouping). */
#define APPK_OTHER    0
#define APPK_EXPLORER 1
#define APPK_BROWSER  2
#define APPK_SETTINGS 3
#define APPK_TASKMGR  4
#define APPK_NOTEPAD  5
#define APPK_IMAGEVIEW 6
#define APPK_ATELIER  7
#define APPK_MYAPPS   8
#define APPK_LUAPROG  9            /* a window of a Lua program */
#define APPK_CHROMIUM 10
void appwin_set_kind(int h, int kind);

/* ---- menu bar (Fichier, Édition, ...) under the title bar ----
 * Once set, the window's client area as the app sees it starts below the
 * bar: app_canvas(), mouse and wheel coordinates and appwin_client_h() all
 * leave the bar out, and the kit draws the bar and its menus itself. The
 * items come from ops->menu_items, the choice goes to ops->menu_cmd.
 * Keyboard: F10, or left Alt + the title's letter, opens a menu; arrows
 * move, Entrée chooses, Échap closes. */
#define APP_MENUBAR_H   30
#define APP_MENUBAR_MAX 8
typedef struct {
    const char *title;
    char        key;              /* lower-case letter for Alt+letter */
} app_menubar_entry_t;
void appwin_set_menubar(int h, const app_menubar_entry_t *menus, int n);
/* Item ids the kit handles itself (any menu may use them): close the
 * window as its close button does (the app may still ask first), and open
 * Paramètres on the « À propos » page. */
#define APP_CMD_CLOSE 9000
#define APP_CMD_ABOUT 9001
/* Close the window as its close button does. */
void app_close_window(int h);
/* Client height the app can use (below its menu bar, if any). */
uint32_t appwin_client_h(int h);
int  appwin_kind(int h);                 /* APPK_OTHER for non-app windows */

/* Recently opened files (Start menu "Recommandés"), newest first. */
#define APP_RECENT_MAX 6
void app_recent_add(const char *path);
/* 1 and the entry, or 0 past the end. */
int  app_recent_get(int i, char *path, uint32_t cap, uint64_t *when_ms);
void app_recent_forget(const char *path);        /* the desktop only */

/* ---- the FarfaOS apps ---- */
void explorer_open(const char *path);     /* NULL: Accueil, "": Ce PC */
void browser_open(const char *url);       /* NULL: home page */
void chromium_open(const char *url);      /* Chromium (Linux); NULL: its start page */
void taskmgr_open(void);                  /* Gestionnaire des tâches (one window) */
void notepad_open(const char *path);      /* Bloc-notes; NULL: a new document */
void imageview_open(const char *path);    /* Visionneuse d'images; NULL: empty window */
void player_open(const char *path);       /* Lecteur (sons WAV) */

/* Monotonic milliseconds (for double clicks and timers). */
uint64_t app_now_ms(void);
