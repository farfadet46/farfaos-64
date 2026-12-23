/* ============================================================================
 * taskmgr.c -- FarfaOS "Gestionnaire des tâches"
 *
 * Pages: Applications (the open windows: Basculer, Fermer), Processus (every
 * task: PID, state, threads, processor share and time; Fin de tâche) and
 * Performances (processor and memory over the last minute).
 * Opened with Ctrl+Maj+Échap, from the Start menu or the taskbar.
 *
 * The processor share comes from the scheduler's tick accounting: each tick
 * charges the running task (never the idle thread), so the busy share is the
 * sum of what every task was charged during the second, over the second.
 *
 * A program (taskmgr.exe): the processes, the windows and the figures come
 * from the applications' service (libfarfa, farfa_abi.h).
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/wm.h"
#include "desktop/farfa_settings.h"
#include "kernel/sched/task.h"
#include "kernel/sched/event.h"
#include "kernel/mm/heap.h"
#include "farfa.h"
#include "kernel/timer.h"
#include "kernel/klog.h"
#include "libc/string.h"

#define TM_NAV_W   220
#define TM_ROW_H   30
#define TM_HIST    60
#define TM_ZONES   96

enum { TMP_APPS, TMP_PROCS, TMP_STARTUP, TMP_PERF, TMP_COUNT };
enum { Z_NONE, Z_NAV = 1, Z_ROW = 10, Z_END = 80, Z_SWITCH, Z_CLOSE, Z_STARTUP };

struct tm_proc {
    int      used;
    uint32_t pid, state, threads;
    char     name[32];
    uint64_t cpu_ns, prev_ns;          /* cumulative, and at the last sample */
    uint32_t pct10;                    /* share in tenths of a percent */
    int      kernel;                   /* a kernel task (no user space): never ended here */
};

struct zone { int32_t x, y, w, h; int id; };

struct taskmgr {
    int            h;
    int            refs;               /* the window + the ticker thread */
    volatile int   closed;
    event_t        wake;               /* the ticker waits on it (set at close) */
    int            page;
    int            hover;
    uint8_t        prev_buttons;
    struct zone    z[TM_ZONES];
    int            nz;
    struct tm_proc p[TASK_MAX];
    struct farfa_win_entry wl[WM_MAX_WINDOWS];   /* the open windows, by handle */
    uint8_t        wl_ok[WM_MAX_WINDOWS];
    struct farfa_sys sys;
    uint64_t       last_ns, last_busy;
    uint32_t       cpu_hist[TM_HIST], mem_hist[TM_HIST];   /* tenths of a percent */
    int            nhist;
    uint32_t       cpu_now;
    int            sel_pid;            /* Processus: selected PID, -1 none */
    int            sel_win;            /* Applications: selected window, -1 none */
    app_dialog_t   dlg;
    char           status[120];
};

static struct taskmgr *s_tm;


/* ---------------------------------------------------------------- sampling */

static const char *state_name(uint32_t s)
{
    switch (s) {
    case TASK_RUNNING: return "En cours";
    case TASK_READY:   return "Pr\xc3\xaat";
    case TASK_BLOCKED: return "En attente";
    case TASK_WAITING: return "En attente";
    case TASK_DEAD:    return "Termin\xc3\xa9";
    default:           return "?";
    }
}

static void sample_windows(struct taskmgr *tm)
{
    struct farfa_win_entry l[WM_MAX_WINDOWS];
    int n = farfa_win_list(l, WM_MAX_WINDOWS);
    memset(tm->wl_ok, 0, sizeof tm->wl_ok);
    for (int i = 0; i < n; i++)
        if (l[i].handle >= 0 && l[i].handle < WM_MAX_WINDOWS) {
            tm->wl[l[i].handle] = l[i];
            tm->wl_ok[l[i].handle] = 1;
        }
}

static const struct farfa_win_entry *win_get(const struct taskmgr *tm, int h)
{
    return (h >= 0 && h < WM_MAX_WINDOWS && tm->wl_ok[h]) ? &tm->wl[h] : NULL;
}

