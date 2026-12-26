/* ============================================================================
 * appwin.c -- FarfaOS application windows: registry, input routing, drawing
 * kit and one-line text field. See include/desktop/appwin.h.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "desktop/farfa_icons.h"
#include "desktop/clipboard.h"
#include "desktop/farfa_settings.h"
#include "kernel/time.h"
#include "kernel/mm/heap.h"
#include "font_mgr.h"
#include "kernel/timer.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"
#ifndef FARFA_USER
#include "desktop/remote_app.h"
#else
#include "desktop/farfa_abi.h"
#include "farfa_sys.h"
void wm_client_painted(int h);
void wm_kind_hint(int h, int kind);
#endif

struct appwin_slot {
    int                  used;
    int                  handle;
    uint32_t             gen;
    const appwin_ops_t  *ops;
    void                *ctx;
    int                  dirty;
    uint32_t             last_w, last_h;  /* client size at the last paint */
    int                  kind;            /* APPK_* */
    int                  was_focused;
    /* menu bar */
    int                  mb_n;            /* 0: none */
    app_menubar_entry_t  mb[APP_MENUBAR_MAX];
    int32_t              mb_x[APP_MENUBAR_MAX], mb_w[APP_MENUBAR_MAX];
    int                  mb_open;         /* open menu, -1 none */
    int                  mb_hot;          /* title under the pointer, -1 none */
    int                  mb_capture;      /* a press began in the content: it gets the drag */
    uint8_t              mb_prev;         /* buttons at the last mouse event */
    app_menu_t           mb_menu;
};

static struct appwin_slot slots[APPWIN_MAX];
static DEFINE_SPINLOCK(aw_lock);

uint64_t app_now_ms(void) { return uptime_ns() / 1000000ull; }

uint32_t aw_accent = 0xFF4CC2FFu;

static const struct aw_palette aw_dark = {
    .bg = 0xFF202020u, .side = 0xFF1B1B1Bu, .card = 0xFF2B2B2Bu, .field = 0xFF1F1F1Fu,
    .text = 0xFFFFFFFFu, .text2 = 0xFFDADADAu, .text3 = 0xFFB0B0B0u, .link = 0xFF7FD0FFu,
    .border = 0x24FFFFFFu, .hover = 0x14FFFFFFu, .press = 0x22FFFFFFu,
};
/* High contrast: black backgrounds, white text, borders that show. */
static const struct aw_palette aw_high = {
    .bg = 0xFF000000u, .side = 0xFF000000u, .card = 0xFF000000u, .field = 0xFF000000u,
    .text = 0xFFFFFFFFu, .text2 = 0xFFFFFFFFu, .text3 = 0xFFFFFF66u, .link = 0xFF66FFFFu,
    .border = 0xFFFFFFFFu, .hover = 0x40FFFFFFu, .press = 0x60FFFFFFu,
};
struct aw_palette aw_pal = {
    .bg = 0xFF202020u, .side = 0xFF1B1B1Bu, .card = 0xFF2B2B2Bu, .field = 0xFF1F1F1Fu,
    .text = 0xFFFFFFFFu, .text2 = 0xFFDADADAu, .text3 = 0xFFB0B0B0u, .link = 0xFF7FD0FFu,
    .border = 0x24FFFFFFu, .hover = 0x14FFFFFFu, .press = 0x22FFFFFFu,
};
struct aw_prefs aw_prefs = { .dblclick_ms = 450, .contrast = 0, .clock_24h = 1, .date_fmt = AW_DATE_SLASH };

void aw_set_contrast(int on)
{
    aw_prefs.contrast = on ? 1 : 0;
    aw_pal = on ? aw_high : aw_dark;
}

uint32_t app_dblclick_ms(void)
{
    uint32_t v = aw_prefs.dblclick_ms;
    return v < 200 ? 200 : v > 900 ? 900 : v;
}

static void put2(char *o, int v) { o[0] = (char)('0' + v / 10 % 10); o[1] = (char)('0' + v % 10); }

