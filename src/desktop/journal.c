/* ============================================================================
 * journal.c -- the Journal du système. See include/desktop/journal.h.
 *
 * The last entries of the kernel's log (klog_copy_recent), newest at the
 * bottom, coloured by level; "Erreurs seulement" keeps the warnings and the
 * errors. "Enregistrer" writes the whole log as text to the first other
 * drive that takes a file (a USB stick: D:, E:...), else to Documents.
 * ============================================================================ */

#include "desktop/journal.h"
#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "kernel/fs/vfs.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"

#define J_MAX     KLOG_RING_SIZE
#define J_LINE_H  18
#define J_HEAD_H  92

struct journal {
    int          h;
    klog_entry_t *e;
    uint32_t     n;
    int          errors_only;
    int32_t      scroll;            /* lines from the bottom */
    int          hover;             /* 1 errors, 2 save, 3 refresh */
    char         headline[200];
    char         msg[160];
};

static struct journal *s_j;
static char s_req[200];
static volatile int s_req_pending;
static DEFINE_SPINLOCK(s_req_lock);

static void load(struct journal *j)
{
    for (int tries = 0; tries < 4; tries++) {
        j->n = klog_copy_recent(j->e, J_MAX);
        if (j->n) break;
    }
}

static int shown(const struct journal *j, uint32_t i)
{
    return !j->errors_only || j->e[i].level >= LOG_WARN;
}

static const char *lvl(log_level_t l)
{
    return l >= LOG_ERROR ? "ERREUR" : l == LOG_WARN ? "ATTENTION" : "info";
}

static uint32_t lvl_col(log_level_t l)
{
    return l >= LOG_ERROR ? 0xFFFF7B7Bu : l == LOG_WARN ? 0xFFFFD166u : AW_TEXT2;
}

static void line_text(const klog_entry_t *e, char *out, uint32_t cap)
{
    uint32_t t = e->timestamp;                   /* 10 ms units */
    snprintf(out, cap, "%5u.%02u  cpu%u  %-9s %s: %s", t / 100, t % 100, (unsigned)e->cpu_id, lvl(e->level),
             e->subsystem ? e->subsystem : "?", e->message);
}

/* ------------------------------------------------------------- saving */