static void sample(struct taskmgr *tm)
{
    static struct farfa_proc list[TASK_MAX];
    uint64_t now = uptime_ns();
    uint64_t dt = tm->last_ns ? now - tm->last_ns : 0;
    /* The machine's own count: a process that came and went between two samples
     * is in no row. */
    memset(&tm->sys, 0, sizeof tm->sys);
    (void)farfa_sys_stats(&tm->sys);
    uint64_t all = tm->sys.busy_ns, busy = all - tm->last_busy;
    tm->last_busy = all;
    dt *= tm->sys.cores + 1u;                               /* what all of them could have done */
    int n = farfa_proc_list(list, TASK_MAX);
    uint8_t seen[TASK_MAX];
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < n; i++) {
        const struct farfa_proc *t = &list[i];
        if (t->pid >= TASK_MAX) continue;
        struct tm_proc *q = &tm->p[t->pid];
        seen[t->pid] = 1;
        uint64_t cpu = t->cpu_ns;
        if (!q->used || q->pid != t->pid || cpu < q->prev_ns) { q->prev_ns = cpu; q->pct10 = 0; }
        else {
            uint64_t d = cpu - q->prev_ns;
            q->pct10 = dt ? (uint32_t)(d * 1000ull / dt) : 0;
            if (q->pct10 > 1000) q->pct10 = 1000;
            q->prev_ns = cpu;
        }
        q->used = 1;
        q->pid = t->pid;
        q->state = t->state;
        q->cpu_ns = cpu;
        q->threads = t->threads;
        q->kernel = t->kernel;
        if (t->pid == 0) {
            memcpy(q->name, "Syst\xc3\xa8me (noyau)", 17);
        } else {
            uint32_t k = 0;
            for (; k < sizeof q->name - 1 && t->name[k]; k++) q->name[k] = t->name[k];
            q->name[k] = 0;
            if (!k) memcpy(q->name, "(sans nom)", 11);
        }
    }
    for (uint32_t pid = 0; pid < TASK_MAX; pid++)
        if (!seen[pid]) tm->p[pid].used = 0;
    sample_windows(tm);
    if (dt) {
        uint32_t cpu = (uint32_t)(busy * 1000ull / dt);
        if (cpu > 1000) cpu = 1000;
        tm->cpu_now = cpu;
        uint64_t tot = tm->sys.total_frames, used = tm->sys.used_frames;
        uint32_t mem = tot ? (uint32_t)(used * 1000ull / tot) : 0;
        if (tm->nhist == TM_HIST) {
            memmove(tm->cpu_hist, tm->cpu_hist + 1, (TM_HIST - 1) * sizeof(uint32_t));
            memmove(tm->mem_hist, tm->mem_hist + 1, (TM_HIST - 1) * sizeof(uint32_t));
            tm->nhist--;
        }
        tm->cpu_hist[tm->nhist] = cpu;
        tm->mem_hist[tm->nhist] = mem;
        tm->nhist++;
    }
    tm->last_ns = now;
}

/* ----------------------------------------------------------------- drawing */

static void zone(struct taskmgr *tm, int32_t x, int32_t y, int32_t w, int32_t h, int id)
{
    if (tm->nz < TM_ZONES) tm->z[tm->nz++] = (struct zone){ x, y, w, h, id };
}

static int hit(const struct taskmgr *tm, int32_t x, int32_t y)
{
    for (int i = tm->nz - 1; i >= 0; i--)
        if (x >= tm->z[i].x && x < tm->z[i].x + tm->z[i].w && y >= tm->z[i].y && y < tm->z[i].y + tm->z[i].h)
            return tm->z[i].id;
    return Z_NONE;
}

static void u64s(uint64_t v, char *o)
{
    char t[24];
    int k = 0, n = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) o[n++] = t[--k];
    o[n] = 0;
}

static void pct(uint32_t tenths, char *o)
{
    u64s(tenths / 10, o);
    uint32_t n = (uint32_t)strlen(o);
    o[n++] = ','; o[n++] = (char)('0' + tenths % 10); o[n++] = ' '; o[n++] = '%'; o[n] = 0;
}

static void cat(char *out, uint32_t cap, const char *s)
{
    uint32_t o = (uint32_t)strlen(out);
    while (*s && o + 1 < cap) out[o++] = *s++;
    out[o] = 0;
}

static void hms(uint64_t ns, char *o)
{
    uint64_t s = ns / 1000000000ull;
    char n[24];
    o[0] = 0;
    u64s(s / 3600, n); cat(o, 24, n); cat(o, 24, ":");
    n[0] = (char)('0' + s / 60 % 60 / 10); n[1] = (char)('0' + s / 60 % 10); n[2] = ':';
    n[3] = (char)('0' + s % 60 / 10); n[4] = (char)('0' + s % 10); n[5] = 0;
    cat(o, 24, n);
}

