/* ============================================================================
 * settings_int.h -- what settings.c and settings_pages.c (Paramètres) share:
 * the window's state, its clickable zones and the drawing helpers.
 * ============================================================================ */
#pragma once

#include "desktop/appwin.h"
#include "desktop/farfa_abi.h"
#include "kernel/image.h"

#define ST_NAV_W   260
#define ST_NAV_ROW 36     /* one page in the list on the left */
#define ST_HEAD_H  76     /* titre de page : le contenu defile dessous */
#define ST_PAD     32
#define ST_ROW_H   56
#define ST_ZONES   256
#define ST_WP_MAX  8
#define ST_CARD_H  68
#define ST_MODES   32
#define ST_DEF_TYPES 64

struct st_zone { int32_t x, y, w, h; int id; };   /* "struct zone" in the .c files */

enum {
    Z_NONE = 0, Z_NAV = 1, Z_NETTEST = 20, Z_TZ_MINUS, Z_TZ_PLUS,
    Z_KBFIELD, Z_EMPTYBIN, Z_EXPLORE_C, Z_CLK_HM = 33, Z_CLK_HP, Z_CLK_MM, Z_CLK_MP,
    Z_NTP_SYNC = 50, Z_TXTSCALE,
    Z_WP = 40, Z_FIT = 60, Z_ACC = 70, Z_KB = 80, Z_DRIVE = 90,
    /* settings_pages.c */
    Z_MS_SPEED = 200, Z_MS_SWAP = 210, Z_MS_DBL = 215, Z_MS_TEST = 219, Z_CUR = 220,
    Z_SAVER = 230, Z_OFF = 240, Z_RES_AUTO = 250, Z_RES = 251,              /* + ST_MODES */
    Z_HC = 290, Z_CLOCK = 292, Z_DATE = 295,
    Z_UNAME = 300, Z_UNAME_SAVE, Z_UCOL = 310, Z_PW_OLD = 320, Z_PW_NEW, Z_PW_NEW2, Z_PW_SAVE,
    Z_PW_DEL, Z_LOCK_NOW, Z_UPD_CHECK = 330, Z_UPD_OPEN,
    Z_VOL = 340, Z_MUTE = 352, Z_SND_TEST,                                    /* Z_VOL + 0..10 */
    /* settings_defapps.c */
    Z_DEF_APP = 400,              /* + enum assoc_app */
    Z_DEF_TYPE = 420,             /* + type, ST_DEF_TYPES of them */
    Z_DEF_PICK = 500,             /* + enum assoc_app */
    Z_DEF_FIELD = 520, Z_DEF_BACK, Z_DEF_RESET, Z_DEF_BYTYPE, Z_DEF_SETAPP,
};

#define PW_FIELD_MAX 64
struct pw_field { char s[PW_FIELD_MAX]; uint32_t n; };

struct settings {
    int          h;
    int          refs;
    int          page;
    int          hover;
    int32_t      scroll;          /* decalage vertical de la page (px) */
    uint32_t     net_gen;         /* what the Réseau page shows */
    int32_t      content_h;       /* hauteur totale de la page (dernier paint) */
    int32_t      view_h;          /* hauteur visible du contenu (dernier paint) */
    int          drag_thumb;
    int32_t      drag_off;
    uint8_t      prev_buttons;
    struct st_zone z[ST_ZONES];
    int          nz;
    /* Zones are stored in window coordinates. While a page paints into its
     * scrolled sub-canvas, zone() shifts them by (zdx, zdy) and clips them
     * to the visible part (zclip_*), so hit() needs no per-area logic. */
    int32_t      zdx, zdy;
    int32_t      zclip_x0, zclip_y0, zclip_x1, zclip_y1;
    app_field_t  kb_field;
    /* thumbnails, loaded by a worker */
    image_t      thumb[ST_WP_MAX];
    volatile int thumbs_ready;
    int          thumbs_started;
    int          wp_was_busy;         /* to repaint once the new wallpaper is in */
    /* network test */
    volatile int net_busy;
    char         net_result[160];
    /* the time shown, to repaint each second */
    uint64_t     last_sec;

