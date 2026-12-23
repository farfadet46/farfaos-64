/* ============================================================================
 * settings.c -- FarfaOS "Paramètres"
 *
 * Pages: Système (processor, memory, screen, restart/shut down),
 * Personnalisation (wallpaper and its fit, accent colour), Réseau et
 * Internet (address, gateway, DNS, a connection test), Heure et langue
 * (time zone, keyboard layout with a field to try it), Stockage (drives,
 * Corbeille) and À propos. See include/desktop/farfa_settings.h.
 *
 * The page is drawn immediate-mode: paint() records the clickable zones it
 * draws, and the mouse handler looks the pointer up in them.
 * ============================================================================ */

#include "desktop/farfa_settings.h"
#include "desktop/appwin.h"
#include "desktop/desktop.h"
#include "desktop/fileops.h"
#include "desktop/farfa_icons.h"
#include "desktop/wm.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/net/net.h"
#include "kernel/net/nic.h"
#include "kernel/net/dns.h"
#include "kernel/net/ntp_client.h"
#include "kernel/net/tcp.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/task.h"
#include "kernel/smp.h"
#include "kernel/cpuid.h"
#include "kernel/time.h"
#include "kernel/time/timezone.h"
#include "kernel/timer.h"
#include "kernel/image.h"
#include "kernel/boot_info.h"
#include "kernel/klog.h"
#include "build_info.h"
#include "registry.h"
#include "gfx.h"
#include "libc/string.h"

/* ------------------------------------------------------------ the settings */

const uint32_t farfa_accents[FARFA_ACCENTS] = {
    0xFF4CC2FFu, 0xFF60CDFFu, 0xFF8E8CF8u, 0xFFC383F0u,
    0xFFF075A7u, 0xFFFF8C5Au, 0xFFF5C150u, 0xFF6CCB5Fu,
};
const char *const farfa_accent_names[FARFA_ACCENTS] = {
    "Bleu FarfaOS", "Ciel", "Lavande", "Orchid\xc3\xa9\x65", "Rose", "Corail", "Ambre", "Menthe",
};

/* The settings store: HKLM\SOFTWARE\FarfaOS\Settings, in the persisted
 * registry (the SOFTWARE hive). String settings are REG_SZ values, numeric
 * ones REG_DWORD. The hives are loaded once by farfa_settings_apply() before
 * the desktop reads anything; until then the key is simply absent and every
 * get falls back to its default, exactly as on a first boot. */
#define SET_STR_MAX 160

static int farfa_settings_key_open(int writable, HKEY *out)
{
    if (writable)
        return RegCreateKeyEx(HKEY_LOCAL_MACHINE, FARFA_SETTINGS_KEY, 0, NULL, 0,
                              KEY_ALL_ACCESS, NULL, out, NULL) == ERROR_SUCCESS;
    return RegOpenKeyEx(HKEY_LOCAL_MACHINE, FARFA_SETTINGS_KEY, 0, KEY_READ, out) == ERROR_SUCCESS;
}

int farfa_get_str(const char *name, char *out, uint32_t cap)
{
    char tmp[SET_STR_MAX];
    HKEY k;
    int ok;
    uint32_t l;
    if (!cap) return 0;
    out[0] = 0;
    if (!farfa_settings_key_open(0, &k)) return 0;
    ok = RegGetString(k, name, tmp, sizeof tmp) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (!ok) return 0;
    l = (uint32_t)strlen(tmp);
    if (l >= cap) l = cap - 1;
    memcpy(out, tmp, l);
    out[l] = 0;
    return 1;
}

void farfa_set_str(const char *name, const char *value)
{
    char tmp[SET_STR_MAX];
    uint32_t l = (uint32_t)strlen(value), i;
    HKEY k;
    for (i = 0; i < l && i < SET_STR_MAX - 1; i++)
        if (value[i] == '\n' || value[i] == '\r') break;
    l = i;
    memcpy(tmp, value, l);
    tmp[l] = 0;
    if (!farfa_settings_key_open(1, &k)) {
        klog(LOG_WARN, "settings", "cannot open %s", FARFA_SETTINGS_KEY);
        return;
    }
    if (RegSetString(k, name, tmp) != ERROR_SUCCESS)
        klog(LOG_WARN, "settings", "cannot write %s", name);
    RegCloseKey(k);
}

uint32_t farfa_get_dword(const char *name, uint32_t def)
{
    uint32_t v;
    HKEY k;
    if (!farfa_settings_key_open(0, &k)) return def;
    if (RegGetDword(k, name, &v) != ERROR_SUCCESS) {
        RegCloseKey(k);
        return def;
    }
    RegCloseKey(k);
    return v;
}

void farfa_set_dword(const char *name, uint32_t value)
{
    HKEY k;
    if (!farfa_settings_key_open(1, &k)) {
        klog(LOG_WARN, "settings", "cannot open %s", FARFA_SETTINGS_KEY);
        return;
    }
    if (RegSetDword(k, name, value) != ERROR_SUCCESS)
        klog(LOG_WARN, "settings", "cannot write %s", name);
    RegCloseKey(k);
    /* See farfa_set_str: persist immediately, hard power-off included. */
    (void)registry_flush_checked();
}

static void reg_put_theme(const char *name, const char *value)
{
    HKEY k;
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Theme", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL)
        == ERROR_SUCCESS) {
        RegSetString(k, name, value);
        RegCloseKey(k);
    }
}

void farfa_settings_apply(void)
{
    /* The test suite expects the stock behaviour (US keys, UTC, a registry
     * that starts from its defaults). */
    if (g_boot_info.config.test) return;
    /* FarfaOS: the registry is kept on disk. Its hive files
     * (C:\FarfaOS\System\Config\Registry\*.hive) are read back now; from
     * here on the compositor saves a changed hive within a few seconds, and
     * shutting down or restarting saves them all. */
    registry_load_hives();
    uint32_t acc = farfa_get_dword("AccentColor", farfa_accents[0]);
    aw_accent = acc | 0xFF000000u;
    app_set_text_scale((int)farfa_get_dword("TextScale", 100));
    keyboard_set_layout((int)farfa_get_dword("KeyboardLayout", KB_LAYOUT_FR));
    /* Paris time (winter) until a zone is chosen in Paramètres. */
    time_set_timezone((int16_t)(int32_t)farfa_get_dword("TimeZoneMinutes", 60));
    /* the wallpaper: the desktop reads it from the registry right after */
    char wp[160], mode[16];
    if (farfa_get_str("Wallpaper", wp, sizeof wp) && wp[0]) {
        reg_put_theme("Wallpaper", wp);
        if (farfa_get_str("WallpaperMode", mode, sizeof mode) && mode[0]) reg_put_theme("WallpaperMode", mode);
    }
}

/* ---------------------------------------------------------------- the window */

#define ST_NAV_W   260
#define ST_HEAD_H  76     /* titre de page : le contenu defile dessous */
#define ST_PAD     32
#define ST_ROW_H   56
#define ST_ZONES   96
#define ST_WP_MAX  8

struct zone { int32_t x, y, w, h; int id; };

enum {
    Z_NONE = 0, Z_NAV = 1, Z_NETTEST = 20, Z_TZ_MINUS, Z_TZ_PLUS,
    Z_KBFIELD, Z_EMPTYBIN, Z_EXPLORE_C, Z_CLK_HM = 33, Z_CLK_HP, Z_CLK_MM, Z_CLK_MP,
    Z_DEF_TEXT, Z_DEF_IMAGE, Z_DEF_HTML, Z_NTP_SYNC = 50, Z_TXTSCALE,
    Z_WP = 40, Z_FIT = 60, Z_ACC = 70, Z_KB = 80, Z_DRIVE = 90,
};