static void sizes(uint64_t b, char *out)
{
    static const char *u[] = { "o", "Ko", "Mo", "Go", "To" };
    int i = 0;
    uint64_t whole = b, frac = 0;
    while (whole >= 1024 && i < 4) { frac = (whole % 1024) * 10 / 1024; whole /= 1024; i++; }
    u64s(whole, out);
    uint32_t o = (uint32_t)strlen(out);
    if (i > 0 && whole < 100) { out[o++] = ','; out[o++] = (char)('0' + frac); }
    out[o++] = ' ';
    for (const char *p = u[i]; *p; p++) out[o++] = *p;
    out[o] = 0;
}

static void button(struct taskmgr *tm, app_canvas_t *c, int32_t x, int32_t y, const char *label, int id,
                   int enabled, int danger)
{
    int32_t w = app_text_w(label, 14, 0) + 36;
    uint32_t fill = !enabled ? 0xFF2E2E2Eu : danger ? 0xFFC42B1Cu : 0xFF3A3A3Au;
    if (enabled && tm->hover == id) fill = danger ? 0xFFD6402Fu : 0xFF454545u;
    app_round(c, x, y, w, 32, 4, fill);
    if (!danger) app_frame(c, x, y, w, 32, AW_BORDER);
    app_text(c, x + 18, y + 8, label, 14, 0, enabled ? AW_TEXT : 0xFF6A6A6Au);
    if (enabled) zone(tm, x, y, w, 32, id);
}

static void graph(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h, const uint32_t *v, int n,
                  uint32_t color)
{
    app_round(c, x, y, w, h, 6, 0xFF1A1A1Au);
    app_frame(c, x, y, w, h, AW_BORDER);
    for (int g = 1; g < 4; g++) app_fill(c, x + 1, y + h * g / 4, w - 2, 1, 0x12FFFFFFu);
    for (int g = 1; g < 6; g++) app_fill(c, x + w * g / 6, y + 1, 1, h - 2, 0x12FFFFFFu);
    if (n < 1) return;
    /* one column per pixel, the samples spread over the width (newest right) */
    int prev_top = -1;
    for (int32_t px = 0; px < w - 2; px++) {
        /* position in 1/256ths of a sample (no floating point in the kernel) */
        uint32_t pos = (uint32_t)px * (TM_HIST - 1) * 256u / (uint32_t)(w - 3);
        int i = (int)(pos >> 8) - (TM_HIST - n);
        if (i < 0) continue;
        uint32_t val = v[i];
        if (i + 1 < n) {
            uint32_t f = pos & 255u;
            val = (v[i] * (256u - f) + v[i + 1] * f) >> 8;
        }
        int32_t bh = (int32_t)((uint64_t)val * (uint64_t)(h - 4) / 1000u);
        int32_t top = y + h - 2 - bh;
        if (bh > 0) app_fill(c, x + 1 + px, top, 1, bh, (color & 0x00FFFFFFu) | 0x40000000u);
        int32_t a = prev_top < 0 ? top : prev_top;
        int32_t lo = a < top ? a : top, hi = a < top ? top : a;
        app_fill(c, x + 1 + px, lo - 1, 1, hi - lo + 2, color);
        prev_top = top;
    }
}

