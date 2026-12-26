/* ============================================================================
 * winshim.c -- libfarfa: the window manager as an application program sees it.
 *
 * Each window the program opens is a real WM window (FOP_WIN_CREATE) with a
 * copy here: its client pixels, in the program's memory, which appwin.c and
 * the drawing kit paint as they always did. After each round of events the
 * windows that were painted are handed to the desktop (FOP_WIN_PRESENT).
 *
 * farfa_main_loop runs it all: events in, appwin.c's handlers, paint, present.
 * The program ends when its last window is gone.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/input.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/timer.h"
#include "kernel/sched/task.h"
#include "desktop/wm.h"
#include "desktop/appwin.h"
#include "desktop/farfa_abi.h"
#include "libc/string.h"
#include "font_mgr.h"
#include "icon_store.h"
#include "kernel/klog.h"
#include "include/farfa_sys.h"
#include "include/farfa.h"

void wm_client_painted(int h);
void wm_kind_hint(int h, int kind);
void farfa_wake_drop(void);

struct uwin {
    int       used;
    uint32_t  gen;
    uint32_t  w, h;                /* client size */
    uint32_t *fb;
    uint64_t  fb_bytes;
    volatile int painted;
    int       stale;               /* a present found another size: wait for FEV_SIZE */
    struct farfa_win_info info;
    uint64_t  info_ns;
};

static struct uwin s_win[WM_MAX_WINDOWS];
static int s_dispatch = -1;        /* the window events are being handed to */
static int s_focused = -1;
static volatile int s_waiting;     /* the loop is in FOP_EVENTS */
static volatile int s_dirty;       /* something asked for a repaint */
static volatile int s_present_all;
static int s_quit = -1;
static void (*s_on_open)(int);
static void (*s_on_ui)(void);

static struct uwin *uw(int h)
{
    return (h >= 0 && h < WM_MAX_WINDOWS && s_win[h].used) ? &s_win[h] : NULL;
}

static void fb_alloc(struct uwin *w, uint32_t cw, uint32_t ch)
{
    uint64_t bytes = (uint64_t)cw * ch * 4u;
    if (w->fb && w->fb_bytes >= bytes && w->fb_bytes <= bytes * 2) {
        memset(w->fb, 0, bytes);
    } else {
        if (w->fb) pmm_free_run(w->fb, 0);
        w->fb = bytes ? pmm_alloc_run((bytes + 4095) / 4096) : NULL;
        w->fb_bytes = w->fb ? bytes : 0;
    }
    w->w = w->fb ? cw : 0;
    w->h = w->fb ? ch : 0;
}

static void refresh_info(int h, struct uwin *w)
{
    struct farfa_win_info wi;
    if (FCALL2(FOP_WIN_INFO, h, &wi) == 0) {
        w->info = wi;
        w->info_ns = 1;
    }
}

int wm_create_window(const char *title, int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t flags)
{
    struct farfa_win_create c;
    long h;
    memset(&c, 0, sizeof c);
    strlcpy(c.title, title ? title : "", sizeof c.title);
    c.x = x; c.y = y; c.w = width; c.h = height; c.flags = flags;
    h = FCALL1(FOP_WIN_CREATE, &c);
    if (h < 0 || h >= WM_MAX_WINDOWS) return -1;
    struct uwin *w = &s_win[h];
    memset(w, 0, sizeof *w);
    w->used = 1;
    refresh_info((int)h, w);
    w->gen = w->info.gen;
    fb_alloc(w, w->info.client_w ? w->info.client_w : width, w->info.client_h ? w->info.client_h : height);
    return (int)h;
}

void wm_destroy_window(int h)
{
    if (uw(h)) (void)FCALL1(FOP_WIN_DESTROY, h);
}

void wm_set_title(int h, const char *title)        { if (uw(h)) (void)FCALL2(FOP_WIN_TITLE, h, title ? title : ""); }
void wm_focus_window(int h)                        { if (uw(h)) (void)FCALL1(FOP_WIN_FOCUS, h); }
void wm_raise_window(int h)                        { if (uw(h)) (void)FCALL1(FOP_WIN_FOCUS, h); }
void wm_restore(int h)                             { if (uw(h)) (void)FCALL1(FOP_WIN_RESTORE, h); }
void wm_resize_window(int h, uint32_t cw, uint32_t ch) { if (uw(h)) (void)FCALL3(FOP_WIN_RESIZE, h, cw, ch); }
void wm_kind_hint(int h, int kind)                 { if (uw(h)) (void)FCALL2(FOP_WIN_KIND, h, kind); }