void app_fmt_date(char *out, uint32_t cap, int y, int m, int d)
{
    static const char *const wd[] = { "dim.", "lun.", "mar.", "mer.", "jeu.", "ven.", "sam." };
    static const char *const mo[] = { "janv.", "f\xc3\xa9vr.", "mars", "avr.", "mai", "juin", "juil.",
                                      "ao\xc3\xbbt", "sept.", "oct.", "nov.", "d\xc3\xa9\x63." };
    char t[40];
    if (!cap) return;
    if (m < 1 || m > 12) m = 1;
    if (d < 1 || d > 31) d = 1;
    if (y < 0 || y > 9999) y = 1970;
    switch (aw_prefs.date_fmt) {
    case AW_DATE_ISO:
        t[0] = (char)('0' + y / 1000); t[1] = (char)('0' + y / 100 % 10); put2(t + 2, y % 100);
        t[4] = '-'; put2(t + 5, m); t[7] = '-'; put2(t + 8, d); t[10] = 0;
        break;
    case AW_DATE_LONG: {
        /* the day of the week (Sakamoto) */
        static const int k[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
        int yy = m < 3 ? y - 1 : y, w = (yy + yy / 4 - yy / 100 + yy / 400 + k[m - 1] + d) % 7;
        snprintf(t, sizeof t, "%s %d %s %d", wd[w], d, mo[m - 1], y);
        break;
    }
    default:
        put2(t, d); t[2] = aw_prefs.date_fmt == AW_DATE_DOTS ? '.' : '/'; put2(t + 3, m);
        t[5] = t[2]; t[6] = (char)('0' + y / 1000); t[7] = (char)('0' + y / 100 % 10); put2(t + 8, y % 100);
        t[10] = 0;
        break;
    }
    uint32_t l = (uint32_t)strlen(t);
    if (l >= cap) l = cap - 1;
    memcpy(out, t, l);
    out[l] = 0;
}

void app_fmt_time(char *out, uint32_t cap, int hour, int minute)
{
    char t[12];
    if (!cap) return;
    hour = ((hour % 24) + 24) % 24;
    minute = ((minute % 60) + 60) % 60;
    if (aw_prefs.clock_24h) {
        put2(t, hour); t[2] = ':'; put2(t + 3, minute); t[5] = 0;
    } else {
        int h12 = hour % 12 ? hour % 12 : 12;
        snprintf(t, sizeof t, "%d:%c%c %s", h12, '0' + minute / 10, '0' + minute % 10, hour < 12 ? "AM" : "PM");
    }
    uint32_t l = (uint32_t)strlen(t);
    if (l >= cap) l = cap - 1;
    memcpy(out, t, l);
    out[l] = 0;
}

static struct appwin_slot *find(int h)
{
    if (h < 0) return NULL;
    for (int i = 0; i < APPWIN_MAX; i++)
        if (slots[i].used && slots[i].handle == h) {
            if (slots[i].gen != wm_get_window_generation(h)) return NULL;   /* reused slot */
            return &slots[i];
        }
    return NULL;
}

int appwin_attach(int h, const appwin_ops_t *ops, void *ctx)
{
    uint64_t irq;
    int ok = -1;
    spin_lock_irqsave(&aw_lock, &irq);
    for (int i = 0; i < APPWIN_MAX; i++)
        if (!slots[i].used) {
            slots[i].used = 1;
            slots[i].handle = h;
            slots[i].gen = wm_get_window_generation(h);
            slots[i].ops = ops;
            slots[i].ctx = ctx;
            slots[i].dirty = 1;
            slots[i].last_w = slots[i].last_h = 0;
            slots[i].kind = APPK_OTHER;
            slots[i].was_focused = 0;
            slots[i].mb_n = 0;
            slots[i].mb_open = slots[i].mb_hot = -1;
            slots[i].mb_capture = 0;
            slots[i].mb_prev = 0;
            slots[i].mb_menu.open = 0;
            ok = 0;
            break;
        }
    spin_unlock_irqrestore(&aw_lock, irq);
    if (!ok) wm_mark_dirty();
    return ok;
}

int appwin_is_app(int h) { return find(h) != NULL; }

int appwin_close_request(int h)
{
    struct appwin_slot *a = find(h);
    if (!a || !a->ops->close_request) return 1;
    return a->ops->close_request(h, a->ctx);
}

void appwin_set_kind(int h, int kind)
{
    struct appwin_slot *s = find(h);
    if (s) s->kind = kind;
#ifdef FARFA_USER
    wm_kind_hint(h, kind);                 /* the taskbar's icon */
#endif
}

int appwin_kind(int h)
{
    struct appwin_slot *s = find(h);
    return s ? s->kind : APPK_OTHER;
}

/* ---- recent files ---- */
static struct { char path[260]; uint64_t when; } recent[APP_RECENT_MAX];
static int nrecent;
static DEFINE_SPINLOCK(recent_lock);

#ifdef FARFA_USER
/* A program: the list is the desktop's (the Start menu shows it). */
void app_recent_add(const char *path)
{
    (void)fs_call(FOP_RECENT_ADD, (unsigned long)path, 0, 0, 0, 0);
}

int app_recent_get(int i, char *path, uint32_t cap, uint64_t *when_ms)
{
    uint64_t when = 0;
    long r = fs_call(FOP_RECENT_GET, (unsigned long)i, (unsigned long)path, cap, (unsigned long)&when, 0);
    if (when_ms) *when_ms = when;
    return r > 0;
}
#else
/* Kept in the settings store too ("Recent0" = "<Unix seconds> <path>"), so
 * the list is there again after a restart. */
static void recent_load(void)
{
    static int loaded;
    char key[12], v[200];
    if (__atomic_exchange_n(&loaded, 1, __ATOMIC_ACQ_REL)) return;
    for (uint32_t i = 0; i < APP_RECENT_MAX; i++) {
        uint64_t t = 0, irq;
        const char *p = v;
        snprintf(key, sizeof key, "Recent%u", i);
        if (!farfa_get_str(key, v, sizeof v)) break;
        while (*p >= '0' && *p <= '9') t = t * 10 + (uint64_t)(*p++ - '0');
        if (*p++ != ' ' || !*p) break;
        time_t now = time_now();
        uint64_t old = now > 0 && (uint64_t)now > t ? (uint64_t)now - t : 0;
        spin_lock_irqsave(&recent_lock, &irq);
        if (nrecent < APP_RECENT_MAX) {
            strlcpy(recent[nrecent].path, p, sizeof recent[0].path);
            recent[nrecent++].when = app_now_ms() - old * 1000;      /* may wrap: only differences count */
        }
        spin_unlock_irqrestore(&recent_lock, irq);
    }
}

static void recent_save(void)
{
    char key[12], v[300];
    for (int i = 0; i < APP_RECENT_MAX; i++) {
        uint64_t when;
        char path[260];
        v[0] = 0;
        if (app_recent_get(i, path, sizeof path, &when) && strlen(path) < 180) {
            time_t t = time_now();
            snprintf(v, sizeof v, "%llu %s", (unsigned long long)((uint64_t)t - (app_now_ms() - when) / 1000), path);
        }
        snprintf(key, sizeof key, "Recent%u", (uint32_t)i);
        farfa_set_str(key, v);
    }
}

void app_recent_forget(const char *path)
{
    uint64_t irq;
    spin_lock_irqsave(&recent_lock, &irq);
    for (int i = 0; i < nrecent; i++)
        if (!strcmp(recent[i].path, path)) {
            for (; i + 1 < nrecent; i++) recent[i] = recent[i + 1];
            nrecent--;
        }
    spin_unlock_irqrestore(&recent_lock, irq);
    recent_save();
}

void app_recent_add(const char *path)
{
    uint64_t irq;
    uint32_t n = (uint32_t)strlen(path);
    if (!n || n >= sizeof recent[0].path) return;
    recent_load();
    spin_lock_irqsave(&recent_lock, &irq);
    int i;
    for (i = 0; i < nrecent; i++) if (!strcmp(recent[i].path, path)) break;
    if (i == nrecent && nrecent < APP_RECENT_MAX) nrecent++;
    if (i >= APP_RECENT_MAX) i = APP_RECENT_MAX - 1;
    for (; i > 0; i--) recent[i] = recent[i - 1];               /* move to the front */
    memcpy(recent[0].path, path, n + 1);
    recent[0].when = app_now_ms();
    spin_unlock_irqrestore(&recent_lock, irq);
    recent_save();
}

int app_recent_get(int i, char *path, uint32_t cap, uint64_t *when_ms)
{
    uint64_t irq;
    int ok = 0;
    recent_load();
    spin_lock_irqsave(&recent_lock, &irq);
    if (i >= 0 && i < nrecent && cap) {
        uint32_t n = (uint32_t)strlen(recent[i].path);
        if (n >= cap) n = cap - 1;
        memcpy(path, recent[i].path, n);
        path[n] = 0;
        if (when_ms) *when_ms = recent[i].when;
        ok = 1;
    }
    spin_unlock_irqrestore(&recent_lock, irq);
    return ok;
}
#endif

/* ---------------------------------------------------------------- menu bar */

static int mb_top(const struct appwin_slot *s) { return s->mb_n ? APP_MENUBAR_H : 0; }

void appwin_set_menubar(int h, const app_menubar_entry_t *menus, int n)
{
    struct appwin_slot *s = find(h);
    if (!s) return;
    if (n > APP_MENUBAR_MAX) n = APP_MENUBAR_MAX;
    if (n < 0) n = 0;
    for (int i = 0; i < n; i++) s->mb[i] = menus[i];
    int32_t x = 6;
    for (int i = 0; i < n; i++) {
        s->mb_x[i] = x;
        s->mb_w[i] = app_text_w(menus[i].title, 14, 0) + 20;
        x += s->mb_w[i];
    }
    s->mb_n = n;
    s->mb_open = s->mb_hot = -1;
    s->mb_menu.open = 0;
    s->dirty = 1;
    wm_mark_dirty();
}

uint32_t appwin_client_h(int h)
{
    struct appwin_slot *s = find(h);
    uint32_t hh = wm_get_client_height(h);
    int top = s ? mb_top(s) : 0;
    return hh > (uint32_t)top ? hh - (uint32_t)top : 0;
}

static int mb_title_at(const struct appwin_slot *s, int32_t cx, int32_t cy)
{
    if (cy < 0 || cy >= APP_MENUBAR_H) return -1;
    for (int i = 0; i < s->mb_n; i++)
        if (cx >= s->mb_x[i] && cx < s->mb_x[i] + s->mb_w[i]) return i;
    return -1;
}

static void mb_close(struct appwin_slot *s)
{
    s->mb_open = -1;
    s->mb_menu.open = 0;
}

/* Open menu i; kbd: also put the highlight on its first usable item. */
static void mb_open_menu(struct appwin_slot *s, int i, int kbd)
{
    app_menu_item_t it[APP_MENU_MAX];
    int n = 0;
    if (s->ops->menu_items) n = s->ops->menu_items(s->handle, s->ctx, i, it, APP_MENU_MAX);
    if (n <= 0) { mb_close(s); return; }
    app_menu_show(&s->mb_menu, s->mb_x[i], APP_MENUBAR_H - 2, it, n,
                  (int32_t)wm_get_client_width(s->handle), (int32_t)wm_get_client_height(s->handle));
    s->mb_open = i;
    if (kbd)
        for (int k = 0; k < s->mb_menu.n; k++)
            if (s->mb_menu.it[k].enabled) { s->mb_menu.hover = k; break; }
}

void app_close_window(int h)
{
    if (appwin_close_request(h)) wm_destroy_window(h);
}

static void mb_choose(struct appwin_slot *s, int id)
{
    mb_close(s);
    if (id == APP_CMD_CLOSE) { app_close_window(s->handle); return; }
    if (id == APP_CMD_ABOUT) { settings_open(SETP_ABOUT); return; }
    if (id >= 0 && s->ops->menu_cmd) s->ops->menu_cmd(s->handle, s->ctx, id);
}

/* Draw the bar and its open menu over what the app painted (full client). */
static void mb_paint(struct appwin_slot *s)
{
    uint32_t *fb = wm_get_framebuffer(s->handle);
    uint32_t w = wm_get_client_width(s->handle), hh = wm_get_client_height(s->handle);
    app_canvas_t c;
    if (!fb || !w || !hh) return;
    gfx_surface_init(&c.s, fb, w, hh, w);
    c.w = w; c.h = hh;
    app_fill(&c, 0, 0, (int32_t)w, APP_MENUBAR_H, 0xFF1C1C1Cu);
    app_fill(&c, 0, APP_MENUBAR_H - 1, (int32_t)w, 1, AW_BORDER);
    for (int i = 0; i < s->mb_n; i++) {
        if (i == s->mb_open)
            app_round(&c, s->mb_x[i], 3, s->mb_w[i], APP_MENUBAR_H - 7, 4, AW_PRESS);
        else if (i == s->mb_hot)
            app_round(&c, s->mb_x[i], 3, s->mb_w[i], APP_MENUBAR_H - 7, 4, AW_HOVER);
        app_text(&c, s->mb_x[i] + 10, (APP_MENUBAR_H - 1 - app_text_h(14, 0)) / 2, s->mb[i].title, 14, 0,
                 AW_TEXT);
    }
    if (s->mb_open >= 0) app_menu_paint(&c, &s->mb_menu);
}

/* Mouse for a window with a menu bar. 1: used here, the app gets nothing
 * more; 0: forward to the app (coordinates still the full client's). */
static int mb_mouse(struct appwin_slot *s, int32_t cx, int32_t cy, uint8_t buttons)
{
    int pressed = (buttons & 1) && !(s->mb_prev & 1);
    int released = !(buttons & 1) && (s->mb_prev & 1);
    int t = mb_title_at(s, cx, cy);
    s->mb_prev = buttons;
    if (s->mb_open >= 0) {                          /* an open menu owns the mouse */
        if (t >= 0) {
            s->mb_hot = t;
            if (pressed && t == s->mb_open) mb_close(s);
            else if (t != s->mb_open) mb_open_menu(s, t, 0);
            appwin_invalidate(s->handle);
            return 1;
        }
        int r = app_menu_mouse(&s->mb_menu, cx, cy, pressed);
        if (r >= 0) mb_choose(s, r);
        else if (r == APP_MENU_CLOSED) mb_close(s);
        appwin_invalidate(s->handle);
        return 1;
    }
    if (s->mb_capture) {                            /* a drag that began in the content */
        if (released || !(buttons & 1)) s->mb_capture = 0;
        return 0;
    }
    int in_bar = cy >= 0 && cy < APP_MENUBAR_H && cx >= 0 && cx < (int32_t)wm_get_client_width(s->handle);
    if (t != s->mb_hot) { s->mb_hot = t; appwin_invalidate(s->handle); }
    if (in_bar) {
        if (pressed && t >= 0) { mb_open_menu(s, t, 0); appwin_invalidate(s->handle); }
        if (s->ops->mouse) s->ops->mouse(s->handle, s->ctx, -100000, -100000, 0);  /* clear its hover */
        return 1;
    }
    if (pressed) s->mb_capture = 1;
    return 0;
}

/* Keys for a window with a menu bar. 1: used. */
static int mb_key(struct appwin_slot *s, const appkey_t *k, uint16_t raw_mods)
{
    if (s->mb_open >= 0) {
        if (k->code == AK_LEFT || k->code == AK_RIGHT) {
            int i = (s->mb_open + (k->code == AK_RIGHT ? 1 : s->mb_n - 1)) % s->mb_n;
            mb_open_menu(s, i, 1);
        } else if (k->code == AK_F10) {
            mb_close(s);
        } else {
            int r = app_menu_key(&s->mb_menu, k);
            if (r >= 0) mb_choose(s, r);
            else if (r == APP_MENU_CLOSED) mb_close(s);
        }
        return 1;                                   /* the menu takes every key */
    }
    if (k->code == AK_F10 && !k->mods) { mb_open_menu(s, 0, 1); return 1; }
    /* left Alt alone + a letter (AltGr, or Ctrl+Alt, types characters) */
    if (k->code == AK_CHAR && (raw_mods & MOD_LALT) && !(raw_mods & (MOD_CTRL | MOD_RALT))) {
        char ch = k->ch;
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
        for (int i = 0; i < s->mb_n; i++)
            if (s->mb[i].key && s->mb[i].key == ch) { mb_open_menu(s, i, 1); return 1; }
    }
    return 0;
}

void appwin_invalidate(int h)
{
    struct appwin_slot *s = find(h);
    if (s) {
        __atomic_store_n(&s->dirty, 1, __ATOMIC_RELEASE);
        wm_mark_dirty();
    }
}

/* Once a second from the compositor, even when nothing else repaints: the
 * windows' tick handlers (a Lua program's seconde, a page's timers...) run
 * and invalidate what changed; a quiet second costs no frame. */
void appwin_tick_all(void)
{
    for (int i = 0; i < APPWIN_MAX; i++) {
        struct appwin_slot *s = &slots[i];
        if (!s->used || !s->ops->tick) continue;
        if (!wm_get_framebuffer(s->handle) || s->gen != wm_get_window_generation(s->handle)) continue;
        s->ops->tick(s->handle, s->ctx);
    }
}

void appwin_render_all(void)
{
#ifndef FARFA_USER
    remote_app_service();                  /* the programs' windows */
#endif
    for (int i = 0; i < APPWIN_MAX; i++) {
        struct appwin_slot *s = &slots[i];
        if (!s->used) continue;
        if (!wm_get_framebuffer(s->handle) || s->gen != wm_get_window_generation(s->handle)) continue;
        if (s->ops->tick) s->ops->tick(s->handle, s->ctx);
        /* Focus lost: the WM stops sending it moves, so clear its hover now. */
        int focused = wm_get_focused_window() == s->handle;
        if (s->was_focused && !focused && s->ops->mouse)
            s->ops->mouse(s->handle, s->ctx, -100000, -100000, 0);
        if (s->was_focused && !focused && s->mb_n && (s->mb_open >= 0 || s->mb_hot >= 0)) {
            mb_close(s);
            s->mb_hot = -1;
            s->dirty = 1;
        }
        s->was_focused = focused;
        /* A resize gives the window a new, blank buffer: repaint then too. */
        uint32_t w = wm_get_client_width(s->handle), h = wm_get_client_height(s->handle);
        int resized = w != s->last_w || h != s->last_h;
        if (__atomic_exchange_n(&s->dirty, 0, __ATOMIC_ACQ_REL) || resized) {
            s->last_w = w; s->last_h = h;
            if (s->ops->paint) s->ops->paint(s->handle, s->ctx);
            if (s->mb_n) mb_paint(s);
#ifdef FARFA_USER
            wm_client_painted(s->handle);  /* libfarfa: hand the frame over */
#endif
        }
    }
}

int appwin_handle_mouse(int h, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct appwin_slot *s = find(h);
    if (!s) return 0;
    int top = mb_top(s);
    if (top) {
        int32_t qx = cx, qy = cy;
        if (!(buttons & 1) && s->mb_open < 0) {     /* a move over another window: not ours */
            int32_t wx, wy;
            uint32_t ww, wh;
            if (wm_get_window_rect(h, &wx, &wy, &ww, &wh) == 0 &&
                wm_window_at(wx + (int32_t)WM_BORDER_WIDTH + cx, wy + (int32_t)WM_TITLEBAR_HEIGHT + cy) != h)
                qx = qy = -100000;
        }
        if (mb_mouse(s, qx, qy, buttons)) return 1;
        cy -= top;                                  /* the app's coordinates start below the bar */
    }
    /* The WM also sends moves to the focused window when the pointer is
     * outside it, or over another window. With no button held (no drag in
     * progress) the app must not see those as positions over its content:
     * hand it a point far outside, so hover effects clear. */
    if (!(buttons & 1)) {
        uint32_t w = wm_get_client_width(h), hh = appwin_client_h(h);
        int32_t mx = cx + 0, my = cy + 0;
        int32_t wx, wy;
        uint32_t ww, wh;
        int outside = cx < 0 || cy < 0 || (uint32_t)cx >= w || (uint32_t)cy >= hh;
        if (!outside && wm_get_window_rect(h, &wx, &wy, &ww, &wh) == 0) {
            mx = wx + (int32_t)WM_BORDER_WIDTH + cx;
            my = wy + (int32_t)WM_TITLEBAR_HEIGHT + top + cy;
            outside = wm_window_at(mx, my) != h;           /* covered by another window */
        }
        if (outside) { cx = -100000; cy = -100000; }
    }
    if (s->ops->mouse) s->ops->mouse(h, s->ctx, cx, cy, buttons);
    return 1;
}

appkey_t appwin_decode_key(const struct key_event *ev)
{
    appkey_t k;
    k.code = AK_NONE; k.ch = 0; k.mods = 0;
    if (!ev->pressed) return k;
    if (ev->modifiers & MOD_SHIFT) k.mods |= AK_MOD_SHIFT;
    if (ev->modifiers & MOD_CTRL) k.mods |= AK_MOD_CTRL;
    if (ev->modifiers & MOD_ALT) k.mods |= AK_MOD_ALT;
    /* The keypad shares its codes with the arrows: a digit is a digit. */
    int digit = !ev->extended && ev->ascii >= '0' && ev->ascii <= '9';
    switch (digit ? 0 : ev->scancode) {         /* set-1 make codes */
    case 0x48: k.code = AK_UP; return k;
    case 0x50: k.code = AK_DOWN; return k;
    case 0x4B: k.code = AK_LEFT; return k;
    case 0x4D: k.code = AK_RIGHT; return k;
    case 0x47: k.code = AK_HOME; return k;
    case 0x4F: k.code = AK_END; return k;
    case 0x49: k.code = AK_PGUP; return k;
    case 0x51: k.code = AK_PGDN; return k;
    case 0x53: if (ev->extended || !ev->ascii) { k.code = AK_DELETE; return k; } break;
    case 0x3F: k.code = AK_F5; return k;
    case 0x3C: if (!ev->extended) { k.code = AK_F2; return k; } break;
    case 0x3D: if (!ev->extended) { k.code = AK_F3; return k; } break;
    case 0x44: if (!ev->extended) { k.code = AK_F10; return k; } break;
    case 0x58: if (!ev->extended) { k.code = AK_F12; return k; } break;
    default: break;
    }
    if (ev->extended && !ev->ascii) return k;
    switch (ev->ascii) {
    case 0: return k;
    case '\n': case '\r': k.code = AK_ENTER; return k;
    case '\b': k.code = AK_BACKSPACE; return k;
    case 0x7F: k.code = AK_DELETE; return k;
    case '\t': k.code = AK_TAB; return k;
    case 27: k.code = AK_ESC; return k;
    default:
        k.code = AK_CHAR;
        k.ch = ev->ascii;
        return k;
    }
}

int appwin_handle_key(int h, const struct key_event *ev)
{
    struct appwin_slot *s = find(h);
    if (!s) return 0;
    if (s->ops->raw_key) return s->ops->raw_key(h, s->ctx, ev);
    appkey_t k = appwin_decode_key(ev);
    if (k.code == AK_NONE) return 1;            /* releases: consumed, nothing to do */
    if (s->mb_n && mb_key(s, &k, ev->modifiers)) { appwin_invalidate(h); return 1; }
    if (s->ops->key && s->ops->key(h, s->ctx, &k)) appwin_invalidate(h);
    return 1;
}

void appwin_handle_wheel(int32_t mx, int32_t my, int32_t notches)
{
    int h = wm_window_at(mx, my);
    struct appwin_slot *s = find(h);
    int32_t x, y;
    uint32_t w, hh;
    if (!s || !s->ops->wheel) return;
    if (wm_get_window_rect(h, &x, &y, &w, &hh) != 0) return;
    s->ops->wheel(h, s->ctx, mx - x - (int32_t)WM_BORDER_WIDTH,
                  my - y - (int32_t)WM_TITLEBAR_HEIGHT - mb_top(s), notches);
    appwin_invalidate(h);
}

void appwin_on_window_destroyed(int h)
{
    for (int i = 0; i < APPWIN_MAX; i++) {
        struct appwin_slot *s = &slots[i];
        if (!s->used || s->handle != h) continue;
        const appwin_ops_t *ops = s->ops;
        void *ctx = s->ctx;
        uint64_t irq;
        spin_lock_irqsave(&aw_lock, &irq);
        s->used = 0;
        spin_unlock_irqrestore(&aw_lock, irq);
        if (ops->destroyed) ops->destroyed(h, ctx);
    }
}

/* ------------------------------------------------------------ drawing kit */

int app_canvas(int h, app_canvas_t *c)
{
    uint32_t *fb = wm_get_framebuffer(h);
    uint32_t w = wm_get_client_width(h), hh = wm_get_client_height(h);
    struct appwin_slot *s = find(h);
    uint32_t top = s ? (uint32_t)mb_top(s) : 0u;
    if (!fb || !w || hh <= top) return -1;
    fb += (uint64_t)top * w;                    /* below the menu bar */
    hh -= top;
    gfx_surface_init(&c->s, fb, w, hh, w);
    c->w = w; c->h = hh;
    return 0;
}

int app_canvas_sub(const app_canvas_t *p, int32_t x, int32_t y, uint32_t w, uint32_t h, app_canvas_t *out)
{
    if (x < 0) { if ((int64_t)w + x <= 0) return -1; w = (uint32_t)((int64_t)w + x); x = 0; }
    if (y < 0) { if ((int64_t)h + y <= 0) return -1; h = (uint32_t)((int64_t)h + y); y = 0; }
    if ((uint32_t)x >= p->w || (uint32_t)y >= p->h) return -1;
    if ((uint32_t)x + w > p->w) w = p->w - (uint32_t)x;
    if ((uint32_t)y + h > p->h) h = p->h - (uint32_t)y;
    if (!w || !h) return -1;
    if (gfx_surface_view(&out->s, &p->s, (uint32_t)x, (uint32_t)y, w, h)) return -1;
    out->w = w; out->h = h;
    return 0;
}

void app_fill(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    if ((color >> 24) == 0xFF) gfx_fill_rect(&c->s, x, y, (uint32_t)w, (uint32_t)h, color);
    else gfx_fill_rect_alpha(&c->s, x, y, (uint32_t)w, (uint32_t)h, color);
}

void app_round(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t r, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    gfx_fill_rounded_rect(&c->s, x, y, (uint32_t)w, (uint32_t)h, r, color);
}

void app_frame(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color)
{
    app_fill(c, x, y, w, 1, color);
    app_fill(c, x, y + h - 1, w, 1, color);
    app_fill(c, x, y + 1, 1, h - 2, color);
    app_fill(c, x + w - 1, y + 1, 1, h - 2, color);
}

/* FarfaOS: global text scale (percent, 100 = stock) from
 * Parametres > Affichage. Applied here so every appwin canvas grows;
 * the terminal grid and the shell/taskbar keep their own fonts. */
static volatile int s_text_scale = 100;

void app_set_text_scale(int percent)
{
    if (percent < 50) percent = 50;
    if (percent > 300) percent = 300;
    __atomic_store_n(&s_text_scale, percent, __ATOMIC_RELEASE);
}

int app_text_scale(void)
{
    return __atomic_load_n(&s_text_scale, __ATOMIC_ACQUIRE);
}

/* bold: bit 0 = bold, bit 1 = monospace (AF_BOLD / AF_MONO). */
static ttf_font_t *font(int size, int bold)
{
    int slot = (bold & AF_MONO) ? ((bold & AF_BOLD) ? FONT_MONO_BOLD : FONT_MONO)
                                : ((bold & AF_BOLD) ? FONT_UI_BOLD : FONT_UI);
    int pct = app_text_scale();
    if (pct != 100) {
        size = size * pct / 100;
        if (size < 1) size = 1;
    }
    return ttf_get(slot, size);
}

int app_text(app_canvas_t *c, int32_t x, int32_t y, const char *s, int size, int bold, uint32_t color)
{
    ttf_font_t *f = font(size, bold);
    if (!f || !s) return 0;
    return ttf_draw_string(&c->s, f, x, y, s, color);
}

int app_text_w(const char *s, int size, int bold)
{
    ttf_font_t *f = font(size, bold);
    return (f && s) ? ttf_measure_width(f, s) : 0;
}

int app_text_h(int size, int bold)
{
    ttf_font_t *f = font(size, bold);
    return f ? ttf_line_height(f) : size + 4;
}

int app_text_fit(app_canvas_t *c, int32_t x, int32_t y, int32_t max_w, const char *s, int size,
                 int bold, uint32_t color)
{
    if (!s || max_w <= 0) return 0;
    if (app_text_w(s, size, bold) <= max_w) return app_text(c, x, y, s, size, bold, color);
    char buf[256];
    static const char ell[] = "\xe2\x80\xa6";                   /* … */
    int ew = app_text_w(ell, size, bold);
    uint32_t n = (uint32_t)strlen(s);
    if (n > sizeof buf - 4) n = sizeof buf - 4;
    while (n > 0) {
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;    /* whole characters */
        memcpy(buf, s, n);
        buf[n] = 0;
        if (app_text_w(buf, size, bold) + ew <= max_w) break;
        n--;
    }
    memcpy(buf + n, ell, sizeof ell);
    return app_text(c, x, y, buf, size, bold, color);
}

void app_icon(app_canvas_t *c, system_icon_t id, uint32_t size, int32_t x, int32_t y)
{
    icon_bitmap_t *b = icon_get(id, size);
    if (b) icon_draw(&c->s, b, x, y);
}

void app_icon_farfa(app_canvas_t *c, int id, uint32_t size, int32_t x, int32_t y)
{
    const uint32_t *px = farfa_icon(id, size);
    uint32_t n = farfa_icon_size(size);
    if (!px) return;
    for (uint32_t yy = 0; yy < n; yy++)
        for (uint32_t xx = 0; xx < n; xx++) {
            uint32_t p = px[yy * n + xx];
            if (p >> 24) gfx_blend_pixel(&c->s, x + (int32_t)xx, y + (int32_t)yy, p);
        }
}

void app_button(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, system_icon_t icon,
                const char *label, int hover, int enabled)
{
    if (hover && enabled) app_round(c, x, y, w, h, 4, AW_HOVER);
    int32_t ix = x + (label ? 8 : (w - 16) / 2);
    if ((int)icon >= 0) {
        icon_bitmap_t *b = icon_get_colored(icon, 16, enabled ? AW_TEXT : 0xFF5A5A5Au);
        if (b) icon_draw(&c->s, b, ix, y + (h - 16) / 2);
        ix += 22;
    }
    if (label) app_text(c, ix, y + (h - app_text_h(14, 0)) / 2 + 1, label, 14, 0, enabled ? AW_TEXT : 0xFF5A5A5Au);
}

/* A key character as UTF-8: ASCII as is, a French-layout byte (ISO-8859-15)
 * as two or three bytes. Returns the length (0: nothing to insert). */
uint32_t app_key_utf8(char ch, char *out)
{
    unsigned char c = (unsigned char)ch;
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0xA0) return 0;
    if (c == 0xA4) { out[0] = (char)0xE2; out[1] = (char)0x82; out[2] = (char)0xAC; return 3; } /* € */
    out[0] = (char)(0xC0 | (c >> 6));
    out[1] = (char)(0x80 | (c & 0x3F));
    return 2;
}