static void page_procs(struct taskmgr *tm, app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t H)
{
    int32_t cn = x + 12, cp = x + w - 420, cs = x + w - 360, ct = x + w - 255, cc = x + w - 185, cu = x + w - 90;
    app_text(c, cn, y, "Nom", 13, 0, AW_TEXT3);
    app_text(c, cp, y, "PID", 13, 0, AW_TEXT3);
    app_text(c, cs, y, "\xc3\x89tat", 13, 0, AW_TEXT3);
    app_text(c, ct, y, "Threads", 13, 0, AW_TEXT3);
    app_text(c, cc, y, "Processeur", 13, 0, AW_TEXT3);
    app_text(c, cu, y, "Temps UC", 13, 0, AW_TEXT3);
    y += 24;
    app_fill(c, x, y - 4, w, 1, AW_BORDER);
    int rows = 0;
    for (uint32_t pid = 0; pid < TASK_MAX; pid++) {
        struct tm_proc *q = &tm->p[pid];
        if (!q->used) continue;
        if (y + TM_ROW_H > H - 70) break;
        int id = Z_ROW + (int)pid;
        if ((int)pid == tm->sel_pid) app_round(c, x, y, w, TM_ROW_H - 2, 4, AW_SEL);
        else if (tm->hover == id) app_round(c, x, y, w, TM_ROW_H - 2, 4, AW_HOVER);
        app_icon_farfa(c, q->kernel ? FI_SETTINGS : FI_TERMINAL, 16, cn, y + 6);
        int nw = app_text_fit(c, cn + 26, y + 6, cp - cn - 80, q->name, 14, 0, AW_TEXT);
        if (q->kernel && pid) app_text(c, cn + 34 + nw, y + 7, "noyau", 12, 0, AW_TEXT3);
        char n[24];
        u64s(q->pid, n);
        app_text(c, cp, y + 6, n, 14, 0, AW_TEXT2);
        app_text(c, cs, y + 6, state_name(q->state), 14, 0, AW_TEXT2);
        u64s(q->threads, n);
        app_text(c, ct, y + 6, n, 14, 0, AW_TEXT2);
        /* a warm tint on busy tasks, as Windows does */
            if (q->pct10 >= 50)
                app_round(c, cc - 6, y + 2, 90, TM_ROW_H - 6, 3,
                          q->pct10 >= 300 ? 0x50FF8C5Au : 0x30F5C150u);
        pct(q->pct10, n);
        app_text(c, cc, y + 6, n, 14, 0, AW_TEXT);
        hms(q->cpu_ns, n);
        app_text(c, cu, y + 6, n, 14, 0, AW_TEXT2);
        zone(tm, x, y, w, TM_ROW_H - 2, id);
        y += TM_ROW_H;
        rows++;
    }
    int ok = tm->sel_pid > 0 && tm->p[tm->sel_pid].used && !tm->p[tm->sel_pid].kernel;
    button(tm, c, x + w - 150, H - 56, "Fin de t\xc3\xa2" "che", Z_END, ok, 1);
    app_text_fit(c, x, H - 48, w - 170, tm->status[0] ? tm->status :
                 "Les t\xc3\xa2" "ches du noyau (dont le bureau) ne peuvent pas "
                 "\xc3\xaatre arr\xc3\xaat\xc3\xa9" "es.", 13, 0, AW_TEXT3);
    (void)rows;
}

static void page_apps(struct taskmgr *tm, app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t H)
{
    app_text(c, x + 12, y, "Fen\xc3\xaatre", 13, 0, AW_TEXT3);
    app_text(c, x + w - 160, y, "\xc3\x89tat", 13, 0, AW_TEXT3);
    y += 24;
    app_fill(c, x, y - 4, w, 1, AW_BORDER);
    int n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        const struct farfa_win_entry *we = win_get(tm, i);
        if (!we || !we->title[0]) continue;
        if (y + TM_ROW_H > H - 70) break;
        int id = Z_ROW + i;
        if (i == tm->sel_win) app_round(c, x, y, w, TM_ROW_H - 2, 4, AW_SEL);
        else if (tm->hover == id) app_round(c, x, y, w, TM_ROW_H - 2, 4, AW_HOVER);
        int k = we->kind, ic = k == APPK_EXPLORER ? FI_FILES : k == APPK_BROWSER ? FI_WEB :
                k == APPK_SETTINGS ? FI_SETTINGS : k == APPK_TASKMGR ? FI_TASKMGR :
                k == APPK_IMAGEVIEW ? FI_IMAGE : k == APPK_NOTEPAD ? FI_DOC :
                we->terminal ? FI_TERMINAL : FI_APPS;
        app_icon_farfa(c, ic, 16, x + 12, y + 6);
        app_text_fit(c, x + 38, y + 6, w - 220, we->title, 14, 0, AW_TEXT);
        const char *st = (we->flags & WM_FLAG_MINIMIZED) ? "R\xc3\xa9" "duite" :
                         we->focused ? "Au premier plan" : "Ouverte";
        app_text(c, x + w - 160, y + 6, st, 14, 0, AW_TEXT2);
        zone(tm, x, y, w, TM_ROW_H - 2, id);
        y += TM_ROW_H;
        n++;
    }
    int ok = win_get(tm, tm->sel_win) != NULL;
    button(tm, c, x + w - 260, H - 56, "Basculer", Z_SWITCH, ok, 0);
    button(tm, c, x + w - 130, H - 56, "Fermer", Z_CLOSE, ok && tm->sel_win != tm->h, 1);
    char t[48];
    u64s((uint64_t)n, t);
    cat(t, sizeof t, n > 1 ? " fen\xc3\xaatres ouvertes" : " fen\xc3\xaatre ouverte");
    app_text(c, x, H - 48, tm->status[0] ? tm->status : t, 13, 0, AW_TEXT3);
}

