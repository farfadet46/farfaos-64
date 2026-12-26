/* ============================================================================
 * flyouts.c -- what opens from the tray
 *
 *   - quick settings: the network, Ne pas déranger, high contrast, the
 *     keyboard, the volume, the lock;
 *   - the notification centre: the list, and a calendar;
 *   - the cards of new notifications, at the bottom right for a few seconds;
 *   - the volume shown while the keyboard's sound keys change it.
 * ============================================================================ */

#include "shell_int.h"
#include "desktop/journal.h"
#include "desktop/lock_screen.h"
#include "desktop/notify.h"
#include "desktop/remote_app.h"
#include "kernel/audio.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/net/net.h"

#define MARGIN   12
#define QUICK_W  356
#define QUICK_H  332
#define CENTRE_W 372
#define CAL_H    336
#define CARD_W   364
#define CARD_H   108
#define CARD_MS  6000
#define SLIDE_MS 180
#define NOTE_H   100                   /* one notification in the centre */
#define NOTE_Y   56

static int s_which;                    /* FLY_* */
static int s_hover = -1;

/* hit codes */
enum {
    F_TILE = 1,                        /* + tile */
    F_MUTE = 20, F_SLIDER, F_GEAR, F_PREV, F_NEXT, F_TODAY, F_CLEAR, F_QUIET, F_DATE,
    F_NOTE = 100,                      /* + index: the notification */
    F_NOTEX = 200,                     /* + index: its cross */
};

int fly_which(void) { return s_which; }

static int32_t bar_y(void) { return (int32_t)fb_get_height() - TASKBAR_HEIGHT; }

static int32_t fly_w(void) { return s_which == FLY_QUICK ? QUICK_W : CENTRE_W; }
static int32_t fly_h(void)
{
    if (s_which == FLY_QUICK) return QUICK_H;
    int32_t n = notify_count(), h = NOTE_Y + (n > 1 ? n : 1) * NOTE_H + 4 + CAL_H, max = bar_y() - 2 * MARGIN;
    if (max > 860) max = 860;
    return h > max ? max : h;
}
static int32_t fly_x(void) { return (int32_t)fb_get_width() - MARGIN - fly_w(); }
static int32_t fly_y(void) { return bar_y() - MARGIN - fly_h(); }

int fly_inside(int32_t mx, int32_t my)
{
    return s_which && mx >= fly_x() && mx < fly_x() + fly_w() && my >= fly_y() && my < fly_y() + fly_h();
}

/* --------------------------------------------------------------- the sound */

static uint64_t s_osd_until;           /* the volume display goes then; 0: none */

system_icon_t fly_volume_icon(void)
{
    uint32_t v = audio_volume();
    if (!audio_present() || audio_muted()) return ICON_SPEAKER_MUTE;
    return v == 0 ? ICON_SPEAKER_0 : v < 50 ? ICON_SPEAKER_1 : ICON_SPEAKER_2;
}

static void volume_save(void)
{
    farfa_set_dword("Volume", audio_volume());
    farfa_set_dword("Muted", audio_muted() ? 1 : 0);
}

void fly_volume_step(int delta)
{
    int v = (int)audio_volume() + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    audio_set_volume((uint32_t)v, delta ? 0 : !audio_muted());
    if (s_which != FLY_QUICK) s_osd_until = app_now_ms() + 1600;
    wm_mark_dirty();                   /* kept when the display goes (fly_tick) */
    if (s_which == FLY_QUICK) volume_save();
}

static void slider(app_canvas_t *c, int32_t x, int32_t cy, int32_t w, int hot)
{
    int32_t p = (int32_t)audio_volume() * w / 100;
    uint32_t on = audio_present() && !audio_muted() ? AW_ACCENT : 0xFF8A8A8Au;
    app_round(c, x, cy - 2, w, 4, 2, 0x50FFFFFFu);
    app_round(c, x, cy - 2, p, 4, 2, on);
    app_round(c, x + p - 9, cy - 9, 18, 18, 9, 0xFF454545u);
    int r = hot ? 7 : 5;
    app_round(c, x + p - r, cy - r, 2 * r, 2 * r, (uint32_t)r, on);
}

/* ---------------------------------------------------------- quick settings */