/* ------------------------------------------------------------ text field */

void app_field_set(app_field_t *f, const char *s)
{
    uint32_t n = (uint32_t)strlen(s);
    if (n >= APP_FIELD_MAX) n = APP_FIELD_MAX - 1;
    memcpy(f->text, s, n);
    f->text[n] = 0;
    f->len = n; f->caret = n; f->scroll_px = 0; f->select_all = 0;
    f->anchor = n; f->has_sel = 0;
}

static uint32_t prev_char(const app_field_t *f, uint32_t i)
{
    if (!i) return 0;
    i--;
    while (i > 0 && ((unsigned char)f->text[i] & 0xC0) == 0x80) i--;
    return i;
}

static uint32_t next_char(const app_field_t *f, uint32_t i)
{
    if (i >= f->len) return f->len;
    i++;
    while (i < f->len && ((unsigned char)f->text[i] & 0xC0) == 0x80) i++;
    return i;
}

/* The selected bytes [*a, *b), 0 when nothing is selected. */
static int field_sel(const app_field_t *f, uint32_t *a, uint32_t *b)
{
    if (f->select_all && f->len) { *a = 0; *b = f->len; return 1; }
    if (!f->has_sel || f->anchor == f->caret) return 0;
    *a = f->anchor < f->caret ? f->anchor : f->caret;
    *b = f->anchor < f->caret ? f->caret : f->anchor;
    if (*b > f->len) *b = f->len;
    return *a < *b;
}