uint32_t *wm_get_framebuffer(int h)        { struct uwin *w = uw(h); return w ? w->fb : NULL; }
uint32_t wm_get_client_width(int h)        { struct uwin *w = uw(h); return w ? w->w : 0; }
uint32_t wm_get_client_height(int h)       { struct uwin *w = uw(h); return w ? w->h : 0; }
uint32_t wm_get_window_generation(int h)   { struct uwin *w = uw(h); return w ? w->gen : 0; }
int      wm_get_focused_window(void)       { return s_focused; }

uint32_t wm_get_window_flags(int h)
{
    struct uwin *w = uw(h);
    if (!w) return 0;
    refresh_info(h, w);
    return w->info.flags;
}

int wm_get_window_rect(int h, int32_t *x, int32_t *y, uint32_t *ow, uint32_t *oh)
{
    struct uwin *w = uw(h);
    if (!w) return -1;
    if (x) *x = w->info.x;
    if (y) *y = w->info.y;
    if (ow) *ow = w->info.outer_w;
    if (oh) *oh = w->info.outer_h;
    return 0;
}

/* The desktop has already told whether the pointer is over the window. */
int wm_window_at(int32_t x, int32_t y)
{
    (void)x; (void)y;
    return s_dispatch;
}

void wm_close_window_if_gen(int h, uint32_t gen)
{
    if (uw(h)) (void)FCALL2(FOP_WIN_CLOSE, h, gen);
}

void wm_client_painted(int h)
{
    struct uwin *w = uw(h);
    if (w) w->painted = 1;
}

/* Paint asked for from anywhere: from another thread, wake the loop. */
void wm_mark_dirty(void)
{
    __atomic_store_n(&s_dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_present_all, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&s_waiting, __ATOMIC_ACQUIRE)) (void)FCALL0(FOP_WAKE);
}

void wm_mark_dirty_internal(void) { wm_mark_dirty(); }

/* ---- the rest of the desktop, for the applications ---- */

int farfa_open_app(int app, const char *path)                 { return (int)FCALL2(FOP_OPEN, app, path); }
int farfa_notify(int icon, const char *app, const char *title, const char *text, const char *open, int folder)
{
    struct farfa_notify n;
    memset(&n, 0, sizeof n);
    n.icon = icon;
    n.folder = folder != 0;
    strlcpy(n.app, app ? app : "", sizeof n.app);
    strlcpy(n.title, title ? title : "", sizeof n.title);
    strlcpy(n.text, text ? text : "", sizeof n.text);
    strlcpy(n.open, open ? open : "", sizeof n.open);
    return (int)FCALL1(FOP_NOTIFY, &n);
}
int farfa_proc_list(struct farfa_proc *out, int max)          { return (int)FCALL2(FOP_PROC_LIST, out, max); }
int farfa_proc_kill(uint32_t pid)                             { return (int)FCALL1(FOP_PROC_KILL, pid); }
int farfa_sys_stats(struct farfa_sys *out)                    { return (int)FCALL1(FOP_SYS_STATS, out); }
int farfa_win_list(struct farfa_win_entry *out, int max)      { return (int)FCALL2(FOP_WIN_LIST, out, max); }
int farfa_win_close(int h, uint32_t gen)                      { return (int)FCALL2(FOP_WIN_CLOSE, h, gen); }
int farfa_win_switch(int h, uint32_t gen)                     { return (int)FCALL2(FOP_WIN_SWITCH, h, gen); }
void farfa_on_open(void (*fn)(int))                           { s_on_open = fn; }
void farfa_on_ui(void (*fn)(void))                            { s_on_ui = fn; }
int farfa_ui_set(uint32_t accent, int text_scale)            { return (int)FCALL2(FOP_UI_SET, accent, text_scale); }
void farfa_quit(int code)                                     { s_quit = code; wm_mark_dirty(); }

/* ---- the loop ---- */

static int nwin(void)
{
    int n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) n += s_win[i].used;
    return n;
}

static void apply_ui(void)
{
    const struct farfa_ui *ui = farfa_ui(1);
    aw_accent = ui->accent;
    app_set_text_scale(ui->text_scale);
    aw_prefs.dblclick_ms = ui->dblclick_ms ? ui->dblclick_ms : 450;
    aw_prefs.clock_24h = ui->clock_24h;
    aw_prefs.date_fmt = ui->date_fmt;
    aw_set_contrast(ui->contrast);
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (s_win[i].used) appwin_invalidate(i);
    if (s_on_ui) s_on_ui();
}

