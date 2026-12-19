/* ============================================================================
 * appwin.c -- FarfaOS application windows: registry, input routing, drawing
 * kit and one-line text field. See include/desktop/appwin.h.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "desktop/farfa_icons.h"
#include "font_mgr.h"
#include "kernel/timer.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"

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
};

static struct appwin_slot slots[APPWIN_MAX];
static DEFINE_SPINLOCK(aw_lock);

uint64_t app_now_ms(void) { return uptime_ns() / 1000000ull; }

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
            ok = 0;
            break;
        }
    spin_unlock_irqrestore(&aw_lock, irq);
    if (!ok) wm_mark_dirty();
    return ok;
}

int appwin_is_app(int h) { return find(h) != NULL; }

void appwin_set_kind(int h, int kind)
{
    struct appwin_slot *s = find(h);
    if (s) s->kind = kind;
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

void app_recent_add(const char *path)
{
    uint64_t irq;
    uint32_t n = (uint32_t)strlen(path);
    if (!n || n >= sizeof recent[0].path) return;
    spin_lock_irqsave(&recent_lock, &irq);
    int i;
    for (i = 0; i < nrecent; i++) if (!strcmp(recent[i].path, path)) break;
    if (i == nrecent && nrecent < APP_RECENT_MAX) nrecent++;
    if (i >= APP_RECENT_MAX) i = APP_RECENT_MAX - 1;
    for (; i > 0; i--) recent[i] = recent[i - 1];               /* move to the front */
    memcpy(recent[0].path, path, n + 1);
    recent[0].when = app_now_ms();
    spin_unlock_irqrestore(&recent_lock, irq);
}