static const struct { const char *file, *label; } wallpapers[ST_WP_MAX] = {
    { "farfaos-lueur-sombre",      "Lueur (sombre)" },
    { "farfaos-lueur-clair",       "Lueur (clair)" },
    { "farfaos-aurore-sombre",     "Aurore (sombre)" },
    { "farfaos-aurore-clair",      "Aurore (clair)" },
    { "farfaos-crepuscule-sombre", "Cr\xc3\xa9puscule (sombre)" },
    { "farfaos-crepuscule-clair",  "Cr\xc3\xa9puscule (clair)" },
    { "silk-dark",                 "Soie (sombre)" },
    { "silk-light",                "Soie (clair)" },
};
static const struct { const char *mode, *label; } fits[] = {
    { "fill", "Remplir" }, { "fit", "Ajuster" }, { "stretch", "\xc3\x89tirer" }, { "center", "Centrer" },
};
#define FIT_N 4

/* FarfaOS: text size (accessibility). The scale lives in appwin font(),
 * so every app canvas grows at once; saved in the registry at once. */
static const int txt_scales[] = { 100, 125, 150, 200 };
static const char *const txt_scale_labels[] = {
    "Normale (100 %)", "Grande (125 %)", "Tr\xc3\xa8s grande (150 %)", "Maximum (200 %)"
};
#define WP_DIR "C:\\FarfaOS\\Web\\Wallpaper\\"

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
    struct zone  z[ST_ZONES];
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
};

static void clamp_scroll_st(struct settings *st)
{
    int32_t max = st->content_h - st->view_h;
    if (max < 0) max = 0;
    if (st->scroll > max) st->scroll = max;
    if (st->scroll < 0) st->scroll = 0;
}

static struct settings *s_open;           /* one Paramètres window */

static void put_ref(struct settings *st)
{
    if (__atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        for (int i = 0; i < ST_WP_MAX; i++) if (st->thumb[i].pixels) image_free(&st->thumb[i]);
        kfree(st);
    }
}

static void thumbs_main(void *arg)
{
    struct settings *st = arg;
    for (int i = 0; i < ST_WP_MAX; i++) {
        char p[128];
        uint32_t o = 0;
        const char *a = WP_DIR "thumbs\\";
        while (*a) p[o++] = *a++;
        for (const char *b = wallpapers[i].file; *b; b++) p[o++] = *b;
        memcpy(p + o, ".jpg", 5);
        image_t im;
        if (image_load(&im, p) == 0) st->thumb[i] = im;
    }
    __atomic_store_n(&st->thumbs_ready, 1, __ATOMIC_RELEASE);
    appwin_invalidate(st->h);
    put_ref(st);
}