static void field_clear_sel(app_field_t *f) { f->select_all = 0; f->has_sel = 0; f->anchor = f->caret; }

/* Delete the selection; 1 if there was one. */
static int field_cut_sel(app_field_t *f)
{
    uint32_t a, b;
    if (!field_sel(f, &a, &b)) { field_clear_sel(f); return 0; }
    memmove(f->text + a, f->text + b, f->len - b + 1);
    f->len -= b - a;
    f->caret = a;
    field_clear_sel(f);
    return 1;
}

static void field_insert(app_field_t *f, const char *s, uint32_t n)
{
    field_cut_sel(f);
    if (f->len + n >= APP_FIELD_MAX) {
        n = APP_FIELD_MAX - 1 - f->len;
        while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    if (!n) return;
    memmove(f->text + f->caret + n, f->text + f->caret, f->len - f->caret + 1);
    memcpy(f->text + f->caret, s, n);
    f->caret += n;
    f->len += n;
    f->anchor = f->caret;
}

/* Move the caret; with Shift the selection follows. */
static void field_move(app_field_t *f, uint32_t to, int shift)
{
    if (shift) {
        if (f->select_all) { f->select_all = 0; f->anchor = 0; f->caret = f->len; f->has_sel = 1; }
        if (!f->has_sel) { f->anchor = f->caret; f->has_sel = 1; }
        f->caret = to;
    } else {
        uint32_t a, b;
        int had = field_sel(f, &a, &b);
        field_clear_sel(f);
        f->caret = to;
        (void)had;
    }
}

int app_field_copy(const app_field_t *f)
{
    uint32_t a, b;
    if (!field_sel(f, &a, &b)) return 0;
    clipboard_set_text(f->text + a, b - a);
    return 1;
}

int app_field_paste(app_field_t *f)
{
    uint32_t n = clipboard_text_len();
    if (!n) return 0;
    char *buf = kmalloc(APP_FIELD_MAX);
    if (!buf) return 0;
    clipboard_get_text(buf, APP_FIELD_MAX);
    /* one line: line breaks and tabs become spaces, other control bytes go */
    uint32_t o = 0;
    for (uint32_t i = 0; buf[i]; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\r' && buf[i + 1] == '\n') continue;
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        else if (c < 32 || c == 0x7F) continue;
        buf[o++] = (char)c;
    }
    field_insert(f, buf, o);
    kfree(buf);
    return 1;
}

int app_field_key(app_field_t *f, const appkey_t *k)
{
    int shift = (k->mods & AK_MOD_SHIFT) != 0;
    switch (k->code) {
    case AK_ENTER: field_clear_sel(f); return 2;
    case AK_LEFT: {
        uint32_t a, b;
        if (!shift && field_sel(f, &a, &b)) { field_move(f, a, 0); return 1; }
        field_move(f, prev_char(f, f->caret), shift);
        return 1;
    }
    case AK_RIGHT: {
        uint32_t a, b;
        if (!shift && field_sel(f, &a, &b)) { field_move(f, b, 0); return 1; }
        field_move(f, next_char(f, f->caret), shift);
        return 1;
    }
    case AK_HOME: field_move(f, 0, shift); return 1;
    case AK_END: field_move(f, f->len, shift); return 1;
    case AK_BACKSPACE:
        if (field_cut_sel(f)) return 1;
        if (f->caret) {
            uint32_t p = prev_char(f, f->caret);
            memmove(f->text + p, f->text + f->caret, f->len - f->caret + 1);
            f->len -= f->caret - p; f->caret = p;
        }
        f->anchor = f->caret;
        return 1;
    case AK_DELETE:
        if (field_cut_sel(f)) return 1;
        if (f->caret < f->len) {
            uint32_t n = next_char(f, f->caret);
            memmove(f->text + f->caret, f->text + n, f->len - n + 1);
            f->len -= n - f->caret;
        }
        return 1;
    case AK_CHAR: {
        /* Ctrl+letter arrives as its control code (Ctrl+A = 1) */
        char c = k->ch;
        int ctrl = (k->mods & AK_MOD_CTRL) || ((unsigned char)c >= 1 && (unsigned char)c <= 26);
        if (ctrl) {
            char l = ((unsigned char)c >= 1 && (unsigned char)c <= 26) ? (char)('a' + c - 1) :
                     (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
                if (l == 'a') {
                    f->select_all = 0;
                    f->has_sel = 1;
                    f->anchor = 0;
                    f->caret = f->len;
                    if (!f->len) f->has_sel = 0;
                    return 1;
                }
            if (l == 'c') { app_field_copy(f); return 1; }
            if (l == 'x') { if (app_field_copy(f)) field_cut_sel(f); return 1; }
            if (l == 'v') { app_field_paste(f); return 1; }
            return 0;
        }
        if ((unsigned char)c < 32) return 0;
        char u[4];
        uint32_t n = app_key_utf8(c, u);
        if (!n) return 0;
        field_insert(f, u, n);
        return 1;
    }
    default:
        return 0;
    }
}

static int prefix_w(const app_field_t *f, uint32_t n)
{
    char buf[APP_FIELD_MAX];
    memcpy(buf, f->text, n);
    buf[n] = 0;
    return app_text_w(buf, 14, 0);
}

void app_field_paint(app_canvas_t *c, app_field_t *f, int32_t x, int32_t y, int32_t w, int32_t h,
                     const char *placeholder)
{
    app_round(c, x, y, w, h, 4, AW_FIELD);
    app_frame(c, x, y, w, h, f->focused ? AW_ACCENT : AW_BORDER);
    if (f->focused) app_fill(c, x + 2, y + h - 2, w - 4, 2, AW_ACCENT);
    app_canvas_t in;
    if (app_canvas_sub(c, x + 8, y + 1, (uint32_t)(w - 16), (uint32_t)(h - 3), &in)) return;
    int ty = (int)(in.h - (uint32_t)app_text_h(14, 0)) / 2 + 1;
    if (!f->len && placeholder) {
        app_text(&in, 0, ty, placeholder, 14, 0, AW_TEXT3);
        if (f->focused) app_fill(&in, 0, 3, 1, (int)in.h - 6, AW_TEXT);
        return;
    }
    int cx = prefix_w(f, f->caret);
    if (cx - (int)f->scroll_px > (int)in.w - 4) f->scroll_px = (uint32_t)(cx - (int)in.w + 4);
    if (cx < (int)f->scroll_px) f->scroll_px = (uint32_t)cx;
    uint32_t sa, sb;
    int sel = field_sel(f, &sa, &sb);
    if (sel) {
        int xa = prefix_w(f, sa), xb = prefix_w(f, sb);
        app_fill(&in, xa - (int)f->scroll_px, 2, xb - xa, (int)in.h - 4, AW_SEL);
    }
    app_text(&in, -(int)f->scroll_px, ty, f->text, 14, 0, AW_TEXT);
    if (f->focused && !f->select_all) app_fill(&in, cx - (int)f->scroll_px, 3, 1, (int)in.h - 6, AW_TEXT);
}

static uint32_t field_pos(const app_field_t *f, int32_t rel_x)
{
    int32_t target = rel_x - 8 + (int32_t)f->scroll_px;
    uint32_t i = 0;
    while (i < f->len) {
        uint32_t n = next_char(f, i);
        int32_t wi = prefix_w(f, i), wn = prefix_w(f, n);
        if ((wi + wn) / 2 > target) break;
        i = n;
    }
    return i;
}

void app_field_click(app_field_t *f, int32_t rel_x)
{
    f->select_all = 0;
    f->caret = field_pos(f, rel_x);
    f->anchor = f->caret;
    f->has_sel = 0;
}

void app_field_drag(app_field_t *f, int32_t rel_x)
{
    if (f->select_all) { f->select_all = 0; f->anchor = 0; }
    f->caret = field_pos(f, rel_x);
    f->has_sel = f->caret != f->anchor;
}

/* ------------------------------------------------------------ wrapped text */

int app_text_wrap(app_canvas_t *c, int32_t x, int32_t y, int32_t max_w, const char *s, int size,
                  int bold, uint32_t color, int line_h)
{
    char line[256];
    int lines = 0;
    while (*s) {
        /* take words while they fit */
        uint32_t n = 0, last_fit = 0;
        const char *p = s;
        for (;;) {
            while (p[n] && p[n] != ' ' && p[n] != '\n') n++;
            if (n >= sizeof line) { n = sizeof line - 1; break; }
            memcpy(line, p, n);
            line[n] = 0;
            if (last_fit && app_text_w(line, size, bold) > max_w) { n = last_fit; break; }
            last_fit = n;
            if (!p[n] || p[n] == '\n') break;
            n++;                                            /* the space */
        }
        if (!n && *s != '\n') n = 1;
        memcpy(line, s, n);
        line[n] = 0;
        if (c) app_text_fit(c, x, y + lines * line_h, max_w, line, size, bold, color);
        lines++;
        s += n;
        while (*s == ' ') s++;
        if (*s == '\n') s++;
    }
    return lines;
}

/* -------------------------------------------------------------- popup menu */

#define MENU_ROW 30
#define MENU_SEP 9

void app_menu_show(app_menu_t *m, int32_t x, int32_t y, const app_menu_item_t *items, int n,
                   int32_t cw, int32_t ch)
{
    if (n > APP_MENU_MAX) n = APP_MENU_MAX;
    memcpy(m->it, items, (uint32_t)n * sizeof *items);
    m->n = n;
    m->hover = -1;
    int32_t w = 180, h = 8;
    for (int i = 0; i < n; i++) {
        int tw = app_text_w(items[i].label, 14, 0) + 56 +
                 (items[i].hint ? app_text_w(items[i].hint, 12, 0) + 28 : 0);
        if (tw > w) w = tw;
        h += MENU_ROW + (i && items[i].sep ? MENU_SEP : 0);
    }
    if (x + w > cw - 4) x = cw - 4 - w;
    if (y + h > ch - 4) y = ch - 4 - h;
    if (x < 4) x = 4;
    if (y < 4) y = 4;
    m->x = x; m->y = y; m->w = w; m->h = h;
    m->open = 1;
}

static int menu_hit(const app_menu_t *m, int32_t cx, int32_t cy)
{
    if (cx < m->x || cx >= m->x + m->w) return -1;
    int32_t y = m->y + 4;
    for (int i = 0; i < m->n; i++) {
        if (i && m->it[i].sep) y += MENU_SEP;
        if (cy >= y && cy < y + MENU_ROW) return i;
        y += MENU_ROW;
    }
    return -1;
}

void app_menu_paint(app_canvas_t *c, const app_menu_t *m)
{
    if (!m->open) return;
    app_round(c, m->x + 2, m->y + 3, m->w, m->h, 8, 0x50000000u);          /* shadow */
    app_round(c, m->x, m->y, m->w, m->h, 8, 0xFF2C2C2Cu);
    app_frame(c, m->x, m->y, m->w, m->h, AW_BORDER);
    int32_t y = m->y + 4;
    for (int i = 0; i < m->n; i++) {
        if (i && m->it[i].sep) {
            app_fill(c, m->x + 8, y + MENU_SEP / 2, m->w - 16, 1, AW_BORDER);
            y += MENU_SEP;
        }
        const app_menu_item_t *it = &m->it[i];
        if (i == m->hover && it->enabled) app_round(c, m->x + 4, y, m->w - 8, MENU_ROW, 4, AW_HOVER);
        uint32_t col = it->enabled ? AW_TEXT : 0xFF6A6A6Au;
        if (it->icon) {
            icon_bitmap_t *b = icon_get_colored((system_icon_t)(it->icon - 1), 16, col);
            if (b) icon_draw(&c->s, b, m->x + 20 - b->width / 2, y + MENU_ROW / 2 - b->height / 2);
        }
        app_text(c, m->x + 40, y + (MENU_ROW - app_text_h(14, 0)) / 2 + 1, it->label, 14, 0, col);
        if (it->hint) {
            int hw = app_text_w(it->hint, 12, 0);
            app_text(c, m->x + m->w - 12 - hw, y + (MENU_ROW - app_text_h(12, 0)) / 2 + 1, it->hint, 12, 0, AW_TEXT3);
        }
        y += MENU_ROW;
    }
}

int app_menu_mouse(app_menu_t *m, int32_t cx, int32_t cy, int pressed)
{
    if (!m->open) return APP_MENU_NONE;
    int i = menu_hit(m, cx, cy);
    if (i != m->hover) m->hover = i;
    if (!pressed) return APP_MENU_NONE;
    m->open = 0;
    if (i >= 0 && m->it[i].enabled) return m->it[i].id;
    return APP_MENU_CLOSED;
}

int app_menu_key(app_menu_t *m, const appkey_t *k)
{
    if (!m->open) return APP_MENU_NONE;
    if (k->code == AK_ESC) { m->open = 0; return APP_MENU_CLOSED; }
    if (k->code == AK_DOWN || k->code == AK_UP) {
        int d = k->code == AK_DOWN ? 1 : -1;
        for (int step = 0; step < m->n; step++) {
            m->hover = (m->hover < 0) ? (d > 0 ? 0 : m->n - 1) : (m->hover + d + m->n) % m->n;
            if (m->it[m->hover].enabled) break;
        }
        return APP_MENU_NONE;
    }
    if (k->code == AK_ENTER && m->hover >= 0 && m->it[m->hover].enabled) {
        m->open = 0;
        return m->it[m->hover].id;
    }
    return APP_MENU_NONE;
}

/* ------------------------------------------------------------------ dialog */

#define DLG_W 460

static void dlg_rect(const app_dialog_t *d, int32_t cw, int32_t ch, int32_t *x, int32_t *y, int32_t *w, int32_t *h)
{
    int32_t dw = DLG_W < cw - 20 ? DLG_W : cw - 20;
    int lines = app_text_wrap(NULL, 0, 0, dw - 48, d->text, 14, 0, 0, 20);
    int32_t dh = 64 + lines * 20 + (d->field_on ? 44 : 0) + 84;
    *w = dw; *h = dh;
    *x = (cw - dw) / 2;
    *y = (ch - dh) / 2;
}

#define DLG_BW 120

static void dlg_buttons(const app_dialog_t *d, int32_t x, int32_t y, int32_t w, int32_t h,
                        int32_t *bx_yes, int32_t *bx_alt, int32_t *bx_no, int32_t *by)
{
    *by = y + h - 50;
    *bx_no = x + w - 24 - DLG_BW;
    *bx_alt = *bx_no - 10 - DLG_BW;
    *bx_yes = d->alt ? *bx_alt - 10 - DLG_BW : *bx_alt;
}

void app_dialog_show(app_dialog_t *d, int id, const char *title, const char *text,
                     const char *yes, const char *no, int danger)
{
    d->id = id;
    uint32_t n = (uint32_t)strlen(title);
    if (n >= sizeof d->title) n = sizeof d->title - 1;
    memcpy(d->title, title, n); d->title[n] = 0;
    n = (uint32_t)strlen(text);
    if (n >= sizeof d->text) n = sizeof d->text - 1;
    memcpy(d->text, text, n); d->text[n] = 0;
    d->yes = yes; d->no = no;
    d->alt = NULL;
    d->danger = danger;
    d->hover = -1;
    d->field_on = 0;
    d->open = 1;
}

void app_dialog_paint(app_canvas_t *c, app_dialog_t *d)
{
    if (!d->open) return;
    int32_t cw = (int32_t)c->w, ch = (int32_t)c->h, x, y, w, h;
    app_fill(c, 0, 0, cw, ch, 0x80000000u);                                /* dim the window */
    dlg_rect(d, cw, ch, &x, &y, &w, &h);
    app_round(c, x, y, w, h, 8, 0xFF2B2B2Bu);
    app_frame(c, x, y, w, h, AW_BORDER);
    app_text_fit(c, x + 24, y + 22, w - 48, d->title, 18, AF_BOLD, AW_TEXT);
    int lines = app_text_wrap(c, x + 24, y + 58, w - 48, d->text, 14, 0, AW_TEXT2, 20);
    if (d->field_on) {
        d->field.focused = 1;
        app_field_paint(c, &d->field, x + 24, y + 58 + lines * 20 + 8, w - 48, 30, NULL);
    }
    app_fill(c, x, y + h - 70, w, 70, 0xFF202020u);
    app_fill(c, x, y + h - 70, w, 1, AW_BORDER);
    int32_t by, byes, balt, bno;
    dlg_buttons(d, x, y, w, h, &byes, &balt, &bno, &by);
    if (d->yes) {
        uint32_t fill = d->danger ? 0xFFC42B1Cu : AW_ACCENT;
        app_round(c, byes, by, DLG_BW, 32, 4, d->hover == 1 ? (fill & 0x00FFFFFFu) | 0xDD000000u : fill);
        app_text_fit(c, byes + 10 + (DLG_BW - 20 - app_text_w(d->yes, 14, 0)) / 2, by + 8, DLG_BW - 20, d->yes, 14, 0,
                     d->danger ? AW_TEXT : 0xFF000000u);
    }
    if (d->alt) {
        app_round(c, balt, by, DLG_BW, 32, 4, d->hover == 2 ? 0xFF3D3D3Du : 0xFF333333u);
        app_frame(c, balt, by, DLG_BW, 32, AW_BORDER);
        int tw = app_text_w(d->alt, 14, 0);
        app_text_fit(c, balt + (tw < DLG_BW - 16 ? (DLG_BW - tw) / 2 : 8), by + 8, DLG_BW - 16, d->alt, 14, 0, AW_TEXT);
    }
    if (d->no) {
        app_round(c, bno, by, DLG_BW, 32, 4, d->hover == 0 ? 0xFF3D3D3Du : 0xFF333333u);
        app_frame(c, bno, by, DLG_BW, 32, AW_BORDER);
        int tw = app_text_w(d->no, 14, 0);
        app_text(c, bno + (DLG_BW - tw) / 2, by + 8, d->no, 14, 0, AW_TEXT);
    }
}

int app_dialog_mouse(app_dialog_t *d, int32_t cw, int32_t ch, int32_t cx, int32_t cy, int pressed)
{
    if (!d->open) return APP_DLG_NONE;
    int32_t x, y, w, h, by, byes, balt, bno;
    dlg_rect(d, cw, ch, &x, &y, &w, &h);
    dlg_buttons(d, x, y, w, h, &byes, &balt, &bno, &by);
    int hv = -1;
    if (cy >= by && cy < by + 32) {
        if (d->yes && cx >= byes && cx < byes + DLG_BW) hv = 1;
        else if (d->alt && cx >= balt && cx < balt + DLG_BW) hv = 2;
        else if (d->no && cx >= bno && cx < bno + DLG_BW) hv = 0;
    }
    d->hover = hv;
    if (!pressed || hv < 0) return APP_DLG_NONE;
    d->open = 0;
    return hv == 1 ? APP_DLG_YES : hv == 2 ? APP_DLG_ALT : APP_DLG_NO;
}

int app_dialog_key(app_dialog_t *d, const appkey_t *k)
{
    if (!d->open) return APP_DLG_NONE;
    if (k->code == AK_ESC) { d->open = 0; return APP_DLG_NO; }
    if (k->code == AK_ENTER && d->yes) { d->open = 0; return APP_DLG_YES; }
    if (d->field_on) app_field_key(&d->field, k);
    return APP_DLG_NONE;
}