/* Au demarrage, ouvrir : memes cles que l'ancienne section des
 * Parametres (lues par boot_desktop.c au demarrage de la session).
 * L'invite de commandes est deliberatement absente : jamais pre-ouverte. */
static const struct { const char *key, *label; } start_items[2] = {
    { "StartWelcome",  "La fen\xc3\xaatre Bienvenue" },
    { "StartGallery",  "La galerie de contr\xc3\xb4les" },
};

/* An on/off switch with its label (same patron as Parametres). */
static int32_t toggle(struct taskmgr *tm, app_canvas_t *c, int32_t x, int32_t y,
                      const char *label, int on, int id)
{
    int32_t tw = app_text_w(label, 14, 0), w = 44 + 12 + tw + 16;
    if (tm->hover == id) app_round(c, x - 8, y - 6, w, 32, 4, AW_HOVER);
    app_round(c, x, y, 40, 20, 10, on ? AW_ACCENT : 0xFF5A5A5Au);
    if (!on) app_round(c, x + 1, y + 1, 38, 18, 9, AW_CARD);
    app_round(c, on ? x + 23 : x + 4, y + 4, 12, 12, 6, on ? 0xFF000000u : AW_TEXT2);
    app_text(c, x + 52, y + 2, label, 14, 0, AW_TEXT);
    zone(tm, x - 8, y - 6, w, 32, id);
    return w;
}

static void page_startup(struct taskmgr *tm, app_canvas_t *c, int32_t x, int32_t y,
                         int32_t w, int32_t H)
{
    int32_t tx = x + 8;
    int i;
    (void)H;
    app_text(c, x, y, "Au d\xc3\xa9marrage, ouvrir", 15, AF_BOLD, AW_TEXT);
    y += 34;
    for (i = 0; i < 2; i++)
        tx += toggle(tm, c, tx, y, start_items[i].label,
                     (int)farfa_get_dword(start_items[i].key, 0), Z_STARTUP + i) + 16;
    y += 44;
    app_text_wrap(c, x, y, w,
                  "Ces fen\xc3\xaatres s'ouvrent automatiquement au prochain "
                  "d\xc3\xa9marrage de la session. L'invite de commandes n'est "
                  "jamais pr\xc3\xa9-ouverte : ouvre-la depuis le menu "
                  "D\xc3\xa9marrer, rubrique Terminal.", 13, 0, AW_TEXT3, 18);
}

static void page_perf(struct taskmgr *tm, app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t H)
{
    char a[32], b[32], line[96];
    int32_t gh = (H - y - 150) / 2;
    if (gh < 80) gh = 80;
    /* processor */
    pct(tm->cpu_now, a);
    app_text(c, x, y, "Processeur", 16, AF_BOLD, AW_TEXT);
    app_text(c, x + w - app_text_w(a, 16, AF_BOLD), y, a, 16, AF_BOLD, AW_ACCENT);
    graph(c, x, y + 28, w, gh, tm->cpu_hist, tm->nhist, AW_ACCENT);
    y += 28 + gh + 8;
    u64s(tm->sys.cpus, a);
    line[0] = 0;
    cat(line, sizeof line, a); cat(line, sizeof line, tm->sys.cpus > 1 ? " c\xc5\x93urs" : " c\xc5\x93ur");
    cat(line, sizeof line, "  \xc2\xb7  60 secondes  \xc2\xb7  part du temps o\xc3\xb9 ils travaillent");
    app_text_fit(c, x, y, w, line, 12, 0, AW_TEXT3);
    y += 28;
    /* memory */
    uint64_t tot = tm->sys.total_frames * 4096ull, used = tm->sys.used_frames * 4096ull;
    sizes(used, a); sizes(tot, b);
    line[0] = 0;
    cat(line, sizeof line, a); cat(line, sizeof line, " / "); cat(line, sizeof line, b);
    app_text(c, x, y, "M\xc3\xa9moire", 16, AF_BOLD, AW_TEXT);
    app_text(c, x + w - app_text_w(line, 16, AF_BOLD), y, line, 16, AF_BOLD, 0xFFC383F0u);
    graph(c, x, y + 28, w, gh, tm->mem_hist, tm->nhist, 0xFFC383F0u);
    y += 28 + gh + 8;
    uint32_t np = 0, nt = 0;
    for (uint32_t i = 0; i < TASK_MAX; i++) if (tm->p[i].used) { np++; nt += tm->p[i].threads; }
    line[0] = 0;
    u64s(np, a); cat(line, sizeof line, a); cat(line, sizeof line, " processus  \xc2\xb7  ");
    u64s(nt, a); cat(line, sizeof line, a); cat(line, sizeof line, " threads  \xc2\xb7  allum\xc3\xa9 depuis ");
    hms(uptime_ns(), a); cat(line, sizeof line, a);
    app_text_fit(c, x, y, w, line, 12, 0, AW_TEXT3);
}

