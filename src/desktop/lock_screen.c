/* ============================================================================
 * lock_screen.c -- the session lock, the screen saver and the screen going
 * off. See include/desktop/lock_screen.h.
 *
 * States: the desktop; the screen saver (a clock that moves on black); the
 * screen off (black, nothing drawn); locked (clock, the account, a password
 * field). With a password set, the saver and the screen off lock the
 * session: the next key or mouse move shows the lock screen. The check of a
 * password runs in a kernel thread (Argon2i takes about a second), the lock
 * screen saying so meanwhile.
 * ============================================================================ */

#include "desktop/lock_screen.h"
#include "desktop/appwin.h"
#include "desktop/farfa_settings.h"
#include "desktop/farfa_icons.h"
#include "desktop/wm.h"
#include "kernel/auth.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/input.h"
#include "kernel/klog.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/time.h"
#include "kernel/timer.h"
#include "gfx.h"
#include "libc/string.h"

enum { LS_DESKTOP, LS_SAVER, LS_OFF, LS_LOCKED };

#define PW_MAX 64

static volatile int      s_state = LS_DESKTOP;
static volatile int      s_locked;            /* the password is asked before the desktop */
static volatile uint32_t s_saver_s, s_off_s;  /* 0: never */
static volatile uint64_t s_activity_ns;
static volatile int      s_dirty = 1;         /* draw again */
static volatile int      s_checking;          /* a password is being checked */
static volatile int      s_wrong;             /* the last one was wrong */
static char              s_pw[PW_MAX];
static uint32_t          s_pw_len;
static DEFINE_SPINLOCK(s_pw_lock);
static uint64_t          s_drawn_sec = (uint64_t)-1;
static int32_t           s_saver_x, s_saver_y;
static uint32_t          s_saver_seed = 12345u;

static uint64_t now_ns(void) { return uptime_ns(); }

void lock_set_idle(uint32_t saver_min, uint32_t off_min)
{
    s_saver_s = saver_min > 600 ? 600 * 60 : saver_min * 60;
    s_off_s = off_min > 600 ? 600 * 60 : off_min * 60;
    s_activity_ns = now_ns();
}

int lock_has_password(void)
{
    char h[AUTH_HASH_STR_SIZE + 8];
    return farfa_get_str("PasswordHash", h, sizeof h) && strlen(h) == AUTH_HASH_HEX_LEN;
}

void lock_session_start(void)
{
    s_activity_ns = now_ns();
    if (lock_has_password()) {
        s_locked = 1;
        s_state = LS_LOCKED;
        s_dirty = 1;
    }
}

int lock_now(void)
{
    if (!lock_has_password()) return -1;
    s_locked = 1;
    s_state = LS_LOCKED;
    s_wrong = 0;
    s_dirty = 1;
    klog(LOG_INFO, "lock", "session locked");
    return 0;
}

int lock_set_password(const char *old_pw, const char *new_pw)
{
    char stored[AUTH_HASH_STR_SIZE + 8], h[AUTH_HASH_STR_SIZE];
    if (!old_pw || !new_pw || strlen(new_pw) >= PW_MAX) return -2;
    if (farfa_get_str("PasswordHash", stored, sizeof stored) && strlen(stored) == AUTH_HASH_HEX_LEN &&
        !auth_verify_password(old_pw, stored))
        return -1;
    if (!new_pw[0]) {
        farfa_set_str("PasswordHash", "");
        klog(LOG_INFO, "lock", "password removed");
        return 0;
    }
    uint8_t salt[AUTH_SALT_BYTES];
    if (auth_generate_salt(salt) != 0 || auth_hash_password(new_pw, salt, h) != 0) return -2;
    farfa_set_str("PasswordHash", h);
    klog(LOG_INFO, "lock", "password set");
    return 0;
}

/* ---------------------------------------------------------------- checks */

static void check_main(void *arg)
{
    char pw[PW_MAX], stored[AUTH_HASH_STR_SIZE + 8];
    uint64_t irq;
    (void)arg;
    spin_lock_irqsave(&s_pw_lock, &irq);
    memcpy(pw, s_pw, s_pw_len);
    pw[s_pw_len] = 0;
    spin_unlock_irqrestore(&s_pw_lock, irq);
    int ok = !farfa_get_str("PasswordHash", stored, sizeof stored) || strlen(stored) != AUTH_HASH_HEX_LEN ||
             auth_verify_password(pw, stored);
    memset(pw, 0, sizeof pw);
    spin_lock_irqsave(&s_pw_lock, &irq);
    memset(s_pw, 0, sizeof s_pw);
    s_pw_len = 0;
    spin_unlock_irqrestore(&s_pw_lock, irq);
    if (ok) {
        s_locked = 0;
        s_wrong = 0;
        s_state = LS_DESKTOP;
        s_activity_ns = now_ns();
        klog(LOG_INFO, "lock", "session unlocked");
        wm_mark_dirty();
    } else {
        s_wrong = 1;
        klog(LOG_WARN, "lock", "wrong password");
    }
    s_checking = 0;
    s_dirty = 1;
}