enum { T_NET, T_QUIET, T_CONTRAST, T_KEYB, T_DESKTOP, T_LOCK, T_COUNT };
#define TILE_W 98
#define TILE_H 50
#define TILE_X(i) (20 + ((i) % 3) * (TILE_W + 11))
#define TILE_Y(i) (20 + ((i) / 3) * 92)
#define SL_Y    234
#define SL_X    60
#define SL_W    (QUICK_W - SL_X - 66)
#define FOOT_Y  (QUICK_H - 52)

static int s_dragging;                 /* the volume follows the pointer */

static void draw_quick(app_canvas_t *c)
{
    int fr = keyboard_get_layout() == KB_LAYOUT_FR;
    const struct { const char *label; system_icon_t icon; int on; } t[T_COUNT] = {
        [T_NET]      = { net_cfg.configured ? "R\xc3\xa9seau" : "Pas de r\xc3\xa9seau",
                         net_cfg.configured ? ICON_GLOBE : ICON_GLOBE_OFF, net_cfg.configured },
        [T_QUIET]    = { "Ne pas d\xc3\xa9ranger", ICON_ALERT_SNOOZE, notify_quiet() },
        [T_CONTRAST] = { "Contraste \xc3\xa9lev\xc3\xa9", ICON_CONTRAST, aw_prefs.contrast },
        [T_KEYB]     = { fr ? "Fran\xc3\xa7" "ais" : "Am\xc3\xa9ricain", ICON_KEYBOARD, 0 },
        [T_DESKTOP]  = { "Bureau", ICON_DESKTOP, 0 },
        [T_LOCK]     = { "Verrouiller", ICON_LOCK, 0 },
    };
    for (int i = 0; i < T_COUNT; i++) {
        int32_t x = TILE_X(i), y = TILE_Y(i);
        app_round(c, x, y, TILE_W, TILE_H, 7, t[i].on ? AW_ACCENT : 0x1EFFFFFFu);
        if (s_hover == F_TILE + i) app_round(c, x, y, TILE_W, TILE_H, 7, 0x20FFFFFFu);
        sh_glyph(c, t[i].icon, 20, x + TILE_W / 2, y + TILE_H / 2, t[i].on ? 0xFF101820u : AW_TEXT);
        int32_t w = app_text_w(t[i].label, 12, 0);
        if (w > TILE_W + 8) app_text_fit(c, x - 4, y + TILE_H + 8, TILE_W + 8, t[i].label, 12, 0, AW_TEXT);
        else sh_text_center(c, x + TILE_W / 2, y + TILE_H + 8, t[i].label, 12, 0, AW_TEXT);
    }

    char v[64];
    if (s_hover == F_MUTE) app_round(c, 18, SL_Y - 18, 36, 36, 6, AW_HOVER);
    sh_glyph(c, fly_volume_icon(), 20, 36, SL_Y, AW_TEXT);
    slider(c, SL_X, SL_Y, SL_W, s_dragging || s_hover == F_SLIDER);
    snprintf(v, sizeof v, "%u", audio_volume());
    app_text(c, QUICK_W - 24 - app_text_w(v, 14, 0), SL_Y - app_text_h(14, 0) / 2, v, 14, 0, AW_TEXT);

    app_fill(c, 0, FOOT_Y, QUICK_W, QUICK_H - FOOT_Y, 0x40000000u);
    app_fill(c, 0, FOOT_Y, QUICK_W, 1, AW_BORDER);
    const uint8_t *a = (const uint8_t *)&net_cfg.ip;
    if (!audio_present()) strlcpy(v, "Aucune sortie audio d\xc3\xa9tect\xc3\xa9" "e", sizeof v);
    else if (net_cfg.configured) snprintf(v, sizeof v, "Connect\xc3\xa9, adresse %u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    else strlcpy(v, "Pas de connexion", sizeof v);
    app_text_fit(c, 20, FOOT_Y + 18, QUICK_W - 80, v, 12, 0, AW_TEXT2);
    if (s_hover == F_GEAR) app_round(c, QUICK_W - 52, FOOT_Y + 8, 36, 36, 6, AW_HOVER);
    sh_glyph(c, ICON_SETTINGS, 18, QUICK_W - 34, FOOT_Y + 26, AW_TEXT);
}

static int hit_quick(int32_t x, int32_t y)
{
    for (int i = 0; i < T_COUNT; i++)
        if (x >= TILE_X(i) && x < TILE_X(i) + TILE_W && y >= TILE_Y(i) && y < TILE_Y(i) + TILE_H) return F_TILE + i;
    if (y >= SL_Y - 18 && y < SL_Y + 18) {
        if (x >= 18 && x < 54) return F_MUTE;
        if (x >= SL_X - 8 && x < SL_X + SL_W + 8) return F_SLIDER;
    }
    return y >= FOOT_Y && x >= QUICK_W - 52 ? F_GEAR : -1;
}

static void slider_to(int32_t x)
{
    int32_t v = (x - SL_X) * 100 / SL_W;
    audio_set_volume((uint32_t)(v < 0 ? 0 : v > 100 ? 100 : v), 0);
    wm_mark_dirty();
}

static void tile(int i)
{
    switch (i) {
    case T_NET: fly_close(); settings_open(SETP_NETWORK); break;
    case T_QUIET: notify_set_quiet(!notify_quiet()); break;
    case T_CONTRAST:
        farfa_set_dword("HighContrast", !aw_prefs.contrast);
        farfa_prefs_apply();
        remote_app_ui_changed();                       /* every program draws again */
        for (int k = 0; k < WM_MAX_WINDOWS; k++) if (appwin_is_app(k)) appwin_invalidate(k);
        break;
    case T_KEYB: {
        int k = keyboard_get_layout() == KB_LAYOUT_FR ? KB_LAYOUT_US : KB_LAYOUT_FR;
        keyboard_set_layout(k);
        farfa_set_dword("KeyboardLayout", (uint32_t)k);
        break;
    }
    case T_DESKTOP: fly_close(); sh_show_desktop(); break;
    case T_LOCK:
        fly_close();
        if (lock_has_password()) (void)lock_now();
        else {
            notify_post_page(FI_USER, "Comptes", "Aucun mot de passe",
                             "Choisissez-en un dans Comptes pour pouvoir verrouiller.", SETP_ACCOUNT);
        }
        break;
    default: break;
    }
}

/* ----------------------------------------------------- notification centre */

static int s_cal_y, s_cal_m;           /* the month shown */
static int s_note_scroll;              /* first notification shown */

static const char *const s_months[12] = {
    "janvier", "f\xc3\xa9vrier", "mars", "avril", "mai", "juin", "juillet", "ao\xc3\xbbt", "septembre", "octobre",
    "novembre", ("d\xc3\xa9" "cembre")
};
static const char *const s_days[7] = { "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi", "dimanche" };

static int32_t cal_y(void) { return fly_h() - CAL_H; }
static int notes_fit(void) { return (cal_y() - NOTE_Y - 4) / NOTE_H; }

static void month_step(int d)
{
    s_cal_m += d;
    if (s_cal_m < 1) { s_cal_m = 12; s_cal_y--; }
    if (s_cal_m > 12) { s_cal_m = 1; s_cal_y++; }
    if (s_cal_y < 1970) { s_cal_y = 1970; s_cal_m = 1; }
    wm_mark_dirty();
}

static void draw_calendar(app_canvas_t *c, int32_t y)
{
    struct sh_time t;
    char v[64];
    sh_now(&t);
    app_fill(c, 0, y, CENTRE_W, CAL_H, 0x30000000u);
    app_fill(c, 0, y, CENTRE_W, 1, AW_BORDER);
    snprintf(v, sizeof v, "%s %u%s %s", s_days[t.weekday], (uint32_t)t.day,
             t.day == 1 ? "er" : "", s_months[t.month - 1]);
    if (s_hover == F_TODAY) app_round(c, 12, y + 8, app_text_w(v, 14, 0) + 16, 30, 5, AW_HOVER);
    app_text(c, 20, y + 14, v, 14, 0, AW_TEXT);
    if (s_hover == F_DATE) app_round(c, CENTRE_W - 50, y + 6, 34, 34, 6, AW_HOVER);
    sh_glyph(c, ICON_SETTINGS, 16, CENTRE_W - 33, y + 23, AW_TEXT2);
    app_fill(c, 0, y + 46, CENTRE_W, 1, AW_BORDER);

    snprintf(v, sizeof v, "%s %u", s_months[s_cal_m - 1], (uint32_t)s_cal_y);
    app_text(c, 20, y + 60, v, 14, AF_BOLD, AW_TEXT);
    if (s_hover == F_PREV) app_round(c, CENTRE_W - 86, y + 53, 32, 30, 5, AW_HOVER);
    if (s_hover == F_NEXT) app_round(c, CENTRE_W - 50, y + 53, 32, 30, 5, AW_HOVER);
    sh_glyph(c, ICON_CHEVRON_UP, 16, CENTRE_W - 70, y + 68, AW_TEXT);
    sh_glyph(c, ICON_CHEVRON_DOWN, 16, CENTRE_W - 34, y + 68, AW_TEXT);

    static const char *const dn[7] = { "lu", "ma", "me", "je", "ve", "sa", "di" };
    int32_t cw = (CENTRE_W - 24) / 7;
    for (int i = 0; i < 7; i++) sh_text_center(c, 12 + cw * i + cw / 2, y + 94, dn[i], 12, AF_BOLD, AW_TEXT2);
    int first = sh_weekday(s_cal_y, s_cal_m, 1), n = sh_month_days(s_cal_y, s_cal_m);
    int pm = s_cal_m == 1 ? 12 : s_cal_m - 1, pn = sh_month_days(s_cal_m == 1 ? s_cal_y - 1 : s_cal_y, pm);
    for (int i = 0; i < 42; i++) {
        int d = i - first + 1, in = d >= 1 && d <= n;
        int32_t cx = 12 + cw * (i % 7) + cw / 2, cy = y + 134 + i / 7 * 35;
        int today = in && d == t.day && s_cal_m == t.month && s_cal_y == t.year;
        if (d < 1) d += pn;
        else if (d > n) d -= n;
        snprintf(v, sizeof v, "%u", (uint32_t)d);
        if (today) app_round(c, cx - 15, cy - 15, 30, 30, 15, AW_ACCENT);
        sh_text_center(c, cx, cy - app_text_h(14, 0) / 2, v, 14, today ? AF_BOLD : 0,
                       today ? 0xFF101820u : in ? AW_TEXT : 0xFF707070u);
    }
}

/* At most two lines, cut at a space; the second ends with an ellipsis when
 * there is more. */
static void two_lines(app_canvas_t *c, int32_t x, int32_t y, int32_t w, const char *s, int size, uint32_t color)
{
    char a[200];
    int cut = 0;
    if (app_text_w(s, size, 0) <= w) { app_text(c, x, y, s, size, 0, color); return; }
    strlcpy(a, s, sizeof a);
    for (int i = 0; a[i]; i++) {
        if (a[i] != ' ') continue;
        a[i] = 0;
        int fits = app_text_w(a, size, 0) <= w;
        a[i] = ' ';
        if (!fits) break;
        cut = i;
    }
    if (!cut) { app_text_fit(c, x, y, w, s, size, 0, color); return; }
    a[cut] = 0;
    app_text(c, x, y, a, size, 0, color);
    app_text_fit(c, x, y + app_text_h(size, 0) + 1, w, a + cut + 1, size, 0, color);
}

/* What one notification says: in the centre and on a card. */
static void draw_note(app_canvas_t *c, int32_t x, int32_t y, int32_t w, const struct notification *n, int cross)
{
    char a[32];
    app_icon_farfa(c, n->icon, 16, x + 12, y + 10);
    sh_ago(n->when_ms, a, sizeof a);
    int32_t aw = app_text_w(a, 11, 0);
    app_text_fit(c, x + 36, y + 10, w - aw - 84, n->app, 12, 0, AW_TEXT2);
    app_text(c, x + w - 34 - aw, y + 11, a, 11, 0, AW_TEXT3);
    sh_glyph(c, ICON_CLOSE, 12, x + w - 18, y + 18, cross ? AW_TEXT : AW_TEXT3);
    app_text_fit(c, x + 12, y + 32, w - 24, n->title, 14, AF_BOLD, AW_TEXT);
    two_lines(c, x + 12, y + 54, w - 24, n->text, 12, AW_TEXT2);
}

static void draw_centre(app_canvas_t *c)
{
    int n = notify_count(), fit = notes_fit();
    app_text(c, 20, 20, "Notifications", 16, AF_BOLD, AW_TEXT);
    if (s_hover == F_QUIET) app_round(c, CENTRE_W - 50, 12, 34, 34, 6, AW_HOVER);
    sh_glyph(c, notify_quiet() ? ICON_ALERT_SNOOZE : ICON_ALERT, 18, CENTRE_W - 33, 29,
             notify_quiet() ? AW_ACCENT : AW_TEXT);
    if (n) {
        const char *l = "Tout effacer";
        int32_t w = app_text_w(l, 12, 0) + 20;
        app_round(c, CENTRE_W - 58 - w, 16, w, 26, 5, s_hover == F_CLEAR ? 0x30FFFFFFu : 0x18FFFFFFu);
        app_text(c, CENTRE_W - 48 - w, 22, l, 12, 0, AW_TEXT);
    } else {
        const char *l = notify_quiet() ? "Ne pas d\xc3\xa9ranger est activ\xc3\xa9" : "Aucune nouvelle notification";
        sh_text_center(c, CENTRE_W / 2, (NOTE_Y + cal_y()) / 2 - 8, l, 13, 0, AW_TEXT3);
    }
    static struct notification t;
    for (int i = 0; i < fit && notify_get(s_note_scroll + i, &t); i++) {
        int32_t y = NOTE_Y + i * NOTE_H;
        int hot = s_hover == F_NOTE + s_note_scroll + i, x = s_hover == F_NOTEX + s_note_scroll + i;
        app_round(c, 12, y, CENTRE_W - 24, NOTE_H - 8, 7, hot && t.act ? 0x2CFFFFFFu : 0x18FFFFFFu);
        draw_note(c, 12, y, CENTRE_W - 24, &t, x);
    }
    if (n > fit && fit > 0) {
        int32_t h = fit * NOTE_H - 8, th = h * fit / n;
        app_round(c, CENTRE_W - 8, NOTE_Y + (h - th) * s_note_scroll / (n - fit), 4, th, 2, 0x60FFFFFFu);
    }
    draw_calendar(c, cal_y());
}

static int hit_centre(int32_t x, int32_t y)
{
    int32_t cy = y - cal_y();
    if (cy >= 0) {
        if (cy < 46) return x >= CENTRE_W - 50 ? F_DATE : x < CENTRE_W - 60 ? F_TODAY : -1;
        if (cy >= 53 && cy < 83 && x >= CENTRE_W - 86) return x < CENTRE_W - 52 ? F_PREV : F_NEXT;
        return -1;
    }
    if (y < 48) {
        if (x >= CENTRE_W - 50) return F_QUIET;
        int32_t w = app_text_w("Tout effacer", 12, 0) + 20;
        return notify_count() && x >= CENTRE_W - 58 - w && x < CENTRE_W - 58 && y >= 14 ? F_CLEAR : -1;
    }
    int i = (y - NOTE_Y) / NOTE_H;
    if (y < NOTE_Y || i >= notes_fit() || (y - NOTE_Y) % NOTE_H >= NOTE_H - 8) return -1;
    if (x < 12 || x >= CENTRE_W - 12) return -1;
    if (s_note_scroll + i >= notify_count()) return -1;
    return (x >= CENTRE_W - 48 && (y - NOTE_Y) % NOTE_H < 32 ? F_NOTEX : F_NOTE) + s_note_scroll + i;
}

static void note_open(const struct notification *n)
{
    switch (n->act) {
    case NACT_OPEN: shell_open_path(n->path, 0); break;
    case NACT_FOLDER: explorer_open(n->path); break;
    case NACT_SETTINGS: settings_open(n->page); break;
    case NACT_JOURNAL: journal_open(NULL); break;
    default: return;
    }
}

static void clamp_notes(void)
{
    int max = notify_count() - notes_fit();
    if (s_note_scroll > max) s_note_scroll = max;
    if (s_note_scroll < 0) s_note_scroll = 0;
}

/* ------------------------------------------------------- opening, input */

static struct { uint32_t id; uint64_t born; } s_cards[3];
static int s_ncards, s_card_hover = -1, s_card_cross;

void fly_open(int which)
{
    if (s_which == which) { fly_close(); return; }
    fly_close();
    s_which = which;
    s_hover = -1;
    s_note_scroll = 0;
    s_osd_until = 0;
    if (which == FLY_CENTRE) {
        struct sh_time t;
        sh_now(&t);
        s_cal_y = t.year;
        s_cal_m = t.month;
        s_ncards = 0;
        notify_read_all();
    }
    wm_mark_dirty();
}

void fly_close(void)
{
    if (!s_which) return;
    if (s_which == FLY_CENTRE) notify_read_all();
    s_which = FLY_NONE;
    s_dragging = 0;
    wm_mark_dirty();
}

void fly_click(int32_t mx, int32_t my)
{
    int32_t x = mx - fly_x(), y = my - fly_y();
    int h = s_which == FLY_QUICK ? hit_quick(x, y) : hit_centre(x, y);
    static struct notification n;
    wm_mark_dirty();
    if (h >= F_NOTEX) {
        if (notify_get(h - F_NOTEX, &n)) notify_remove(n.id);
        clamp_notes();
        return;
    }
    if (h >= F_NOTE) {
        if (notify_get(h - F_NOTE, &n) && n.act) { notify_remove(n.id); fly_close(); note_open(&n); }
        return;
    }
    if (h >= F_TILE && h < F_TILE + T_COUNT) { tile(h - F_TILE); return; }
    switch (h) {
    case F_MUTE: audio_set_volume(audio_volume(), !audio_muted()); volume_save(); break;
    case F_SLIDER: s_dragging = 1; slider_to(x); break;
    case F_GEAR: fly_close(); settings_open(-1); break;
    case F_PREV: month_step(-1); break;
    case F_NEXT: month_step(1); break;
    case F_TODAY: { struct sh_time t; sh_now(&t); s_cal_y = t.year; s_cal_m = t.month; break; }
    case F_DATE: fly_close(); settings_open(SETP_TIME); break;
    case F_CLEAR: notify_clear(); s_note_scroll = 0; break;
    case F_QUIET: notify_set_quiet(!notify_quiet()); break;
    default: break;
    }
}

int fly_drag(int32_t mx, int32_t my, int held)
{
    (void)my;
    if (!s_dragging) return 0;
    if (held) { slider_to(mx - fly_x()); return 1; }
    s_dragging = 0;
    volume_save();
    wm_mark_dirty();
    return 1;
}

void fly_hover(int32_t mx, int32_t my, cursor_shape_t *shape)
{
    int32_t x = mx - fly_x(), y = my - fly_y();
    int h = !fly_inside(mx, my) ? -1 : s_which == FLY_QUICK ? hit_quick(x, y) : hit_centre(x, y);
    if (h != s_hover) { s_hover = h; wm_mark_dirty(); }
    if (h >= 0) *shape = CURSOR_HAND;
}

int fly_wheel(int32_t mx, int32_t my, int32_t notches)
{
    (void)mx;
    if (s_which == FLY_QUICK) { fly_volume_step(-5 * notches); return 1; }
    if (my - fly_y() >= cal_y()) { month_step(notches > 0 ? 1 : -1); return 1; }
    s_note_scroll += notches;
    clamp_notes();
    wm_mark_dirty();
    return 1;
}

int fly_key(const appkey_t *k)
{
    int up = k->code == AK_UP || k->code == AK_RIGHT, down = k->code == AK_DOWN || k->code == AK_LEFT;
    if (k->code == AK_ESC) { fly_close(); return 1; }
    if (s_which == FLY_QUICK && (up || down)) { fly_volume_step(up ? 5 : -5); return 1; }
    if (s_which == FLY_CENTRE && (k->code == AK_PGUP || k->code == AK_PGDN)) {
        month_step(k->code == AK_PGDN ? 1 : -1);
        return 1;
    }
    fly_close();
    return 0;                          /* a key for the window behind */
}

void fly_draw(void)
{
    app_canvas_t c;
    if (!s_which) { desktop_release_glass(GLASS_FLYOUT); return; }
    if (s_which == FLY_CENTRE) { clamp_notes(); notify_read_all(); }
    if (sh_panel_begin(GLASS_FLYOUT, fly_x(), fly_y(), fly_w(), fly_h(), &c)) return;
    if (s_which == FLY_QUICK) draw_quick(&c);
    else draw_centre(&c);
    sh_panel_end();
}

/* ------------------------------------------------------- cards and volume */

static int32_t card_y(int i) { return bar_y() - MARGIN - (i + 1) * CARD_H - i * 8; }

static int card_at(int32_t mx, int32_t my)
{
    int32_t x = (int32_t)fb_get_width() - MARGIN - CARD_W;
    if (s_which || sm_is_open()) return -1;
    for (int i = 0; i < s_ncards; i++)
        if (mx >= x && mx < x + CARD_W && my >= card_y(i) && my < card_y(i) + CARD_H) return i;
    return -1;
}

static void card_drop(int i)
{
    for (; i + 1 < s_ncards; i++) s_cards[i] = s_cards[i + 1];
    s_ncards--;
    wm_mark_dirty();
}

int fly_card_hover(int32_t mx, int32_t my)
{
    int i = card_at(mx, my);
    int cross = i >= 0 && mx >= (int32_t)fb_get_width() - MARGIN - 36 && my < card_y(i) + 34;
    if (i != s_card_hover || cross != s_card_cross) {
        s_card_hover = i;
        s_card_cross = cross;
        wm_mark_dirty();
    }
    return i >= 0;
}

int fly_card_click(int32_t mx, int32_t my)
{
    int i = card_at(mx, my);
    static struct notification n;
    if (i < 0) return 0;
    int cross = mx >= (int32_t)fb_get_width() - MARGIN - 36 && my < card_y(i) + 34;
    int found = notify_find(s_cards[i].id, &n);
    card_drop(i);
    if (cross || !found) return 1;     /* it stays in the centre */
    if (n.act) { notify_remove(n.id); note_open(&n); }
    else fly_open(FLY_CENTRE);
    return 1;
}

void fly_draw_cards(void)
{
    app_canvas_t c = sh_screen();
    static struct notification n;
    int32_t sw = (int32_t)c.w;
    if (!s_which && !sm_is_open())
        for (int i = 0; i < s_ncards; i++) {
            if (!notify_find(s_cards[i].id, &n)) continue;
            uint64_t age = app_now_ms() - s_cards[i].born;
            int32_t left = age < SLIDE_MS ? (int32_t)(SLIDE_MS - age) : 0;
            int32_t x = sw - MARGIN - CARD_W + (CARD_W + MARGIN) * left / SLIDE_MS * left / SLIDE_MS, y = card_y(i);
            app_round(&c, x - 1, y + 2, CARD_W + 2, CARD_H + 2, 10, 0x50000000u);
            app_round(&c, x - 1, y - 1, CARD_W + 2, CARD_H + 2, 10, 0xFF4A4A4Eu);
            app_round(&c, x, y, CARD_W, CARD_H, 9, i == s_card_hover ? 0xFF343438u : 0xFF29292Du);
            draw_note(&c, x + 4, y + 4, CARD_W - 8, &n, i == s_card_hover && s_card_cross);
        }
    if (s_osd_until) {
        int32_t w = 260, h = 48, x = (sw - w) / 2, y = bar_y() - 24 - h;
        char v[8];
        app_round(&c, x - 1, y - 1, w + 2, h + 2, 10, 0xFF4A4A4Eu);
        app_round(&c, x, y, w, h, 9, 0xFF29292Du);
        sh_glyph(&c, fly_volume_icon(), 20, x + 26, y + h / 2, AW_TEXT);
        slider(&c, x + 52, y + h / 2, w - 112, 0);
        snprintf(v, sizeof v, "%u", audio_volume());
        app_text(&c, x + w - 18 - app_text_w(v, 14, 0), y + h / 2 - app_text_h(14, 0) / 2, v, 14, 0, AW_TEXT);
    }
}

void fly_tick(void)
{
    static struct notification n;
    uint64_t now = app_now_ms();
    if (s_osd_until && now >= s_osd_until) {
        s_osd_until = 0;
        volume_save();
        wm_mark_dirty();
    }
    for (int i = 0; i < s_ncards; i++) {
        if (now - s_cards[i].born < SLIDE_MS + 60) wm_mark_dirty();
        if (i == s_card_hover && now - s_cards[i].born > SLIDE_MS + 60)
            s_cards[i].born = now - SLIDE_MS - 61;          /* under the pointer: it waits */
        if (now - s_cards[i].born >= CARD_MS) card_drop(i--);
    }
    if (s_which == FLY_CENTRE || notify_quiet()) {
        while (notify_next_card(&n)) wm_mark_dirty();       /* seen there, or not wanted */
        return;
    }
    while (s_ncards < 3 && notify_next_card(&n)) {
        s_cards[s_ncards].id = n.id;
        s_cards[s_ncards++].born = now;
        wm_mark_dirty();
    }
}