static void dispatch(const struct farfa_event *e)
{
    struct uwin *w = uw(e->win);
    if (e->type == FEV_UI) { apply_ui(); return; }
    if (e->type == FEV_OPEN) { if (s_on_open) s_on_open(e->a); return; }
    if (!w || e->gen != w->gen) return;
    s_dispatch = e->win;
    switch (e->type) {
    case FEV_SIZE:
        if ((uint32_t)e->x != w->w || (uint32_t)e->y != w->h || w->stale) {
            fb_alloc(w, (uint32_t)e->x, (uint32_t)e->y);
            w->stale = 0;
        }
        refresh_info(e->win, w);
        appwin_invalidate(e->win);
        break;
    case FEV_MOUSE:
        if (e->x > -100000 && w->info_ns == 0) refresh_info(e->win, w);
        appwin_handle_mouse(e->win, e->x, e->y, (uint8_t)e->a);
        break;
    case FEV_KEY: {
        uint32_t a = (uint32_t)e->a;
        struct key_event k;
        k.scancode = (uint8_t)(a & 0xFF);
        k.ascii = (char)((a >> 8) & 0xFF);
        k.modifiers = (uint16_t)((a >> 16) & 0x3FFF);
        k.pressed = (uint8_t)((a >> 30) & 1);
        k.extended = (uint8_t)((a >> 31) & 1);
        appwin_handle_key(e->win, &k);
        break;
    }
    case FEV_WHEEL:
        refresh_info(e->win, w);
        appwin_handle_wheel(w->info.x + (int32_t)WM_BORDER_WIDTH + e->x,
                            w->info.y + (int32_t)WM_TITLEBAR_HEIGHT + e->y, e->a);
        break;
    case FEV_CLOSE:
        if (appwin_close_request(e->win)) (void)FCALL1(FOP_WIN_DESTROY, e->win);
        break;
    case FEV_DESTROYED:
        appwin_on_window_destroyed(e->win);
        if (w->fb) pmm_free_run(w->fb, 0);
        memset(w, 0, sizeof *w);
        break;
    default:
        break;
    }
    s_dispatch = -1;
}

static void present_all(void)
{
    int all = __atomic_exchange_n(&s_present_all, 0, __ATOMIC_ACQ_REL);
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        struct uwin *w = &s_win[i];
        if (!w->used || w->stale || !w->fb) continue;
        if (!__atomic_exchange_n(&w->painted, 0, __ATOMIC_ACQ_REL) && !all) continue;
        long r = FCALL4(FOP_WIN_PRESENT, i, w->fb, w->w, w->h);
        if (r == 1) w->stale = 1;               /* resized meanwhile: an FEV_SIZE follows */
    }
}

int farfa_main_loop(void)
{
    struct farfa_event ev[64];
    uint64_t last_tick = uptime_ns();

    apply_ui();
    for (;;) {
        if (s_quit >= 0) return s_quit;
        s_focused = (int)FCALL0(FOP_WIN_FOCUSED);
        __atomic_store_n(&s_dirty, 0, __ATOMIC_RELEASE);
        appwin_render_all();
        present_all();
        if (!nwin()) return 0;

        uint64_t now = uptime_ns();
        if (now - last_tick >= 1000000000ull) {
            last_tick = now;
            appwin_tick_all();
            continue;
        }
        uint32_t wait = (uint32_t)((1000000000ull - (now - last_tick)) / 1000000ull) + 1;
        __atomic_store_n(&s_waiting, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&s_dirty, __ATOMIC_ACQUIRE)) wait = 0;
        long n = FCALL3(FOP_EVENTS, ev, 64, wait);
        __atomic_store_n(&s_waiting, 0, __ATOMIC_RELEASE);
        for (long i = 0; i < n; i++) dispatch(&ev[i]);
    }
}

/* ---- the start ---- */

/* A program without windows (a test) sets it to 0: no fonts, no icons. */
__attribute__((weak)) const int farfa_wants_ui = 1;

static int s_argc;
static char **s_argv;

static void app_thread(void *unused)
{
    (void)unused;
    if (farfa_wants_ui) {
        ttf_mgr_init();                    /* the fonts, from C:\FarfaOS\Fonts */
        icon_store_init();                 /* the icons, from C:\FarfaOS\Icons */
    }
    int rc = farfa_app_main(s_argc, s_argv);
    if (rc == 0) rc = farfa_main_loop();
    klog(LOG_DEBUG, "app", "no window left: the program ends (%d)", rc);
    farfa_wake_drop();
    fs_exit(rc < 0 ? 1 : rc);
}

__attribute__((noreturn)) void farfa_crt_main(int argc, char **argv)
{
    s_argc = argc;
    s_argv = argv;
    if (FCALL0(FOP_VERSION) != FARFA_ABI_VERSION) fs_exit(126);
    if (farfa_thread(app_thread, NULL, 4u << 20) != 0) fs_exit(125);
    for (;;) fs_sleep_ms(1000000);
}