/* ------------------------------------------------------------------ keys */

static void wake(void)
{
    s_activity_ns = now_ns();
    if (s_state == LS_SAVER || s_state == LS_OFF) {
        s_state = s_locked ? LS_LOCKED : LS_DESKTOP;
        s_dirty = 1;
        if (s_state == LS_DESKTOP) wm_mark_dirty();
    }
}

int lock_take_key(const struct key_event *ev)
{
    int st = s_state;
    if (st == LS_DESKTOP) {
        s_activity_ns = now_ns();
        /* Win+L locks, when there is a password to unlock with. */
        if (ev->pressed && (ev->modifiers & MOD_WIN) && (ev->ascii == 'l' || ev->ascii == 'L') &&
            lock_has_password()) {
            (void)lock_now();
            return 1;
        }
        return 0;
    }
    if (st != LS_LOCKED) {                    /* the saver, the screen off: the key only wakes */
        if (ev->pressed) wake();
        return 1;
    }
    s_activity_ns = now_ns();
    if (!ev->pressed || s_checking) return 1;
    appkey_t k = appwin_decode_key(ev);
    uint64_t irq;
    spin_lock_irqsave(&s_pw_lock, &irq);
    if (k.code == AK_ENTER) {
        spin_unlock_irqrestore(&s_pw_lock, irq);
        s_checking = 1;
        s_dirty = 1;
        if (kthread_create_detached(check_main, NULL, 32768u) < 0) s_checking = 0;
        return 1;
    }
    if (k.code == AK_BACKSPACE) {
        while (s_pw_len && ((uint8_t)s_pw[s_pw_len - 1] & 0xC0) == 0x80) s_pw_len--;   /* a whole UTF-8 letter */
        if (s_pw_len) s_pw_len--;
    } else if (k.code == AK_ESC) {
        s_pw_len = 0;
    } else if (k.code == AK_CHAR) {
        char u[4];
        uint32_t n = app_key_utf8(k.ch, u);
        if (n && s_pw_len + n < PW_MAX) { memcpy(s_pw + s_pw_len, u, n); s_pw_len += n; }
    }
    s_wrong = 0;
    spin_unlock_irqrestore(&s_pw_lock, irq);
    s_dirty = 1;
    return 1;
}

/* --------------------------------------------------------------- drawing */

static app_canvas_t screen(void)
{
    app_canvas_t c;
    gfx_surface_init(&c.s, fb_get_backbuffer(), fb_get_width(), fb_get_height(), fb_get_stride());
    c.w = fb_get_width();
    c.h = fb_get_height();
    return c;
}

static void now_local(int *h, int *m, int *y, int *mo, int *d)
{
    struct datetime dt;
    time_to_datetime(time_now_local(), 0, &dt);
    *h = dt.hour; *m = dt.minute; *y = dt.year; *mo = dt.month; *d = dt.day;
}

static void centre(app_canvas_t *c, int32_t y, const char *s, int size, int bold, uint32_t col)
{
    int w = app_text_w(s, size, bold);
    app_text(c, ((int)c->w - w) / 2, y, s, size, bold, col);
}