static const struct { const char *label; int icon; } nav[TMP_COUNT] = {
    { "Applications",  FI_APPS },
    { "Processus",     FI_TERMINAL },
    { "D\xc3\xa9marrage",    FI_POWER },
    { "Performances",  FI_TASKMGR },
};

static void tm_paint(int h, void *ctx)
{
    struct taskmgr *tm = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    tm->nz = 0;
    app_fill(&c, 0, 0, W, H, AW_BG);
    app_fill(&c, 0, 0, TM_NAV_W, H, AW_SIDE);
    app_icon_farfa(&c, FI_TASKMGR, 24, 20, 20);
    app_text(&c, 54, 23, "Gestionnaire", 15, AF_BOLD, AW_TEXT);
    for (int i = 0; i < TMP_COUNT; i++) {
        int32_t y = 76 + i * 42;
        int id = Z_NAV + i;
        if (i == tm->page) {
            app_round(&c, 10, y, TM_NAV_W - 20, 38, 5, AW_HOVER);
            app_round(&c, 10, y + 10, 3, 18, 2, AW_ACCENT);
        } else if (tm->hover == id) {
            app_round(&c, 10, y, TM_NAV_W - 20, 38, 5, 0x0CFFFFFFu);
        }
        app_icon_farfa(&c, nav[i].icon, 16, 26, y + 11);
        app_text(&c, 54, y + 11, nav[i].label, 14, 0, AW_TEXT);
        zone(tm, 10, y, TM_NAV_W - 20, 38, id);
    }
    int32_t x = TM_NAV_W + 28, w = W - x - 28;
    app_text(&c, x, 20, nav[tm->page].label, 24, AF_BOLD, AW_TEXT);
    int32_t y = 70;
    if (tm->page == TMP_PROCS) page_procs(tm, &c, x, y, w, H);
    else if (tm->page == TMP_APPS) page_apps(tm, &c, x, y, w, H);
    else if (tm->page == TMP_STARTUP) page_startup(tm, &c, x, y, w, H);
    else page_perf(tm, &c, x, y, w, H);
    app_dialog_paint(&c, &tm->dlg);
}

/* ------------------------------------------------------------------- input */

static void end_task(struct taskmgr *tm)
{
    int pid = tm->sel_pid;
    if (pid <= 0 || farfa_proc_kill((uint32_t)pid) != 0) {
        memcpy(tm->status, "Ce processus n'existe plus.", 28);
        return;
    }
    klog(LOG_INFO, "taskmgr", "task %u ended from the task manager", (uint64_t)(uint32_t)pid);
    tm->status[0] = 0;
    cat(tm->status, sizeof tm->status, "Processus arr\xc3\xaat\xc3\xa9 : ");
    cat(tm->status, sizeof tm->status, tm->p[pid].name);
    tm->sel_pid = -1;
    sample(tm);
}