static void net_test_main(void *arg)
{
    struct settings *st = arg;
    char r[160];
    uint32_t o = 0;
    r[0] = 0;
#define PUT(s_) do { const char *q_ = (s_); while (*q_ && o + 1 < sizeof r) r[o++] = *q_++; r[o] = 0; } while (0)
    if (!net_cfg.configured) {
        PUT("Pas d'adresse r\xc3\xa9seau : aucune carte n'a obtenu de configuration (DHCP).");
    } else {
        uint64_t t0 = uptime_ns();
        uint32_t ip = 0;
        int rc = dns_resolve("github.com", &ip, 5000);
        if (rc) {
            PUT("\xc3\x89" "chec : le nom github.com n'a pas pu \xc3\xaatre r\xc3\xa9solu (DNS).");
        } else {
            int h = tcp_connect(ip, 80, 5000);
            uint64_t ms = (uptime_ns() - t0) / 1000000ull;
            if (h < 0) {
                PUT("Le DNS r\xc3\xa9pond, mais github.com ne r\xc3\xa9pond pas sur le port 80.");
            } else {
                tcp_close(h);
                char n[12];
                int k = 0;
                uint64_t v = ms;
                do { n[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 11);
                PUT("Connect\xc3\xa9 \xc3\xa0 Internet : github.com a r\xc3\xa9pondu en ");
                while (k) { char c[2] = { n[--k], 0 }; PUT(c); }
                PUT(" ms.");
            }
        }
    }
#undef PUT
    memcpy(st->net_result, r, sizeof r);
    __atomic_store_n(&st->net_busy, 0, __ATOMIC_RELEASE);
    appwin_invalidate(st->h);
    put_ref(st);
}

/* ------------------------------------------------------------------ drawing */

static void zone(struct settings *st, int32_t x, int32_t y, int32_t w, int32_t h, int id)
{
    int32_t x0 = x + st->zdx, y0 = y + st->zdy, x1 = x0 + w, y1 = y0 + h;
    if (x0 < st->zclip_x0) x0 = st->zclip_x0;
    if (y0 < st->zclip_y0) y0 = st->zclip_y0;
    if (x1 > st->zclip_x1) x1 = st->zclip_x1;
    if (y1 > st->zclip_y1) y1 = st->zclip_y1;
    if (x1 <= x0 || y1 <= y0) return;              /* scrolled out of view */
    if (st->nz < ST_ZONES) st->z[st->nz++] = (struct zone){ x0, y0, x1 - x0, y1 - y0, id };
}

static int hit(const struct settings *st, int32_t x, int32_t y)
{
    for (int i = st->nz - 1; i >= 0; i--)
        if (x >= st->z[i].x && x < st->z[i].x + st->z[i].w && y >= st->z[i].y && y < st->z[i].y + st->z[i].h)
            return st->z[i].id;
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

static void ipv4s(uint32_t be, char *o)
{
    const uint8_t *b = (const uint8_t *)&be;
    int n = 0;
    for (int i = 0; i < 4; i++) {
        char t[4];
        u64s(b[i], t);
        for (char *p = t; *p; p++) o[n++] = *p;
        if (i < 3) o[n++] = '.';
    }
    o[n] = 0;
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

static void cat(char *out, uint32_t cap, const char *s)
{
    uint32_t o = (uint32_t)strlen(out);
    while (*s && o + 1 < cap) out[o++] = *s++;
    out[o] = 0;
}

/* A setting row: label left, value right. */
static void row(app_canvas_t *c, int32_t x, int32_t y, int32_t w, const char *label, const char *value)
{
    app_round(c, x, y, w, ST_ROW_H - 4, 6, AW_CARD);
    app_text(c, x + 20, y + (ST_ROW_H - 4 - app_text_h(14, 0)) / 2 + 1, label, 14, 0, AW_TEXT);
    if (value) {
        int vw = app_text_w(value, 14, 0);
        int maxw = w - 60 - app_text_w(label, 14, 0);
        if (vw > maxw) vw = maxw;
        app_text_fit(c, x + w - 20 - vw, y + (ST_ROW_H - 4 - app_text_h(14, 0)) / 2 + 1, maxw, value, 14, 0, AW_TEXT2);
    }
}

/* A push button; primary: accent filled. Registers its zone. */
static void button(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, const char *label,
                   int id, int primary, int enabled)
{
    int32_t w = app_text_w(label, 14, 0) + 36, h = 32;
    uint32_t fill = primary ? AW_ACCENT : 0xFF3A3A3Au;
    if (!enabled) fill = 0xFF2E2E2Eu;
    else if (st->hover == id) fill = primary ? ((AW_ACCENT & 0x00FFFFFFu) | 0xD8000000u) : 0xFF454545u;
    app_round(c, x, y, w, h, 4, fill);
    if (!primary) app_frame(c, x, y, w, h, AW_BORDER);
    app_text(c, x + 18, y + 8, label, 14, 0, !enabled ? 0xFF6A6A6Au : primary ? 0xFF000000u : AW_TEXT);
    if (enabled) zone(st, x, y, w, h, id);
}

static void radio(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w, const char *label,
                  int on, int id)
{
    if (st->hover == id) app_round(c, x, y, w, 36, 4, AW_HOVER);
    app_round(c, x + 10, y + 9, 18, 18, 9, on ? AW_ACCENT : 0xFF5A5A5Au);
    app_round(c, x + 12, y + 11, 14, 14, 7, on ? AW_ACCENT : AW_CARD);
    if (on) app_round(c, x + 15, y + 14, 8, 8, 4, 0xFF000000u);
    app_text(c, x + 40, y + 10, label, 14, 0, AW_TEXT);
    zone(st, x, y, w, 36, id);
}


static void section(app_canvas_t *c, int32_t x, int32_t y, const char *t)
{
    app_text(c, x, y, t, 15, AF_BOLD, AW_TEXT);
}

/* Width of a button() with this label. */
static int32_t button_w(const char *label) { return app_text_w(label, 14, 0) + 36; }

/* A button whose right edge is at xr; returns its left edge (for the next
 * one, placed to its left with a gap). */
static int32_t button_r(struct settings *st, app_canvas_t *c, int32_t xr, int32_t y, const char *label,
                        int id, int primary, int enabled)
{
    int32_t bx = xr - button_w(label);
    button(st, c, bx, y, label, id, primary, enabled);
    return bx - 8;
}

#define ST_CARD_H 68

/* A setting card (the Windows 11 pattern): optional icon, title, a line of
 * explanation under it; the caller puts the control on the right, centred
 * on y + ST_CARD_H / 2. desc may be NULL. Returns the card height. */
static int32_t setting_card(app_canvas_t *c, int32_t x, int32_t y, int32_t w, int icon,
                            const char *title, const char *desc, int32_t right_w)
{
    int32_t tx = x + 20, tw;
    app_round(c, x, y, w, ST_CARD_H, 6, AW_CARD);
    if (icon >= 0) { app_icon_farfa(c, icon, 24, x + 18, y + (ST_CARD_H - 24) / 2); tx = x + 58; }
    tw = w - (tx - x) - right_w - 24;
    if (tw < 40) tw = 40;
    if (desc) {
        app_text_fit(c, tx, y + 15, tw, title, 14, 0, AW_TEXT);
        app_text_fit(c, tx, y + 38, tw, desc, 12, 0, AW_TEXT3);
    } else {
        app_text_fit(c, tx, y + (ST_CARD_H - app_text_h(14, 0)) / 2, tw, title, 14, 0, AW_TEXT);
    }
    return ST_CARD_H;
}

static const struct { const char *label; int icon; } nav[SETP_COUNT] = {
    { "Syst\xc3\xa8me",            FI_SETTINGS },
    { "Personnalisation",          FI_IMAGE },
    { "R\xc3\xa9seau et Internet", FI_WEB },
    { "Date et heure",             FI_CLOCK },
    { "Clavier",                   -1 },        /* drawn by hand: no keyboard icon in the set */
    { "Stockage",                  FI_DRIVE },
    { "Applications",               FI_APPS },
    { "\xc3\x80 propos",           FI_INFO },
};

/* Les interrupteurs 'Au demarrage, ouvrir' vivent dans le Gestionnaire
 * des taches (categorie Demarrage) : memes cles de registre. */

/* Default apps chosen in the Applications page, read by shell.c open_path();
 * absent or unknown registry value = stock routing. */
static const char *const def_text_opts[]   = { "blocnotes", "navigateur", "explorateur" };
static const char *const def_text_labels[] = { "Bloc-notes", "Navigateur", "Explorateur" };
static const char *const def_image_opts[]   = { "visionneuse", "explorateur" };
static const char *const def_image_labels[] = { "Visionneuse", "Explorateur" };
static const char *const def_html_opts[]   = { "navigateur", "blocnotes", "explorateur" };
static const char *const def_html_labels[] = { "Navigateur", "Bloc-notes", "Explorateur" };

static void def_row(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w,
                    const char *label, const char *desc, const char *key,
                    const char *const *opts, const char *const *labels, int nopts, int zone, int icon)
{
    char v[24];
    const char *cur = labels[0];
    int i;
    v[0] = 0;
    (void)farfa_get_str(key, v, sizeof v);
    for (i = 0; i < nopts; i++)
        if (!strcmp(v, opts[i])) cur = labels[i];
    setting_card(c, x, y, w, icon, label, desc, 160);
    button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, cur, zone, 0, 1);
}

static void def_cycle(const char *key, const char *const *opts, int nopts)
{
    char v[24];
    int cur = 0, i;
    v[0] = 0;
    (void)farfa_get_str(key, v, sizeof v);
    for (i = 0; i < nopts; i++)
        if (!strcmp(v, opts[i])) cur = i;
    farfa_set_str(key, opts[(cur + 1) % nopts]);
}

static int32_t page_system(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    char v[96];
    (void)st;
    /* header */
    app_round(c, x, y, w, 96, 8, AW_CARD);
    app_icon_farfa(c, FI_DRIVE, 40, x + 24, y + 28);
    app_text(c, x + 84, y + 24, "FarfaOS 64", 20, AF_BOLD, AW_TEXT);
    app_text(c, x + 84, y + 54, "PC x86-64, d\xc3\xa9marrage UEFI", 14, 0, AW_TEXT2);
    y += 112;
    const struct cpu_features *cf = cpuid_get();
    const char *brand = cf && cf->brand[0] ? cf->brand : (cf ? cf->vendor : "inconnu");
    while (*brand == ' ') brand++;
    v[0] = 0;
    cat(v, sizeof v, brand);
    row(c, x, y, w, "Processeur", v);
    y += ST_ROW_H;
    char n[16];
    u64s(smp_cpu_count(), n);
    v[0] = 0;
    cat(v, sizeof v, n);
    cat(v, sizeof v, smp_cpu_count() > 1 ? " c\xc5\x93urs actifs" : " c\xc5\x93ur actif");
    row(c, x, y, w, "C\xc5\x93urs", v);
    y += ST_ROW_H;
    char a[24], b[24];
    sizes(pmm_get_total_frames() * 4096ull, a);
    sizes(pmm_get_used_frames() * 4096ull, b);
    v[0] = 0;
    cat(v, sizeof v, a); cat(v, sizeof v, " (utilis\xc3\xa9" "e : "); cat(v, sizeof v, b); cat(v, sizeof v, ")");
    row(c, x, y, w, "M\xc3\xa9moire", v);
    y += ST_ROW_H;
    u64s(fb_get_width(), a); u64s(fb_get_height(), b);
    v[0] = 0;
    cat(v, sizeof v, a); cat(v, sizeof v, " \xc3\x97 "); cat(v, sizeof v, b); cat(v, sizeof v, " pixels");
    row(c, x, y, w, "\xc3\x89" "cran", v);
    y += ST_ROW_H;
    uint64_t up = uptime_ns() / 1000000000ull;
    v[0] = 0;
    if (up >= 3600) { u64s(up / 3600, n); cat(v, sizeof v, n); cat(v, sizeof v, " h "); }
    u64s(up / 60 % 60, n); cat(v, sizeof v, n); cat(v, sizeof v, " min ");
    u64s(up % 60, n); cat(v, sizeof v, n); cat(v, sizeof v, " s");
    row(c, x, y, w, "Allum\xc3\xa9 depuis", v);
    y += ST_ROW_H;
    return y;
}

static int32_t page_apps(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    section(c, x, y, "Applications par d\xc3\xa9" "faut");
    y += 28;
    app_text_fit(c, x, y, w, "L'application qui ouvre chaque sorte de fichier (double-clic, Ouvrir). "
                 "Cliquez sur le bouton pour changer.", 13, 0, AW_TEXT3);
    y += 28;
    def_row(st, c, x, y, w, "Fichiers texte", ".txt, .md, .log, .ini, .cfg", "DefautTexte",
            def_text_opts, def_text_labels, 3, Z_DEF_TEXT, FI_DOC);
    y += ST_CARD_H + 8;
    def_row(st, c, x, y, w, "Images", ".jpg, .png, .bmp", "DefautImage",
            def_image_opts, def_image_labels, 2, Z_DEF_IMAGE, FI_IMAGE);
    y += ST_CARD_H + 8;
    def_row(st, c, x, y, w, "Pages web", ".html, .htm", "DefautHtml",
            def_html_opts, def_html_labels, 3, Z_DEF_HTML, FI_WEB);
    y += ST_CARD_H + 8;
    return y;
}

static int current_wallpaper(void)
{
    char p[160], m[16];
    desktop_get_wallpaper(p, sizeof p, m, sizeof m);
    const char *b = fo_base(p);
    if (!strcmp(b, "default.jpg")) return 0;                 /* the same picture as Lueur (sombre) */
    for (int i = 0; i < ST_WP_MAX; i++) {
        uint32_t l = (uint32_t)strlen(wallpapers[i].file);
        if (!strncmp(b, wallpapers[i].file, l) && !strcmp(b + l, ".jpg")) return i;
    }
    return -1;
}

static int current_fit(void)
{
    char p[160], m[16];
    desktop_get_wallpaper(p, sizeof p, m, sizeof m);
    for (int i = 0; i < FIT_N; i++) if (!strcmp(m, fits[i].mode)) return i;
    return 2;
}

static void blit_image(app_canvas_t *c, const image_t *im, int32_t x, int32_t y)
{
    gfx_surface_t s;
    memset(&s, 0, sizeof s);
    s.pixels = im->pixels;
    s.width = im->width; s.height = im->height; s.stride = im->width;
    s.owner = GFX_BORROWED;
    s.storage = im->pixels;
    s.storage_width = im->width; s.storage_height = im->height;
    gfx_blit(&c->s, x, y, &s, 0, 0, im->width, im->height);
}

static int32_t page_perso(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    if (!st->thumbs_started) {
        st->thumbs_started = 1;
        __atomic_add_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
        if (kthread_create_detached(thumbs_main, st, 32768u) < 0) {
            __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
            st->thumbs_ready = 1;
        }
    }
    int cur = current_wallpaper();
    section(c, x, y, "Arri\xc3\xa8re-plan");
    if (desktop_wallpaper_busy())
        app_text(c, x + 130, y + 2, "Chargement de l'image\xe2\x80\xa6", 13, 0, AW_ACCENT);
    y += 30;
    const int tw = 176, th = 99, gap = 14;
    int cols = (w + gap) / (tw + gap);
    if (cols > 4) cols = 4;
    if (cols < 1) cols = 1;
    for (int i = 0; i < ST_WP_MAX; i++) {
        int32_t tx = x + (i % cols) * (tw + gap), ty = y + (i / cols) * (th + 30);
        int id = Z_WP + i;
        if (i == cur) app_round(c, tx - 4, ty - 4, tw + 8, th + 8, 8, AW_ACCENT);
        else if (st->hover == id) app_round(c, tx - 3, ty - 3, tw + 6, th + 6, 7, 0x60FFFFFFu);
        if (st->thumbs_ready && st->thumb[i].pixels) blit_image(c, &st->thumb[i], tx, ty);
        else app_round(c, tx, ty, tw, th, 4, 0xFF333333u);
        app_text_fit(c, tx, ty + th + 6, tw, wallpapers[i].label, 12, 0, i == cur ? AW_TEXT : AW_TEXT2);
        zone(st, tx - 4, ty - 4, tw + 8, th + 26, id);
    }
    y += ((ST_WP_MAX + cols - 1) / cols) * (th + 30) + 10;

    section(c, x, y, "Ajustement de l'image");
    y += 30;
    int cf = current_fit();
    int32_t bx = x;
    for (int i = 0; i < FIT_N; i++) {
        int32_t bw = app_text_w(fits[i].label, 14, 0) + 32;
        int id = Z_FIT + i;
        uint32_t fill = i == cf ? AW_ACCENT : st->hover == id ? 0xFF454545u : 0xFF3A3A3Au;
        app_round(c, bx, y, bw, 32, 4, fill);
        app_text(c, bx + 16, y + 8, fits[i].label, 14, 0, i == cf ? 0xFF000000u : AW_TEXT);
        zone(st, bx, y, bw, 32, id);
        bx += bw + 6;
    }
    y += 54;

    section(c, x, y, "Couleur d'accentuation");
    y += 32;
    for (int i = 0; i < FARFA_ACCENTS; i++) {
        int32_t sx = x + i * 52;
        int id = Z_ACC + i;
        int on = (aw_accent | 0xFF000000u) == farfa_accents[i];
        if (on) app_round(c, sx - 4, y - 4, 44, 44, 22, AW_TEXT);
        else if (st->hover == id) app_round(c, sx - 3, y - 3, 42, 42, 21, 0x80FFFFFFu);
        app_round(c, sx, y, 36, 36, 18, farfa_accents[i]);
        zone(st, sx - 4, y - 4, 44, 44, id);
    }
    int sel = -1;
    for (int i = 0; i < FARFA_ACCENTS; i++) if ((aw_accent | 0xFF000000u) == farfa_accents[i]) sel = i;
    if (sel >= 0) app_text(c, x + FARFA_ACCENTS * 52 + 10, y + 10, farfa_accent_names[sel], 14, 0, AW_TEXT2);
    y += 64;

    section(c, x, y, "Taille du texte");
    y += 30;
    {
        int cur = app_text_scale(), idx = 0;
        for (int i = 0; i < 4; i++)
            if (txt_scales[i] == cur) idx = i;
        setting_card(c, x, y, w, -1, "Texte des fen\xc3\xaatres",
                     "Appliqu\xc3\xa9 tout de suite aux applications FarfaOS.", 200);
        button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, txt_scale_labels[idx], Z_TXTSCALE, 0, 1);
        y += ST_CARD_H;
    }
    return y;
}

/* "1 Gbit/s", "100 Mbit/s", "2,5 Gbit/s" */
static void speed_str(uint32_t mbps, char *out, uint32_t cap)
{
    char d[8] = { 0 };
    uint32_t v = mbps >= 1000 ? mbps / 1000 : mbps, k = 0;
    char t[8];
    out[0] = 0;
    if (!mbps) return;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 6);
    for (uint32_t i = 0; i < k; i++) d[i] = t[k - 1 - i];
    cat(out, cap, d);
    if (mbps == 2500) cat(out, cap, ",5");
    cat(out, cap, mbps >= 1000 ? " Gbit/s" : " Mbit/s");
}