static void draw_locked(app_canvas_t *c)
{
    int W = (int)c->w, H = (int)c->h, h, m, y, mo, d;
    char t[40], name[48];
    app_fill(c, 0, 0, W, H, 0xFF0B0F1Au);
    app_fill(c, W / 2 - 40, H / 2 - 92, 80, 3, AW_ACCENT);              /* under the date */
    now_local(&h, &m, &y, &mo, &d);
    app_fmt_time(t, sizeof t, h, m);
    centre(c, H / 2 - 250, t, 88, AF_BOLD, 0xFFFFFFFFu);
    {
        int keep = aw_prefs.date_fmt;
        aw_prefs.date_fmt = AW_DATE_LONG;
        app_fmt_date(t, sizeof t, y, mo, d);
        aw_prefs.date_fmt = keep;
    }
    centre(c, H / 2 - 130, t, 20, 0, 0xFFDADADAu);

    int32_t ay = H / 2 - 40;
    if (!farfa_get_str("UserName", name, sizeof name) || !name[0]) memcpy(name, "Utilisateur", 12);
    uint32_t col = farfa_get_dword("UserColor", AW_ACCENT) | 0xFF000000u;
    app_round(c, W / 2 - 44, ay, 88, 88, 44, col);
    {
        char ini[5] = { 0 };
        uint32_t n = 1;
        if (((uint8_t)name[0] & 0xE0) == 0xC0) n = 2;
        else if (((uint8_t)name[0] & 0xF0) == 0xE0) n = 3;
        memcpy(ini, name, n);
        if (n == 1 && ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
        int iw = app_text_w(ini, 40, AF_BOLD);
        app_text(c, W / 2 - iw / 2, ay + 44 - app_text_h(40, AF_BOLD) / 2, ini, 40, AF_BOLD, 0xFF102030u);
    }
    centre(c, ay + 104, name, 22, AF_BOLD, 0xFFFFFFFFu);

    int32_t fy = ay + 150, fw = 320;
    app_round(c, W / 2 - fw / 2, fy, fw, 42, 6, 0xFF1E2433u);
    app_frame(c, W / 2 - fw / 2, fy, fw, 42, s_wrong ? 0xFFFF6B6Bu : AW_ACCENT);
    {
        char dots[3 * PW_MAX + 1];
        uint32_t letters = 0, o = 0;
        uint64_t irq;
        spin_lock_irqsave(&s_pw_lock, &irq);
        for (uint32_t i = 0; i < s_pw_len; i++)
            if (((uint8_t)s_pw[i] & 0xC0) != 0x80) letters++;
        spin_unlock_irqrestore(&s_pw_lock, irq);
        for (uint32_t i = 0; i < letters && o + 3 < sizeof dots && i < 24; i++) {
            dots[o++] = (char)0xE2; dots[o++] = (char)0x80; dots[o++] = (char)0xA2;     /* • */
        }
        dots[o] = 0;
        if (letters) app_text(c, W / 2 - fw / 2 + 16, fy + 10, dots, 18, 0, 0xFFFFFFFFu);
        else app_text(c, W / 2 - fw / 2 + 16, fy + 12, "Mot de passe", 15, 0, 0xFF8A93A6u);
    }
    const char *hint = s_checking ? "V\xc3\xa9rification\xe2\x80\xa6"
                     : s_wrong ? "Mot de passe incorrect. R\xc3\xa9" "essayez."
                     : "Tapez votre mot de passe, puis Entr\xc3\xa9" "e.";
    centre(c, fy + 58, hint, 14, 0, s_wrong ? 0xFFFF8A8Au : 0xFFB0B0B0u);
}

static void draw_saver(app_canvas_t *c)
{
    int W = (int)c->w, H = (int)c->h, h, m, y, mo, d;
    char t[16];
    app_fill(c, 0, 0, W, H, 0xFF000000u);
    now_local(&h, &m, &y, &mo, &d);
    app_fmt_time(t, sizeof t, h, m);
    int tw = app_text_w(t, 64, AF_BOLD), th = app_text_h(64, AF_BOLD);
    if (s_saver_x + tw > W) s_saver_x = W - tw;
    if (s_saver_y + th > H) s_saver_y = H - th;
    app_text(c, s_saver_x, s_saver_y, t, 64, AF_BOLD, 0xFF6F7B91u);
}

/* -------------------------------------------------------------- the loop */

int lock_frame(int32_t mx, int32_t my, uint8_t buttons, int activity)
{
    (void)mx; (void)my; (void)buttons;
    int st = s_state;
    uint64_t t = now_ns();
    if (activity) {
        if (st == LS_SAVER || st == LS_OFF) { wake(); st = s_state; }
        s_activity_ns = t;
    }
    uint64_t idle_s = (t - s_activity_ns) / 1000000000ull;
    if (st == LS_DESKTOP || st == LS_LOCKED || st == LS_SAVER) {
        int next = st;
        if (s_off_s && idle_s >= s_off_s) next = LS_OFF;
        else if (st != LS_SAVER && s_saver_s && idle_s >= s_saver_s) next = LS_SAVER;
        if (next != st) {
            if (lock_has_password()) s_locked = 1;           /* coming back asks the password */
            s_state = st = next;
            s_dirty = 1;
            klog(LOG_INFO, "lock", "%s", next == LS_OFF ? "screen off" : "screen saver");
        }
    }
    if (st == LS_DESKTOP) return 0;

    uint64_t sec = t / 1000000000ull;
    if (st == LS_SAVER && sec / 8 != s_drawn_sec / 8) {          /* the clock moves every 8 s */
        s_saver_seed = s_saver_seed * 1103515245u + 12345u;
        s_saver_x = (int32_t)((s_saver_seed >> 8) % (fb_get_width() > 300 ? fb_get_width() - 300 : 1));
        s_saver_seed = s_saver_seed * 1103515245u + 12345u;
        s_saver_y = (int32_t)((s_saver_seed >> 8) % (fb_get_height() > 120 ? fb_get_height() - 120 : 1));
        s_dirty = 1;
    }
    if (st == LS_LOCKED && sec != s_drawn_sec) s_dirty = 1;       /* the clock */
    if (!s_dirty) return 1;
    s_dirty = 0;
    s_drawn_sec = sec;
    app_canvas_t c = screen();
    if (st == LS_OFF) app_fill(&c, 0, 0, (int)c.w, (int)c.h, 0xFF000000u);
    else if (st == LS_SAVER) draw_saver(&c);
    else draw_locked(&c);
    fb_swap();
    return 1;
}