static void click(struct taskmgr *tm, int id)
{
    if (id >= Z_NAV && id < Z_NAV + TMP_COUNT) { tm->page = id - Z_NAV; tm->status[0] = 0; return; }
    if (id >= Z_STARTUP && id < Z_STARTUP + 2) {
        const char *k = start_items[id - Z_STARTUP].key;
        farfa_set_dword(k, farfa_get_dword(k, 0) ? 0 : 1);
        tm->status[0] = 0;
        return;
    }
    if (id >= Z_ROW && id < Z_ROW + 64) {
        if (tm->page == TMP_PROCS) tm->sel_pid = id - Z_ROW;
        else tm->sel_win = id - Z_ROW;
        tm->status[0] = 0;
        return;
    }
    if (id == Z_END && tm->sel_pid > 0 && !tm->p[tm->sel_pid].kernel) {
        char t[200];
        t[0] = 0;
        cat(t, sizeof t, "\xc2\xab ");
        cat(t, sizeof t, tm->p[tm->sel_pid].name);
        cat(t, sizeof t, " \xc2\xbb sera arr\xc3\xaat\xc3\xa9 tout de suite. "
                         "Ce qu\'il n\'a pas enregistr\xc3\xa9 sera perdu. "
                         "Arr\xc3\xaater une t\xc3\xa2" "che du syst\xc3\xa8me peut rendre FarfaOS instable.");
        app_dialog_show(&tm->dlg, 1, "Arr\xc3\xaater ce processus ?", t, "Fin de t\xc3\xa2" "che", "Annuler", 1);
        return;
    }
    int sw = tm->sel_win;
    const struct farfa_win_entry *we = win_get(tm, sw);
    if ((id == Z_SWITCH || id == Z_CLOSE) && we) {
        if (id == Z_SWITCH) {
            (void)farfa_win_switch(sw, we->gen);
        } else if (sw != tm->h) {
            (void)farfa_win_close(sw, we->gen);     /* as its close button: it may ask first */
            tm->sel_win = -1;
        }
        sample_windows(tm);
    }
}

static void tm_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct taskmgr *tm = ctx;
    int pressed = (buttons & 1) && !(tm->prev_buttons & 1);
    tm->prev_buttons = buttons;
    if (tm->dlg.open) {
        int hv = tm->dlg.hover;
        int r = app_dialog_mouse(&tm->dlg, (int32_t)wm_get_client_width(h), (int32_t)appwin_client_h(h),
                                 cx, cy, pressed);
        if (r == APP_DLG_YES) end_task(tm);
        if (r != APP_DLG_NONE || hv != tm->dlg.hover) appwin_invalidate(h);
        return;
    }
    int hv = hit(tm, cx, cy);
    if (hv != tm->hover) { tm->hover = hv; appwin_invalidate(h); }
    if (!pressed || !hv) return;
    click(tm, hv);
    appwin_invalidate(h);
}

static int tm_key(int h, void *ctx, const appkey_t *k)
{
    struct taskmgr *tm = ctx;
    (void)h;
    if (tm->dlg.open) {
        int r = app_dialog_key(&tm->dlg, k);
        if (r == APP_DLG_YES) end_task(tm);
        return 1;
    }
    if (k->code == AK_TAB) { tm->page = (tm->page + 1) % TMP_COUNT; return 1; }
    if (k->code == AK_DELETE && tm->page == TMP_PROCS) { click(tm, Z_END); return 1; }
    if (k->code == AK_ESC) { wm_destroy_window(tm->h); return 1; }
    if ((k->code == AK_DOWN || k->code == AK_UP) && tm->page == TMP_PROCS) {
        int d = k->code == AK_DOWN ? 1 : -1, p = tm->sel_pid;
        for (int step = 0; step < TASK_MAX; step++) {
            p = (p + d + TASK_MAX) % TASK_MAX;
            if (tm->p[p].used) { tm->sel_pid = p; break; }
        }
        return 1;
    }
    return 0;
}