/* "Intel I219-V [8086:15b8]": the code names the chip for sure. */
static void nic_label(const struct nic *n, char *out, uint32_t cap)
{
    static const char hx[] = "0123456789abcdef";
    char id[14];
    uint32_t v = (uint32_t)n->pci.vendor_id << 16 | n->pci.device_id, o = 0;
    id[o++] = ' '; id[o++] = '[';
    for (int i = 0; i < 8; i++) {
        if (i == 4) id[o++] = ':';
        id[o++] = hx[(v >> (28 - i * 4)) & 15u];
    }
    id[o++] = ']';
    id[o] = 0;
    out[0] = 0;
    if (n->kind == NIC_WIFI) cat(out, cap, "Wi-Fi : ");
    cat(out, cap, n->name);
    cat(out, cap, id);
}

static int32_t page_network(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    char v[96], sp[24];
    int up = net_cfg.configured, wifi = 0, usable = 0;
    const struct nic *a = nic_active();
    for (int i = 0; i < nic_count(); i++) {
        const struct nic *n = nic_get(i);
        if (n->kind == NIC_WIFI) wifi = 1;
        if (n->state == NIC_READY) usable = 1;
    }
    v[0] = 0;
    if (up && a) {
        cat(v, sizeof v, "Ethernet, ");
        cat(v, sizeof v, a->name);
        speed_str(a->mbps, sp, sizeof sp);
        if (sp[0]) { cat(v, sizeof v, ", "); cat(v, sizeof v, sp); }
    } else if (!nic_count()) {
        cat(v, sizeof v, "Aucune carte r\xc3\xa9seau d\xc3\xa9tect\xc3\xa9" "e");
    } else if (!usable) {
        cat(v, sizeof v, wifi ? "Le Wi-Fi n'est pas encore pris en charge" :
                                "La carte de ce PC n'est pas encore prise en charge");
    } else if (!a || !a->link) {
        cat(v, sizeof v, "Branchez un c\xc3\xa2" "ble r\xc3\xa9seau");
    } else {
        cat(v, sizeof v, "C\xc3\xa2" "ble branch\xc3\xa9, en attente d'une adresse (DHCP)");
    }
    app_round(c, x, y, w, 96, 8, AW_CARD);
    app_icon_farfa(c, FI_WEB, 40, x + 24, y + 28);
    app_text(c, x + 84, y + 24, up ? "Connect\xc3\xa9" : "Pas de connexion", 20, AF_BOLD, AW_TEXT);
    app_text_fit(c, x + 84, y + 54, w - 104, v, 14, 0, AW_TEXT2);
    y += 112;
    if (up) {
        ipv4s(net_cfg.ip, v);      row(c, x, y, w, "Adresse IPv4", v); y += ST_ROW_H;
        ipv4s(net_cfg.subnet, v);  row(c, x, y, w, "Masque de sous-r\xc3\xa9seau", v); y += ST_ROW_H;
        ipv4s(net_cfg.gateway, v); row(c, x, y, w, "Passerelle", v); y += ST_ROW_H;
        ipv4s(net_cfg.dns, v);     row(c, x, y, w, "Serveur DNS", v); y += ST_ROW_H;
    }
    if (a) {
        static const char hx[] = "0123456789ABCDEF";
        int o = 0;
        for (int i = 0; i < 6; i++) {
            v[o++] = hx[a->mac[i] >> 4];
            v[o++] = hx[a->mac[i] & 15];
            if (i < 5) v[o++] = ':';
        }
        v[o] = 0;
        row(c, x, y, w, "Adresse physique (MAC)", v);
        y += ST_ROW_H;
    }
    y += 18;
    section(c, x, y, "Cartes r\xc3\xa9seau de ce PC");
    y += 30;
    for (int i = 0; i < nic_count(); i++) {
        const struct nic *n = nic_get(i);
        const char *state;
        nic_label(n, v, sizeof v);
        speed_str(n->mbps, sp, sizeof sp);
        if (n->state == NIC_NO_DRIVER) state = "Pas encore prise en charge";
        else if (n->state == NIC_FAILED) state = "Ne r\xc3\xa9pond pas";
        else state = !n->link ? "C\xc3\xa2" "ble d\xc3\xa9" "branch\xc3\xa9" : sp[0] ? sp : "Branch\xc3\xa9" "e";
        row(c, x, y, w, v, state);
        y += ST_ROW_H;
    }
    if (!nic_count()) { row(c, x, y, w, "Aucune", NULL); y += ST_ROW_H; }
    y += 18;
    section(c, x, y, "Diagnostic");
    y += 30;
        button(st, c, x, y, st->net_busy ? "Test en cours…" : "Tester la connexion",
               Z_NETTEST, 1, !st->net_busy);
    if (st->net_result[0])
        app_text_wrap(c, x, y + 46, w, st->net_result, 14, 0, AW_TEXT2, 20);
    return y;
}