static void save(struct journal *j)
{
    char path[64];
    struct vfs_node *f = NULL;
    for (char d = 'D'; d <= 'Z' && !f; d++) {
        if (!vfs_get_drive_root(d)) continue;
        snprintf(path, sizeof path, "%c:\\farfaos-journal.txt", d);
        f = vfs_open(path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    }
    if (!f) {
        strlcpy(path, "C:\\Users\\Default\\Documents\\farfaos-journal.txt", sizeof path);
        f = vfs_open(path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    }
    if (!f) {
        snprintf(j->msg, sizeof j->msg, "Impossible d'enregistrer le journal.");
        return;
    }
    char line[400];
    uint32_t off = 0;
    int ok = 1;
    for (uint32_t i = 0; i < j->n && ok; i++) {
        line_text(&j->e[i], line, sizeof line - 2);
        uint32_t l = (uint32_t)strlen(line);
        line[l++] = '\r';
        line[l++] = '\n';
        ok = vfs_write(f, off, l, (const uint8_t *)line) == (int)l;
        off += l;
    }
    vfs_flush(f);
    vfs_close(f);
    klog(ok ? LOG_INFO : LOG_WARN, "journal", "saved to %s (%u bytes)", path, off);
    snprintf(j->msg, sizeof j->msg,
             ok ? "Enregistr\xc3\xa9 dans %s" : "\xc3\x89" "criture incompl\xc3\xa8te : %s", path);
}

/* ------------------------------------------------------------ the window */

static void button_at(app_canvas_t *c, int32_t x, int32_t y, const char *t, int on, int hover)
{
    int32_t w = app_text_w(t, 13, 0) + 24;
    app_round(c, x, y, w, 28, 4, on ? AW_ACCENT : hover ? 0xFF4A4A4Au : 0xFF3A3A3Au);
    app_text(c, x + 12, y + 6, t, 13, 0, on ? 0xFF000000u : AW_TEXT);
}

static int32_t bw(const char *t) { return app_text_w(t, 13, 0) + 24; }

static const char *const B_ERR = "Erreurs seulement";
static const char *const B_SAVE = "Enregistrer";
static const char *const B_NEW = "Actualiser";

static void paint(int h, void *ctx)
{
    struct journal *j = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    app_fill(&c, 0, 0, W, H, 0xFF151515u);
    app_fill(&c, 0, 0, W, J_HEAD_H, AW_BG);
    if (j->headline[0]) {
        app_text_fit(&c, 16, 12, W - 32, j->headline, 14, AF_BOLD, 0xFFFFD166u);
    } else {
        app_text_fit(&c, 16, 12, W - 32,
                     "Ce que le syst\xc3\xa8me a not\xc3\xa9, du plus ancien au plus r\xc3\xa9" "cent.",
                     14, 0, AW_TEXT2);
    }
    int32_t x = 16, y = 44;
    button_at(&c, x, y, B_ERR, j->errors_only, j->hover == 1); x += bw(B_ERR) + 8;
    button_at(&c, x, y, B_SAVE, 0, j->hover == 2); x += bw(B_SAVE) + 8;
    button_at(&c, x, y, B_NEW, 0, j->hover == 3); x += bw(B_NEW) + 16;
    if (j->msg[0]) app_text_fit(&c, x, y + 6, W - x - 16, j->msg, 13, 0, AW_TEXT2);

    /* the lines, newest at the bottom, scroll lines up from it */
    int32_t rows = (H - J_HEAD_H - 8) / J_LINE_H;
    static uint32_t idx[J_MAX];          /* the compositor alone paints */
    uint32_t k = 0;
    for (uint32_t i = 0; i < j->n; i++) if (shown(j, i)) idx[k++] = i;
    if (j->scroll > (int32_t)k - rows) j->scroll = (int32_t)k - rows;
    if (j->scroll < 0) j->scroll = 0;
    int32_t first = (int32_t)k - rows - j->scroll;
    if (first < 0) first = 0;
    char line[400];
    for (int32_t r = 0; r < rows && first + r < (int32_t)k; r++) {
        const klog_entry_t *e = &j->e[idx[first + r]];
        line_text(e, line, sizeof line);
        app_text_fit(&c, 12, J_HEAD_H + 4 + r * J_LINE_H, W - 24, line, 12, 0, lvl_col(e->level));
    }
    if (!k) app_text(&c, 16, J_HEAD_H + 12, "Rien \xc3\xa0 montrer.", 13, 0, AW_TEXT3);
}

static int hit(struct journal *j, int32_t mx, int32_t my)
{
    (void)j;
    if (my < 44 || my >= 72) return 0;
    int32_t x = 16;
    if (mx >= x && mx < x + bw(B_ERR)) return 1;
    x += bw(B_ERR) + 8;
    if (mx >= x && mx < x + bw(B_SAVE)) return 2;
    x += bw(B_SAVE) + 8;
    if (mx >= x && mx < x + bw(B_NEW)) return 3;
    return 0;
}

static uint8_t s_prev_buttons;

static void mouse(int h, void *ctx, int32_t mx, int32_t my, uint8_t buttons)
{
    struct journal *j = ctx;
    int hv = hit(j, mx, my);
    int press = (buttons & 1) && !(s_prev_buttons & 1);
    s_prev_buttons = buttons;
    if (hv != j->hover) { j->hover = hv; appwin_invalidate(h); }
    if (!press) return;
    if (hv == 1) { j->errors_only = !j->errors_only; j->scroll = 0; }
    else if (hv == 2) save(j);
    else if (hv == 3) { load(j); j->scroll = 0; j->msg[0] = 0; }
    else return;
    appwin_invalidate(h);
}

static void wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct journal *j = ctx;
    (void)cx; (void)cy;
    j->scroll -= notches * 3;
    appwin_invalidate(h);
}

static int key(int h, void *ctx, const appkey_t *k)
{
    struct journal *j = ctx;
    int32_t page = ((int32_t)wm_get_client_height(h) - J_HEAD_H) / J_LINE_H - 1;
    switch (k->code) {
    case AK_UP:    j->scroll += 1; break;
    case AK_DOWN:  j->scroll -= 1; break;
    case AK_PGUP:  j->scroll += page; break;
    case AK_PGDN:  j->scroll -= page; break;
    case AK_HOME:  j->scroll = J_MAX; break;
    case AK_END:   j->scroll = 0; break;
    case AK_ESC:   wm_destroy_window(h); return 1;
    default: return 0;
    }
    appwin_invalidate(h);
    return 1;
}

static void destroyed(int h, void *ctx)
{
    struct journal *j = ctx;
    (void)h;
    if (s_j == j) s_j = NULL;
    kfree(j->e);
    kfree(j);
}

static const appwin_ops_t ops = {
    .paint = paint, .mouse = mouse, .wheel = wheel, .key = key, .destroyed = destroyed,
};

void journal_open(const char *headline)
{
    if (s_j) {
        if (headline) strlcpy(s_j->headline, headline, sizeof s_j->headline);
        load(s_j);
        s_j->scroll = 0;
        appwin_invalidate(s_j->h);
        wm_raise_window(s_j->h);
        wm_focus_window(s_j->h);
        return;
    }
    struct journal *j = kmalloc_zeroed(sizeof *j);
    if (!j) return;
    j->e = kmalloc(sizeof(klog_entry_t) * J_MAX);
    if (!j->e) { klog(LOG_WARN, "journal", "no memory"); kfree(j); return; }
    if (headline) strlcpy(j->headline, headline, sizeof j->headline);
    load(j);
    int h = wm_create_window("Journal du syst\xc3\xa8me", 90, 60, 980, 620, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(j->e); kfree(j); return; }
    j->h = h;
    if (appwin_attach(h, &ops, j)) { wm_destroy_window(h); kfree(j->e); kfree(j); return; }
    s_j = j;
    klog(LOG_INFO, "journal", "opened (%u entries)", j->n);
    wm_raise_window(h);
    wm_focus_window(h);
}

void journal_request(const char *headline)
{
    uint64_t irq;
    spin_lock_irqsave(&s_req_lock, &irq);
    strlcpy(s_req, headline ? headline : "", sizeof s_req);
    s_req_pending = 1;
    spin_unlock_irqrestore(&s_req_lock, irq);
    wm_mark_dirty();
}

void journal_poll(void)
{
    char t[200];
    uint64_t irq;
    if (!__atomic_load_n(&s_req_pending, __ATOMIC_ACQUIRE)) return;
    spin_lock_irqsave(&s_req_lock, &irq);
    memcpy(t, s_req, sizeof t);
    s_req_pending = 0;
    spin_unlock_irqrestore(&s_req_lock, irq);
    journal_open(t[0] ? t : NULL);
}