static void put_ref(struct taskmgr *tm)
{
    if (__atomic_sub_fetch(&tm->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(tm);
}

/* The compositor paints only when something changed: this thread asks for a
 * frame each second so the figures move on a quiet desktop. */
static void ticker_main(void *arg)
{
    struct taskmgr *tm = arg;
    while (!tm->closed) {
        (void)event_wait_timeout(&tm->wake, 1000);
        if (!tm->closed) appwin_invalidate(tm->h);
    }
    put_ref(tm);
}

static void tm_tick(int h, void *ctx)
{
    struct taskmgr *tm = ctx;
    if (uptime_ns() - tm->last_ns >= 1000000000ull) {
        sample(tm);
        appwin_invalidate(h);
    }
}

static void tm_destroyed(int h, void *ctx)
{
    struct taskmgr *tm = ctx;
    (void)h;
    if (s_tm == tm) s_tm = NULL;
    tm->closed = 1;
    event_set(&tm->wake);
    put_ref(tm);
}

/* ---- menu bar ---- */
static const app_menubar_entry_t tm_bar[] = {
    { "Fichier", 'f' }, { "Affichage", 'h' }, { "T\xc3\xa2" "che", 't' }, { "Aide", 'a' },
};

static int tm_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct taskmgr *tm = ctx;
    int n = 0;
    int sw = tm->sel_win;
    uint8_t win = (uint8_t)(tm->page == TMP_APPS && win_get(tm, sw) != NULL);
    uint8_t proc = (uint8_t)(tm->page == TMP_PROCS && tm->sel_pid > 0 && tm->p[tm->sel_pid].used &&
                             !tm->p[tm->sel_pid].kernel);
    (void)h;
    if (max < TMP_COUNT + 2) return 0;
    switch (menu) {
    case 0:
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 0, APP_ICON(ICON_CLOSE), "Alt+F4" };
        break;
    case 1:
        for (int i = 0; i < TMP_COUNT; i++)
            it[n++] = (app_menu_item_t){ nav[i].label, Z_NAV + i, 1, 0, i == tm->page ? APP_ICON(ICON_CHECK) : 0,
                                         i == 0 ? "Tab" : NULL };
        break;
    case 2:
        it[n++] = (app_menu_item_t){ "Basculer vers", Z_SWITCH, win, 0, 0, NULL };
        it[n++] = (app_menu_item_t){ "Fermer la fen\xc3\xaatre", Z_CLOSE, (uint8_t)(win && sw != tm->h), 0, 0, NULL };
        it[n++] = (app_menu_item_t){ "Fin de t\xc3\xa2" "che", Z_END, proc, 1, APP_ICON(ICON_DELETE), "Suppr" };
        break;
    default:
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 0, APP_ICON(ICON_INFO), NULL };
        break;
    }
    return n;
}

static void tm_menu_cmd(int h, void *ctx, int id)
{
    click((struct taskmgr *)ctx, id);
    appwin_invalidate(h);
}

static const appwin_ops_t tm_ops = {
    .paint = tm_paint, .mouse = tm_mouse, .key = tm_key, .wheel = NULL,
    .tick = tm_tick, .destroyed = tm_destroyed,
    .menu_items = tm_menu_items, .menu_cmd = tm_menu_cmd,
};

void taskmgr_open(void)
{
    if (s_tm) {
        if (wm_get_window_flags(s_tm->h) & WM_FLAG_MINIMIZED) wm_restore(s_tm->h);
        wm_raise_window(s_tm->h);
        wm_focus_window(s_tm->h);
        return;
    }
    struct taskmgr *tm = kmalloc_zeroed(sizeof *tm);
    if (!tm) return;
    int h = wm_create_window("Gestionnaire des t\xc3\xa2" "ches", 300, 140, 1000, 620, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(tm); return; }
    tm->h = h;
    tm->page = TMP_PROCS;
    tm->sel_pid = -1;
    tm->sel_win = -1;
    sample(tm);
    if (appwin_attach(h, &tm_ops, tm)) { wm_destroy_window(h); kfree(tm); return; }
    appwin_set_kind(h, APPK_TASKMGR);
    appwin_set_menubar(h, tm_bar, 4);
    s_tm = tm;
    tm->refs = 1;
    event_init(&tm->wake, "taskmgr", EVENT_AUTO_RESET, 0);
    __atomic_add_fetch(&tm->refs, 1, __ATOMIC_ACQ_REL);
    if (kthread_create_detached(ticker_main, tm, 16384u) < 0) __atomic_sub_fetch(&tm->refs, 1, __ATOMIC_ACQ_REL);
    wm_raise_window(h);
    wm_focus_window(h);
}

/* taskmgr.exe: one window; a second start shows it (farfa_on_open). */
static void tm_again(int arg)
{
    (void)arg;
    if (s_tm) appwin_invalidate(s_tm->h);
}

int farfa_app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    farfa_on_open(tm_again);
    taskmgr_open();
    return s_tm ? 0 : 1;
}