static const char *zone_city(int m)
{
    switch (m) {
    case -600: return "Hawa\xc3\xaf";
    case -480: return "Los Angeles";
    case -300: return "New York, Montr\xc3\xa9" "al";
    case -180: return "S\xc3\xa3o Paulo";
    case 0:    return "Londres, Lisbonne, Dakar";
    case 60:   return "Paris, Bruxelles, Gen\xc3\xa8ve (hiver)";
    case 120:  return "Paris (\xc3\xa9t\xc3\xa9), Le Caire";
    case 180:  return "Moscou, Istanbul";
    case 240:  return "Duba\xc3\xaf, La R\xc3\xa9union, Maurice";
    case 330:  return "New Delhi";
    case 480:  return "P\xc3\xa9kin, Singapour";
    case 540:  return "Tokyo, S\xc3\xa9oul";
    case 600:  return "Sydney, Vladivostok";
    case 660:  return "Noum\xc3\xa9" "a";
    case -240: return "Martinique, Guadeloupe";
    default:   return NULL;
    }
}

static void fmt_offset(int m, char *o)
{
    o[0] = 'U'; o[1] = 'T'; o[2] = 'C';
    int n = 3;
    o[n++] = m < 0 ? '-' : '+';
    if (m < 0) m = -m;
    o[n++] = (char)('0' + m / 600); o[n++] = (char)('0' + m / 60 % 10);
    o[n++] = ':';
    o[n++] = (char)('0' + m % 60 / 10); o[n++] = (char)('0' + m % 10);
    o[n] = 0;
}

static void ntp_status(char *ns, uint32_t cap)
{
    char nb[8];
    int nst = ntp_client_state();
    ns[0] = 0;
    if (nst == NTP_SYNCED) {
        struct datetime d;
        time_to_datetime((time_t)ntp_client_last_sync(), (int16_t)timezone_total_bias(), &d);
        cat(ns, cap, "Mise \xc3\xa0 l'heure par Internet (NTP) le ");
        u64s(d.day, nb); cat(ns, cap, nb); cat(ns, cap, "/");
        u64s(d.month, nb); cat(ns, cap, nb); cat(ns, cap, " \xc3\xa0 ");
        u64s(d.hour, nb); cat(ns, cap, nb); cat(ns, cap, ":");
        if (d.minute < 10) cat(ns, cap, "0");
        u64s(d.minute, nb); cat(ns, cap, nb);
    } else if (nst == NTP_SYNCING) {
        cat(ns, cap, "Synchronisation par Internet en cours...");
    } else if (nst == NTP_OFFLINE) {
        cat(ns, cap, "Pas de r\xc3\xa9seau : la mise \xc3\xa0 l'heure par Internet attend.");
    } else {
        cat(ns, cap, "Pas encore mise \xc3\xa0 l'heure par Internet.");
    }
}

static int32_t page_time(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    static const char *days[] = { "dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi" };
    static const char *months[] = { "janvier", "f\xc3\xa9vrier", "mars", "avril", "mai", "juin", "juillet",
                                    "ao\xc3\xbbt", "septembre", "octobre", "novembre", "d\xc3\xa9\x63\x65mbre" };
    char ns[96];
    int nst = ntp_client_state();
    int can_set = time_now() > 0;
    ntp_status(ns, sizeof ns);

    /* the clock */
    app_round(c, x, y, w, 120, 8, AW_CARD);
    time_t now = time_now_local();
    if (now > 0) {
        struct datetime dt;
        time_to_datetime(now, 0, &dt);
        char t[16], d[64], n[8];
        t[0] = (char)('0' + dt.hour / 10); t[1] = (char)('0' + dt.hour % 10); t[2] = ':';
        t[3] = (char)('0' + dt.minute / 10); t[4] = (char)('0' + dt.minute % 10); t[5] = 0;
        d[0] = 0;
        cat(d, sizeof d, days[dt.weekday % 7]); cat(d, sizeof d, " ");
        u64s(dt.day, n); cat(d, sizeof d, n); cat(d, sizeof d, " ");
        cat(d, sizeof d, months[(dt.month + 11) % 12]); cat(d, sizeof d, " ");
        u64s(dt.year, n); cat(d, sizeof d, n);
        app_text(c, x + 24, y + 14, t, 40, AF_BOLD, AW_TEXT);
        app_text(c, x + 24, y + 66, d, 16, 0, AW_TEXT2);
    } else {
        app_text(c, x + 24, y + 40, "L'horloge n'est pas encore r\xc3\xa9gl\xc3\xa9" "e.", 16, 0, AW_TEXT2);
    }
    app_text_fit(c, x + 24, y + 92, w - 48, ns, 12, 0, AW_TEXT3);
    y += 120 + 24;

    section(c, x, y, "R\xc3\xa9glage");
    y += 30;
    setting_card(c, x, y, w, FI_WEB, "Mettre \xc3\xa0 l'heure par Internet",
                 "Demande l'heure \xc3\xa0 un serveur de temps (NTP).", 220);
    button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, "Synchroniser maintenant", Z_NTP_SYNC, 1,
             nst != NTP_SYNCING);
    y += ST_CARD_H + 8;
    {
        int32_t bx;
        setting_card(c, x, y, w, FI_CLOCK, "R\xc3\xa9gler \xc3\xa0 la main",
                     "Valable jusqu'au prochain red\xc3\xa9marrage.", 330);
        bx = button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, "+1 min", Z_CLK_MP, 0, can_set);
        bx = button_r(st, c, bx, y + (ST_CARD_H - 32) / 2, "-1 min", Z_CLK_MM, 0, can_set);
        bx = button_r(st, c, bx - 8, y + (ST_CARD_H - 32) / 2, "+1 h", Z_CLK_HP, 0, can_set);
        (void)button_r(st, c, bx, y + (ST_CARD_H - 32) / 2, "-1 h", Z_CLK_HM, 0, can_set);
    }
    y += ST_CARD_H + 24;

    section(c, x, y, "Fuseau horaire");
    y += 30;
    {
        int bias = timezone_total_bias();
        char off[16];
        const char *city = zone_city(bias);
        int32_t bx;
        fmt_offset(bias, off);
        setting_card(c, x, y, w, -1, off, city ? city : "Pas de grande ville connue sur ce fuseau.", 140);
        bx = button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, "+30 min", Z_TZ_PLUS, 0, bias < 840);
        (void)button_r(st, c, bx, y + (ST_CARD_H - 32) / 2, "-30 min", Z_TZ_MINUS, 0, bias > -720);
        y += ST_CARD_H + 8;
        app_text_wrap(c, x + 4, y, w - 8,
                      "FarfaOS ne passe pas tout seul \xc3\xa0 l'heure d'\xc3\xa9t\xc3\xa9 : "
                      "\xc3\xa0 Paris, choisissez UTC+02:00 l'\xc3\xa9t\xc3\xa9 et UTC+01:00 l'hiver.",
                      12, 0, AW_TEXT3, 18);
        y += 44;
    }
    return y;
}

