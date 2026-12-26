/* ============================================================================
 * shell_int.h -- shared by the parts of the shell: shell.c (the taskbar, the
 * tray, the input), startmenu.c (the Start menu) and flyouts.c (quick
 * settings, notification centre, cards, volume display).
 * Everything here runs on the compositor's thread.
 * ============================================================================ */
#pragma once

#include "desktop/shell.h"
#include "desktop/appwin.h"
#include "desktop/desktop.h"
#include "desktop/farfa_icons.h"
#include "desktop/farfa_settings.h"
#include "desktop/wm.h"
#include "kernel/drivers/framebuffer.h"
#include "libc/string.h"

/* ---- what can be launched, pinned and found ---- */

/* The built-in entries (sh_apps); the applications first, then the places. */
enum {
    PA_EXPLORER, PA_BROWSER, PA_CHROMIUM, PA_TERMINAL, PA_SETTINGS, PA_NOTEPAD, PA_IMAGEVIEWER,
    PA_PLAYER, PA_TASKMGR, PA_ATELIER, PA_MYAPPS, PA_GALLERY, PA_JOURNAL, PA_NAPPS,
    PA_THISPC = PA_NAPPS, PA_DOCS, PA_DL, PA_PICS, PA_MUSIC, PA_VIDEOS, PA_3D, PA_TRASH, PA_COUNT
};
struct sh_app {
    const char *key;               /* its name in the settings store */
    const char *label;
    int         icon;              /* FI_* */
    const char *path;              /* the folder of a place, or NULL */
};
extern const struct sh_app sh_apps[PA_COUNT];

enum { SI_NONE, SI_APP, SI_PKG, SI_FILE, SI_DIR, SI_PAGE, SI_WEB };
struct sh_item {
    uint8_t kind;                  /* SI_* */
    int16_t id;                    /* SI_APP: PA_*; SI_PAGE: SETP_* */
    char    name[96];              /* shown */
    char    path[260];             /* SI_PKG, SI_FILE, SI_DIR; SI_WEB: what to look for */
};
void sh_item_app(struct sh_item *it, int pa);
void sh_item_path(struct sh_item *it, int kind, const char *path);    /* named after its last part */
void sh_pkg_name(struct sh_item *it);
int  sh_item_icon(const struct sh_item *it);
void sh_item_launch(const struct sh_item *it);
int  sh_item_same(const struct sh_item *a, const struct sh_item *b);

/* ---- pinned items, kept in the settings store ---- */
#define PINS_MAX 30
struct sh_pins {
    const char     *name;          /* "StartPin", "TaskPin" */
    const uint8_t  *stock;         /* PA_*, until the user changes something */
    int             nstock, max;
    int             n;             /* -1: not read yet */
    struct sh_item *it;            /* max of them */
};
extern struct sh_pins sh_start_pins, sh_task_pins;
void sh_pins_load(struct sh_pins *p);
int  sh_pins_find(struct sh_pins *p, const struct sh_item *it);       /* index, or -1 */
void sh_pins_toggle(struct sh_pins *p, const struct sh_item *it);
void sh_pins_front(struct sh_pins *p, int i);

/* ---- drawing ---- */
app_canvas_t sh_screen(void);
/* A rounded glass panel on the screen: *c is its inside. 0, or -1. */
int  sh_panel_begin(desktop_glass_t glass, int32_t x, int32_t y, int32_t w, int32_t h, app_canvas_t *c);
void sh_panel_end(void);
/* A line icon centred on cx, cy. */
void sh_glyph(app_canvas_t *c, system_icon_t id, uint32_t size, int32_t cx, int32_t cy, uint32_t color);
/* A small label centred on cx, its bottom at y, kept on the canvas. */
void sh_tooltip(app_canvas_t *c, int32_t cx, int32_t y, const char *text);
void sh_text_center(app_canvas_t *c, int32_t cx, int32_t y, const char *s, int size, int bold, uint32_t color);
/* "il y a 5 min", for an app_now_ms() of the past. */
void sh_ago(uint64_t when_ms, char *out, uint32_t cap);

struct sh_time { int year, month, day, hour, minute, weekday; };      /* weekday: 0 is Monday */
void sh_now(struct sh_time *t);
int  sh_month_days(int year, int month);
int  sh_weekday(int year, int month, int day);

/* ---- the popup menu (right click, power) ---- */
void sh_menu_open(int32_t x, int32_t y, const app_menu_item_t *items, int n, const struct sh_item *about);
int  sh_menu_is_open(void);
enum {
    SMC_OPEN = 1, SMC_PIN_START, SMC_PIN_TASK, SMC_FRONT, SMC_FOLDER, SMC_FORGET, SMC_NEW, SMC_CLOSE_ALL,
    SMC_RESTORE, SMC_MINIMIZE, SMC_CLOSE, SMC_EXPLORER, SMC_TERMINAL, SMC_TASKMGR, SMC_JOURNAL, SMC_DESKTOP,
    SMC_SETTINGS, SMC_SET_TIME, SMC_SET_SOUND, SMC_SET_NET, SMC_QUIET, SMC_LOCK, SMC_RESTART, SMC_OFF,
    SMC_USB_OPEN = 100, SMC_USB_EJECT = 130        /* + letter - 'A' */
};
void sh_item_menu(int32_t x, int32_t y, const struct sh_item *it, int recent);
void sh_power_menu(int32_t x, int32_t y);
void sh_show_desktop(void);

/* ---- the Start menu (startmenu.c) ---- */
void sm_open(void);
void sm_close(void);
int  sm_is_open(void);
void sm_draw(void);
int  sm_inside(int32_t mx, int32_t my);
void sm_click(int32_t mx, int32_t my, int right);
void sm_hover(int32_t mx, int32_t my, cursor_shape_t *shape);        /* the pointer is in it */
void sm_wheel(int32_t notches);
void sm_key(const appkey_t *k);
void sm_refresh(void);                              /* pins or recent files changed */

/* ---- quick settings, notification centre, cards (flyouts.c) ---- */
enum { FLY_NONE, FLY_QUICK, FLY_CENTRE };
int  fly_which(void);
void fly_open(int which);                           /* the same one again closes it */
void fly_close(void);
void fly_draw(void);
void fly_draw_cards(void);
int  fly_inside(int32_t mx, int32_t my);
void fly_click(int32_t mx, int32_t my);
/* Button held after a click in it (the volume): 1 while it follows. */
int  fly_drag(int32_t mx, int32_t my, int held);
void fly_hover(int32_t mx, int32_t my, cursor_shape_t *shape);
int  fly_wheel(int32_t mx, int32_t my, int32_t notches);
int  fly_key(const appkey_t *k);
int  fly_card_click(int32_t mx, int32_t my);
int  fly_card_hover(int32_t mx, int32_t my);
void fly_tick(void);
void fly_volume_step(int delta);                    /* percent; 0: mute on or off */
system_icon_t fly_volume_icon(void);