    /* Souris: the double-click test area */
    uint64_t     dbl_last_ms;
    int          dbl_ok;              /* the last two clicks were a double click */
    /* Écran et veille: the firmware's modes, read once */
    struct farfa_mode modes[ST_MODES];
    int          nmodes;              /* -1: not read yet */
    char         res_msg[160];
    /* Comptes */
    app_field_t  name_field;
    int          pw_focus;            /* 0 none, 1 old, 2 new, 3 confirm */
    struct pw_field pw[3];
    int          has_pw;              /* -1: not asked yet */
    char         acc_msg[160];
    int          acc_err;
    volatile int pw_busy;
    /* Mises à jour */
    volatile int upd_busy;
    int          upd_state;           /* 0 not checked, 1 up to date, 2 newer, 3 error */
    char         upd_msg[200];
    char         upd_url[200];
    /* Son */
    volatile int snd_busy;            /* the test sound plays */
    /* Applications par défaut */
    int          def_view;            /* 0 the list, 1 one application, 2 every type */
    int          def_app;             /* the application of view 1 */
    int          def_open;            /* 1 + the type whose choices are shown; 0 none */
    app_field_t  def_field;           /* a type to find */
    char         def_msg[120];
};

/* settings.c */
#define zone         st_zone
#define u64s         st_u64s
#define cat          st_cat
#define row          st_row
#define button       st_button
#define radio        st_radio
#define section      st_section
#define button_w     st_button_w
#define button_r     st_button_r
#define setting_card st_setting_card
#define put_ref      st_put_ref
void    zone(struct settings *st, int32_t x, int32_t y, int32_t w, int32_t h, int id);
void    u64s(uint64_t v, char *o);
void    cat(char *out, uint32_t cap, const char *s);
void    row(app_canvas_t *c, int32_t x, int32_t y, int32_t w, const char *label, const char *value);
void    button(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, const char *label,
               int id, int primary, int enabled);
void    radio(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w, const char *label,
              int on, int id);
void    section(app_canvas_t *c, int32_t x, int32_t y, const char *t);
int32_t button_w(const char *label);
int32_t button_r(struct settings *st, app_canvas_t *c, int32_t xr, int32_t y, const char *label,
                 int id, int primary, int enabled);
int32_t setting_card(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int icon,
                     const char *title, const char *desc, int32_t right_w);
void    put_ref(struct settings *st);

/* settings_pages.c: the pages Souris, Écran et veille, Accessibilité,
 * Comptes and Mises à jour, the Formats part of Date, heure et région, and
 * what their zones do. */
int32_t page_mouse(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int32_t page_display(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int32_t page_access(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int32_t page_account(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int32_t page_update(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int32_t page_sound(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int32_t region_part(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
/* settings_defapps.c: Applications > Applications par défaut */
int32_t page_defapps(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w);
int     defapps_click(struct settings *st, int id);   /* 1 if the zone was its own */
int     defapps_key(struct settings *st, const appkey_t *k);
void    defapps_reset_view(struct settings *st);
/* 1 if the zone was one of these pages'. */
int     pages_click(struct settings *st, int id);
/* A key for the Comptes fields: 1 if used. */
int     pages_key(struct settings *st, const appkey_t *k);
/* Draw the account's round picture (its colour and initial) at x, y. */
void    account_picture(app_canvas_t *c, int32_t x, int32_t y, int32_t size);
void    account_name(char *out, uint32_t cap);
/* The text sizes offered (settings.c), and their cycling in Personnalisation
 * and Accessibilité. */
extern const int txt_scales[4];
extern const char *const txt_scale_labels[4];
void    text_scale_next(void);