int app_recent_get(int i, char *path, uint32_t cap, uint64_t *when_ms)
{
    uint64_t irq;
    int ok = 0;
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

void appwin_invalidate(int h)
{
    struct appwin_slot *s = find(h);
    if (s) {
        __atomic_store_n(&s->dirty, 1, __ATOMIC_RELEASE);
        wm_mark_dirty();
    }
}

void appwin_render_all(void)
{
    for (int i = 0; i < APPWIN_MAX; i++) {
        struct appwin_slot *s = &slots[i];
        if (!s->used) continue;
        if (!wm_get_framebuffer(s->handle) || s->gen != wm_get_window_generation(s->handle)) continue;
        if (s->ops->tick) s->ops->tick(s->handle, s->ctx);
        /* Focus lost: the WM stops sending it moves, so clear its hover now. */
        int focused = wm_get_focused_window() == s->handle;
        if (s->was_focused && !focused && s->ops->mouse)
            s->ops->mouse(s->handle, s->ctx, -100000, -100000, 0);
        s->was_focused = focused;
        /* A resize gives the window a new, blank buffer: repaint then too. */
        uint32_t w = wm_get_client_width(s->handle), h = wm_get_client_height(s->handle);
        int resized = w != s->last_w || h != s->last_h;
        if (__atomic_exchange_n(&s->dirty, 0, __ATOMIC_ACQ_REL) || resized) {
            s->last_w = w; s->last_h = h;
            if (s->ops->paint) s->ops->paint(s->handle, s->ctx);
        }
    }
}

int appwin_handle_mouse(int h, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct appwin_slot *s = find(h);
    if (!s) return 0;
    /* The WM also sends moves to the focused window when the pointer is
     * outside it, or over another window. With no button held (no drag in
     * progress) the app must not see those as positions over its content:
     * hand it a point far outside, so hover effects clear. */
    if (!(buttons & 1)) {
        uint32_t w = wm_get_client_width(h), hh = wm_get_client_height(h);
        int32_t mx = cx + 0, my = cy + 0;
        int32_t wx, wy;
        uint32_t ww, wh;
        int outside = cx < 0 || cy < 0 || (uint32_t)cx >= w || (uint32_t)cy >= hh;
        if (!outside && wm_get_window_rect(h, &wx, &wy, &ww, &wh) == 0) {
            mx = wx + (int32_t)WM_BORDER_WIDTH + cx;
            my = wy + (int32_t)WM_TITLEBAR_HEIGHT + cy;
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
    switch (ev->scancode) {                     /* set-1 make codes */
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
    appkey_t k = appwin_decode_key(ev);
    if (k.code == AK_NONE) return 1;            /* releases: consumed, nothing to do */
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
    s->ops->wheel(h, s->ctx, mx - x - (int32_t)WM_BORDER_WIDTH, my - y - (int32_t)WM_TITLEBAR_HEIGHT, notches);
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
    if (!fb || !w || !hh) return -1;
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

/* bold: bit 0 = bold, bit 1 = monospace (AF_BOLD / AF_MONO). */
static ttf_font_t *font(int size, int bold)
{
    int slot = (bold & AF_MONO) ? ((bold & AF_BOLD) ? FONT_MONO_BOLD : FONT_MONO)
                                : ((bold & AF_BOLD) ? FONT_UI_BOLD : FONT_UI);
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

/* ------------------------------------------------------------ text field */

void app_field_set(app_field_t *f, const char *s)
{
    uint32_t n = (uint32_t)strlen(s);
    if (n >= APP_FIELD_MAX) n = APP_FIELD_MAX - 1;
    memcpy(f->text, s, n);
    f->text[n] = 0;
    f->len = n; f->caret = n; f->scroll_px = 0; f->select_all = 0;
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

int app_field_key(app_field_t *f, const appkey_t *k)
{
    switch (k->code) {
    case AK_ENTER: f->select_all = 0; return 2;
    case AK_LEFT: f->select_all = 0; f->caret = prev_char(f, f->caret); return 1;
    case AK_RIGHT: f->select_all = 0; f->caret = next_char(f, f->caret); return 1;
    case AK_HOME: f->select_all = 0; f->caret = 0; return 1;
    case AK_END: f->select_all = 0; f->caret = f->len; return 1;
    case AK_BACKSPACE:
        if (f->select_all) { app_field_set(f, ""); return 1; }
        if (f->caret) {
            uint32_t p = prev_char(f, f->caret);
            memmove(f->text + p, f->text + f->caret, f->len - f->caret + 1);
            f->len -= f->caret - p; f->caret = p;
        }
        return 1;
    case AK_DELETE:
        if (f->select_all) { app_field_set(f, ""); return 1; }
        if (f->caret < f->len) {
            uint32_t n = next_char(f, f->caret);
            memmove(f->text + f->caret, f->text + n, f->len - n + 1);
            f->len -= n - f->caret;
        }
        return 1;
    case AK_CHAR:
        if ((k->mods & AK_MOD_CTRL) || k->ch == 1) {
            if (k->ch == 'a' || k->ch == 'A' || k->ch == 1) { f->select_all = 1; f->caret = f->len; return 1; }
            return 0;
        }
        if ((unsigned char)k->ch < 32) return 0;
        if (f->select_all) app_field_set(f, "");
        if (f->len + 1 >= APP_FIELD_MAX) return 1;
        memmove(f->text + f->caret + 1, f->text + f->caret, f->len - f->caret + 1);
        f->text[f->caret++] = k->ch;
        f->len++;
        return 1;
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
    if (f->select_all && f->len)
        app_fill(&in, -(int)f->scroll_px, 2, prefix_w(f, f->len), (int)in.h - 4, AW_SEL);
    app_text(&in, -(int)f->scroll_px, ty, f->text, 14, 0, AW_TEXT);
    if (f->focused && !f->select_all) app_fill(&in, cx - (int)f->scroll_px, 3, 1, (int)in.h - 6, AW_TEXT);
}

void app_field_click(app_field_t *f, int32_t rel_x)
{
    int32_t target = rel_x - 8 + (int32_t)f->scroll_px;
    uint32_t i = 0;
    f->select_all = 0;
    while (i < f->len) {
        uint32_t n = next_char(f, i);
        if (prefix_w(f, n) > target + 3) break;
        i = n;
    }
    f->caret = i;
}