static int32_t page_keyboard(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    int lay = keyboard_get_layout();
    section(c, x, y, "Disposition du clavier");
    y += 30;
    app_round(c, x, y, w, 96, 6, AW_CARD);
    radio(st, c, x + 8, y + 8, w - 16, "Fran\xc3\xa7" "ais (AZERTY)", lay == KB_LAYOUT_FR, Z_KB + KB_LAYOUT_FR);
    radio(st, c, x + 8, y + 52, w - 16, "Anglais, \xc3\x89tats-Unis (QWERTY)", lay == KB_LAYOUT_US,
          Z_KB + KB_LAYOUT_US);
    y += 96 + 24;

    section(c, x, y, "Essayer");
    y += 30;
    app_field_paint(c, &st->kb_field, x, y, w, 34, "Tapez ici : \xc3\xa9t\xc3\xa9, \xc3\xa7" "a, ma\xc3\xaetre, "
                    "\xe2\x82\xac, @...");
    zone(st, x, y, w, 34, Z_KBFIELD);
    y += 34;
    return y;
}

static int32_t page_storage(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    int n = 0;
    for (char d = 'A'; d <= 'Z' && n < 6; d++) {
        if (!vfs_is_mounted(d)) continue;
        struct vfs_node *root = vfs_get_drive_root(d);
        struct vfs_volume_info vi;
        int have = root && vfs_volume_info(root, &vi, VFS_VOLINFO_SIZE) == 0 && vi.total_units;
        app_round(c, x, y, w, 92, 8, AW_CARD);
        app_icon_farfa(c, d == 'C' ? FI_DRIVE : FI_USB, 40, x + 20, y + 26);
        char t[64];
        t[0] = d; t[1] = ':'; t[2] = 0;
        char label[40];
        if (root && vfs_volume_label(root, label, sizeof label) == 0 && label[0]) {
            cat(t, sizeof t, " ("); cat(t, sizeof t, fo_volume_label_shown(label)); cat(t, sizeof t, ")");
        } else if (d == 'C') {
            cat(t, sizeof t, " (Syst\xc3\xa8me)");
        }
        app_text(c, x + 80, y + 16, t, 16, AF_BOLD, AW_TEXT);
        if (have) {
            uint64_t ub = (uint64_t)vi.sectors_per_unit * vi.bytes_per_sector;
            uint64_t tot = vi.total_units * ub, fr = vi.free_units * ub;
            int32_t bw = w - 80 - 160;
            app_round(c, x + 80, y + 46, bw, 8, 4, 0xFF3D3D3Du);
            int32_t used = tot ? (int32_t)((tot - fr) * (uint64_t)bw / tot) : 0;
            if (used > 0) app_round(c, x + 80, y + 46, used, 8, 4, AW_ACCENT);
            char a[24], b[24], line[80];
            sizes(fr, a); sizes(tot, b);
            line[0] = 0;
            cat(line, sizeof line, a); cat(line, sizeof line, " libres sur "); cat(line, sizeof line, b);
            app_text(c, x + 80, y + 62, line, 13, 0, AW_TEXT2);
                if (vi.fs_name[0])
                    app_text(c, x + 80 + bw - app_text_w(vi.fs_name, 13, 0), y + 62,
                             vi.fs_name, 13, 0, AW_TEXT3);
        } else {
            app_text(c, x + 80, y + 50, "Taille inconnue", 13, 0, AW_TEXT2);
        }
        button(st, c, x + w - 120, y + 30, "Ouvrir", Z_DRIVE + (int)(d - 'A'), 0, 1);
        y += 104;
        n++;
    }
    y += 8;
    section(c, x, y, "Corbeille");
    y += 30;
    int full = fo_recycle_has_items();
    int32_t bx;
    setting_card(c, x, y, w, full ? FI_TRASH_FULL : FI_TRASH,
                 full ? "Des \xc3\xa9l\xc3\xa9ments attendent dans la corbeille." : "La corbeille est vide.",
                 "Les fichiers supprim\xc3\xa9s y restent jusqu'\xc3\xa0 ce qu'on la vide.", 260);
    bx = button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, "Vider", Z_EMPTYBIN, 0, full);
    (void)button_r(st, c, bx, y + (ST_CARD_H - 32) / 2, "Ouvrir la corbeille", Z_EXPLORE_C, 0, 1);
    y += ST_CARD_H;
    return y;
}

static int32_t page_about(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    (void)st;
    app_round(c, x, y, w, 120, 8, AW_CARD);
    app_icon_farfa(c, FI_INFO, 40, x + 24, y + 40);
    app_text(c, x + 84, y + 22, "FarfaOS 64", 24, AF_BOLD, AW_ACCENT);
    char v[96];
    v[0] = 0;
    cat(v, sizeof v, "Version " BUILD_VERSION " (compilation ");
    char n[12];
    u64s(VERSION_BUILD, n);
    cat(v, sizeof v, n);
    cat(v, sizeof v, ", " VERSION_GIT_HASH ")");
    app_text(c, x + 84, y + 60, v, 14, 0, AW_TEXT2);
    app_text(c, x + 84, y + 84, "Syst\xc3\xa8me 64 bits pour PC x86-64 (UEFI)", 14, 0, AW_TEXT2);
    y += 136;
    row(c, x, y, w, "Bas\xc3\xa9 sur", "Impossible OS, \xc2\xa9 Rizonesoft (Rizonetech)"); y += ST_ROW_H;
    row(c, x, y, w, "Licence", "GNU GPL version 3"); y += ST_ROW_H;
    row(c, x, y, w, "Fork FarfaOS", "farfadet46, 2026"); y += ST_ROW_H;
    row(c, x, y, w, "Code source", "github.com/farfadet46/farfaos-64"); y += ST_ROW_H + 14;
    app_text_wrap(c, x, y, w,
                  "FarfaOS 64 est un logiciel libre : vous pouvez le redistribuer et le modifier selon les "
                  "termes de la licence GPL-3.0. Il est fourni sans aucune garantie. ",
                  13, 0, AW_TEXT3, 18);
    return y;
}

static void st_paint(int h, void *ctx)
{
    struct settings *st = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    st->nz = 0;
    st->zdx = st->zdy = 0;
    st->zclip_x0 = 0; st->zclip_y0 = 0; st->zclip_x1 = W; st->zclip_y1 = H;
    app_fill(&c, 0, 0, W, H, AW_BG);
    /* navigation */
    app_fill(&c, 0, 0, ST_NAV_W, H, AW_SIDE);
    app_round(&c, 20, 20, 48, 48, 24, AW_ACCENT);
    app_icon_farfa(&c, FI_USER, 24, 32, 32);
    app_text(&c, 82, 24, "Utilisateur", 15, AF_BOLD, AW_TEXT);
    app_text(&c, 82, 46, "Compte local", 13, 0, AW_TEXT3);
    for (int i = 0; i < SETP_COUNT; i++) {
        int32_t y = 96 + i * 42;
        int id = Z_NAV + i;
        if (i == st->page) {
            app_round(&c, 10, y, ST_NAV_W - 20, 38, 5, AW_HOVER);
            app_round(&c, 10, y + 10, 3, 18, 2, AW_ACCENT);
        } else if (st->hover == id) {
            app_round(&c, 10, y, ST_NAV_W - 20, 38, 5, 0x0CFFFFFFu);
        }
        if (i == SETP_TIME) {
            icon_bitmap_t *b = icon_get_colored(ICON_CLOCK, 16, AW_ACCENT);
            if (b) icon_draw(&c.s, b, 26, y + 11);
        } else if (nav[i].icon < 0) {                   /* Clavier: a small keyboard */
            app_round(&c, 25, y + 13, 18, 12, 2, AW_ACCENT);
            app_round(&c, 26, y + 14, 16, 10, 2, AW_SIDE);
            for (int k = 0; k < 4; k++) {
                app_fill(&c, 28 + k * 4, y + 16, 2, 2, AW_ACCENT);
                app_fill(&c, 28 + k * 4, y + 19, 2, 2, AW_ACCENT);
            }
            app_fill(&c, 30, y + 22, 8, 1, AW_ACCENT);
        } else {
            app_icon_farfa(&c, nav[i].icon, 16, 26, y + 11);
        }
        app_text(&c, 56, y + 11, nav[i].label, 14, 0, AW_TEXT);
        zone(st, 10, y, ST_NAV_W - 20, 38, id);
    }
    /* page : zone de contenu defilante, rognee par un sous-canvas.
     * Les pages dessinent en coordonnees relatives (0,-scroll) : les
     * zones de clic enregistrees au paint suivent automatiquement. */
    int32_t x = ST_NAV_W + ST_PAD, w = W - x - ST_PAD;
    app_text(&c, x, 22, nav[st->page].label, 26, AF_BOLD, AW_TEXT);
    st->view_h = H - ST_HEAD_H;
    if (st->view_h < 1) st->view_h = 1;
    clamp_scroll_st(st);
    {
        app_canvas_t sub;
        int32_t end = 0;
        if (!app_canvas_sub(&c, ST_NAV_W, ST_HEAD_H, (uint32_t)(W - ST_NAV_W),
                            (uint32_t)st->view_h, &sub)) {
            /* page zones: sub-canvas -> window coordinates, clipped to the
             * visible content (not under the title, not under the scrollbar) */
            st->zdx = ST_NAV_W; st->zdy = ST_HEAD_H;
            st->zclip_x0 = ST_NAV_W; st->zclip_y0 = ST_HEAD_H;
            st->zclip_x1 = W - 14;   st->zclip_y1 = ST_HEAD_H + st->view_h;
            switch (st->page) {
            case SETP_SYSTEM:    end = page_system(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            case SETP_PERSO:     end = page_perso(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            case SETP_NETWORK:   end = page_network(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            case SETP_TIME:      end = page_time(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            case SETP_STORAGE:   end = page_storage(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            case SETP_KEYBOARD:  end = page_keyboard(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            case SETP_APPS:      end = page_apps(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            default:             end = page_about(st, &sub, ST_PAD, -st->scroll, w - 14); break;
            }
            st->content_h = end + st->scroll + 24;          /* a margin under the last card */
            st->zdx = st->zdy = 0;
            st->zclip_x0 = 0; st->zclip_y0 = 0; st->zclip_x1 = W; st->zclip_y1 = H;
        }
    }
    /* ascenseur (patron Explorateur/Bloc-notes : bande de 14 px a droite) */
    if (st->content_h > st->view_h && st->view_h > 20) {
        int32_t vh = st->view_h, ch = st->content_h;
        int th = (int)(vh * vh / ch);
        int ty;
        if (th < 24) th = 24;
        ty = (int)((vh - th) * (int64_t)st->scroll / (ch - vh));
        app_round(&c, W - 10, ST_HEAD_H + ty + 2, 6, th - 4, 3, 0x60FFFFFFu);
    }
}

/* ------------------------------------------------------------------- input */

static void set_tz(int m)
{
    if (m < -720) m = -720;
    if (m > 840) m = 840;
    time_set_timezone((int16_t)m);
    farfa_set_dword("TimeZoneMinutes", (uint32_t)m);
}

/* FarfaOS: manual clock adjustment of the running session (UTC delta;
 * the RTC itself is re-read at boot, so under QEMU the host time wins
 * again after a reboot). */
static void clk_adj(int32_t delta_s)
{
    time_t now = time_now();
    if (now > 0 && now + delta_s >= 0) time_set(now + delta_s);
}

static void click(struct settings *st, int id)
{
    if (id >= Z_NAV && id < Z_NAV + SETP_COUNT) {
        st->page = id - Z_NAV; st->scroll = 0; st->kb_field.focused = 0; return;
    }
    if (id >= Z_WP && id < Z_WP + ST_WP_MAX) {
        char p[160], m[16];
        desktop_get_wallpaper(p, sizeof p, m, sizeof m);
        p[0] = 0;
        cat(p, sizeof p, WP_DIR);
        cat(p, sizeof p, wallpapers[id - Z_WP].file);
        cat(p, sizeof p, ".jpg");
        if (!m[0] || !strcmp(m, "stretch")) { m[0] = 0; cat(m, sizeof m, "fill"); }
        desktop_set_wallpaper(p, m);
        return;
    }
    if (id >= Z_FIT && id < Z_FIT + FIT_N) {
        char p[160], m[16];
        desktop_get_wallpaper(p, sizeof p, m, sizeof m);
        desktop_set_wallpaper(p, fits[id - Z_FIT].mode);
        return;
    }
    if (id >= Z_ACC && id < Z_ACC + FARFA_ACCENTS) {
        aw_accent = farfa_accents[id - Z_ACC];
        farfa_set_dword("AccentColor", aw_accent);
        /* every window and the taskbar take the new colour */
        for (int k = 0; k < WM_MAX_WINDOWS; k++) if (appwin_is_app(k)) appwin_invalidate(k);
        wm_mark_dirty();
        return;
    }
    if (id == Z_KB + KB_LAYOUT_FR || id == Z_KB + KB_LAYOUT_US) {
        keyboard_set_layout(id - Z_KB);
        farfa_set_dword("KeyboardLayout", (uint32_t)(id - Z_KB));
        st->kb_field.focused = 1;
        return;
    }
    if (id == Z_DEF_TEXT)  { def_cycle("DefautTexte", def_text_opts, 3); return; }
    if (id == Z_DEF_IMAGE) { def_cycle("DefautImage", def_image_opts, 2); return; }
    if (id == Z_DEF_HTML)  { def_cycle("DefautHtml", def_html_opts, 3); return; }
    if (id >= Z_DRIVE && id < Z_DRIVE + 26) {
        char p[4] = { (char)('A' + id - Z_DRIVE), ':', '\\', 0 };
        explorer_open(p);
        return;
    }
    switch (id) {
    case Z_TZ_MINUS: set_tz(timezone_total_bias() - 30); break;
    case Z_TZ_PLUS: set_tz(timezone_total_bias() + 30); break;
    case Z_CLK_HM: clk_adj(-3600); break;
    case Z_CLK_HP: clk_adj(3600); break;
    case Z_CLK_MM: clk_adj(-60); break;
    case Z_CLK_MP: clk_adj(60); break;
    case Z_NTP_SYNC: ntp_client_kick(); break;
    case Z_TXTSCALE: {
        int cur = app_text_scale(), idx = 0, i;
        for (i = 0; i < 4; i++) if (txt_scales[i] == cur) idx = i;
        farfa_set_dword("TextScale", (uint32_t)txt_scales[(idx + 1) % 4]);
        app_set_text_scale(txt_scales[(idx + 1) % 4]);
        break;
    }
    case Z_KBFIELD: st->kb_field.focused = 1; break;
    case Z_EXPLORE_C: explorer_open(FO_RECYCLE); break;
    case Z_EMPTYBIN: explorer_open(FO_RECYCLE); break;      /* emptied there, after a question */
    case Z_NETTEST:
        if (st->net_busy) break;
        st->net_busy = 1;
        st->net_result[0] = 0;
        __atomic_add_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
        if (kthread_create_detached(net_test_main, st, 32768u) < 0) {
            __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
            st->net_busy = 0;
        }
        break;
    default: break;
    }
}

static void st_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct settings *st = ctx;
    int pressed = (buttons & 1) && !(st->prev_buttons & 1);
    int released = !(buttons & 1) && (st->prev_buttons & 1);
    int W = (int)wm_get_client_width(h);
    st->prev_buttons = buttons;
    if (st->drag_thumb) {                              /* ascenseur : glisser */
        if (released) st->drag_thumb = 0;
        else if (st->content_h > st->view_h && st->view_h > 0) {
            int32_t vh = st->view_h, ch = st->content_h;
            int th = (int)(vh * vh / ch);
            if (th < 24) th = 24;
            if (vh - th > 0)
                st->scroll = (int)((cy - ST_HEAD_H - st->drag_off)
                                   * (int64_t)(ch - vh) / (vh - th));
            clamp_scroll_st(st);
            appwin_invalidate(h);
        }
        return;
    }
    int hv = hit(st, cx, cy);                       /* zones are in window coordinates */
    if (hv != st->hover) { st->hover = hv; appwin_invalidate(h); }
    if (!pressed) return;
    if (cx >= W - 14 && cy >= ST_HEAD_H && cy < ST_HEAD_H + st->view_h
        && st->content_h > st->view_h) {               /* ascenseur : clic */
        int32_t vh = st->view_h, ch = st->content_h;
        int th = (int)(vh * vh / ch);
        int ty;
        if (th < 24) th = 24;
        ty = (int)((vh - th) * (int64_t)st->scroll / (ch - vh));
        if (cy - ST_HEAD_H >= ty && cy - ST_HEAD_H < ty + th) {
            st->drag_thumb = 1;
            st->drag_off = cy - ST_HEAD_H - ty;
        } else {
            st->scroll += (cy - ST_HEAD_H < ty) ? -vh : vh;
            clamp_scroll_st(st);
        }
        appwin_invalidate(h);
        return;
    }
    if (hv != Z_KBFIELD) st->kb_field.focused = 0;
    if (hv) click(st, hv);
    appwin_invalidate(h);
}

static int st_key(int h, void *ctx, const appkey_t *k)
{
    struct settings *st = ctx;
    (void)h;
    if (st->kb_field.focused) {
        if (k->code == AK_ESC) { st->kb_field.focused = 0; return 1; }
        if (k->code == AK_ENTER) { app_field_set(&st->kb_field, ""); st->kb_field.focused = 1; return 1; }
        return app_field_key(&st->kb_field, k) != 0;
    }
    if (k->code == AK_PGUP || k->code == AK_PGDN) {
        st->scroll += (k->code == AK_PGDN ? st->view_h : -st->view_h);
        clamp_scroll_st(st);
        appwin_invalidate(h);
        return 1;
    }
    if (k->code == AK_DOWN || k->code == AK_UP) {
        st->page = (st->page + (k->code == AK_DOWN ? 1 : SETP_COUNT - 1)) % SETP_COUNT;
        return 1;
    }
    return 0;
}

static void st_tick(int h, void *ctx)
{
    struct settings *st = ctx;
    uint64_t sec = uptime_ns() / 1000000000ull;
    if (sec != st->last_sec && (st->page == SETP_SYSTEM || st->page == SETP_TIME)) {
        st->last_sec = sec;
        appwin_invalidate(h);                          /* the clock and the uptime move */
    }
    if (st->net_gen != nic_generation() * 2u + net_cfg.configured) {      /* a cable, an address */
        st->net_gen = nic_generation() * 2u + net_cfg.configured;
        if (st->page == SETP_NETWORK) appwin_invalidate(h);
    }
    int wb = desktop_wallpaper_busy();
    if (st->page == SETP_PERSO && (wb || wb != st->wp_was_busy)) appwin_invalidate(h);
    st->wp_was_busy = wb;
}

static void st_destroyed(int h, void *ctx)
{
    struct settings *st = ctx;
    (void)h;
    if (s_open == st) s_open = NULL;
    put_ref(st);
}

static void st_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct settings *st = ctx;
    (void)cx; (void)cy;
    st->scroll += notches * 60;
    clamp_scroll_st(st);
    appwin_invalidate(h);
}

/* ---- menu bar ---- */
static const app_menubar_entry_t st_bar[] = {
    { "Fichier", 'f' }, { "Affichage", 'h' }, { "Aide", 'a' },
};

static int st_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct settings *st = ctx;
    int n = 0;
    (void)h;
    if (max < SETP_COUNT) return 0;
    switch (menu) {
    case 0:
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 0, APP_ICON(ICON_CLOSE), "Alt+F4" };
        break;
    case 1:
        for (int i = 0; i < SETP_COUNT; i++)
            it[n++] = (app_menu_item_t){ nav[i].label, Z_NAV + i, 1,
                                         0, i == st->page ? APP_ICON(ICON_CHECK) : 0, NULL };
        break;
    default:
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 0, APP_ICON(ICON_INFO), NULL };
        break;
    }
    return n;
}

static void st_menu_cmd(int h, void *ctx, int id)
{
    click((struct settings *)ctx, id);
    appwin_invalidate(h);
}

static const appwin_ops_t st_ops = {
    .paint = st_paint, .mouse = st_mouse, .key = st_key, .wheel = st_wheel,
    .menu_items = st_menu_items, .menu_cmd = st_menu_cmd,
    .tick = st_tick, .destroyed = st_destroyed,
};

void settings_open(int page)
{
    if (s_open) {                                       /* one window: bring it forward */
        if (page >= 0 && page < SETP_COUNT && page != s_open->page) { s_open->page = page; s_open->scroll = 0; }
        wm_raise_window(s_open->h);
        wm_focus_window(s_open->h);
        appwin_invalidate(s_open->h);
        return;
    }
    struct settings *st = kmalloc_zeroed(sizeof *st);
    if (!st) return;
    int h = wm_create_window("Param\xc3\xa8tres", 220, 110, 1000, 680, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(st); return; }
    st->h = h;
    st->refs = 1;
    st->page = (page >= 0 && page < SETP_COUNT) ? page : SETP_SYSTEM;
    st->hover = Z_NONE;
    if (appwin_attach(h, &st_ops, st)) { wm_destroy_window(h); kfree(st); return; }
    appwin_set_kind(h, APPK_SETTINGS);
    appwin_set_menubar(h, st_bar, 3);
    s_open = st;
    ntp_client_start();   /* FarfaOS: horloge NTP quand le reseau est la */
    wm_raise_window(h);
    wm_focus_window(h);
}
