/* ============================================================================
 * mesapps.c -- « Mes applications » and opening a .fapp package
 *
 * Mes applications lists the packages installed in C:\Programmes (see
 * desktop/lua_host.h): a click starts one, a right-click offers to start or
 * uninstall it. A double-click on a .fapp file elsewhere opens a small
 * window that shows what is inside and offers to install it or to try it
 * without installing.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/lua_host.h"
#include "desktop/farfa_icons.h"
#include "desktop/fileops.h"
#include "desktop/wm.h"
#include "kernel/fs/vfs.h"
#include "kernel/image.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "farfa.h"
#include "libc/string.h"

#define MA_MAX    48
#define MA_TOOL_H 52
#define MA_ROW_H  64
#define MA_ICON   40

struct ma_app {
    char      file[64];                 /* name in C:\Programmes */
    struct fapp_info fi;
    uint32_t *icon;                     /* MA_ICON x MA_ICON, or NULL */
};

struct mesapps {
    int            h;
    struct ma_app  a[MA_MAX];
    int            n, hover, scroll, hover_btn, sel;
    uint8_t        prev;
    app_menu_t     menu;
    app_dialog_t   dlg;
    int            dlg_kind, dlg_app;
    char           status[200];
};

enum { MD_NONE, MD_UNINSTALL, MD_INSTALL_PATH };
enum { MC_RUN = 1, MC_UNINSTALL, MC_ATELIER, MC_INSTALL, MC_REFRESH, MC_TUTO, MC_FOLDER };

static int s_ma_open = -1;              /* the window (one at a time) */

static void scopy(char *d, const char *s, uint32_t cap)
{
    uint32_t k = 0;
    if (!cap) return;
    while (s && s[k] && k + 1 < cap) { d[k] = s[k]; k++; }
    d[k] = 0;
}

/* The package's PNG/JPEG icon scaled to MA_ICON, or NULL. */
static uint32_t *load_icon(const uint8_t *p, const struct fapp_info *fi)
{
    if (!fi->icon_len) return NULL;
    image_t src, dst;
    memset(&src, 0, sizeof src);
    memset(&dst, 0, sizeof dst);
    if (image_load_mem(&src, p + fi->icon_off, fi->icon_len) || !src.pixels) return NULL;
    uint32_t *out = NULL;
    if (!image_scale(&dst, &src, MA_ICON, MA_ICON, IMAGE_FIT_FIT) && dst.pixels &&
        dst.width == MA_ICON && dst.height == MA_ICON && (out = kmalloc(MA_ICON * MA_ICON * 4u)))
        memcpy(out, dst.pixels, MA_ICON * MA_ICON * 4u);
    image_free(&dst);
    image_free(&src);
    return out;
}

static void ma_clear(struct mesapps *m)
{
    for (int i = 0; i < m->n; i++) kfree(m->a[i].icon);
    m->n = 0;
}

static void ma_scan(struct mesapps *m)
{
    ma_clear(m);
    struct vfs_node *d = vfs_open(FAPP_DIR, VFS_O_READ);
    if (!d) return;
    struct vfs_dirent e;
    for (uint32_t i = 0; i < 512 && m->n < MA_MAX; i++) {
        if (vfs_readdir_entry(d, i, &e) != VFS_DIR_ENTRY) break;
        uint32_t l = (uint32_t)strlen(e.name);
        if (e.type != VFS_FILE || l < 6 || l >= sizeof m->a[0].file) continue;
        const char *x = e.name + l - 5;
        if (x[0] != '.' || (x[1] | 0x20) != 'f' || (x[2] | 0x20) != 'a' || (x[3] | 0x20) != 'p' || (x[4] | 0x20) != 'p')
            continue;
        char p[FO_PATH_MAX], err[120];
        if (fo_join(FAPP_DIR, e.name, p)) continue;
        uint32_t n;
        uint8_t *b = lua_read_file(p, &n, 32u << 20);
        if (!b) continue;
        struct ma_app *a = &m->a[m->n];
        if (fapp_parse(b, n, &a->fi, err, sizeof err) == 0) {
            memcpy(a->file, e.name, l + 1);
            a->icon = load_icon(b, &a->fi);
            m->n++;
        }
        kfree(b);
    }
    vfs_close(d);
    for (int i = 1; i < m->n; i++)                  /* by name */
        for (int j = i; j > 0; j--) {
            const char *u = m->a[j - 1].fi.m.name, *v = m->a[j].fi.m.name;
            int k = 0;
            while (u[k] && (u[k] | 0x20) == (v[k] | 0x20)) k++;
            if ((u[k] | 0x20) <= (v[k] | 0x20)) break;
            struct ma_app t = m->a[j]; m->a[j] = m->a[j - 1]; m->a[j - 1] = t;
        }
}

static void run_app(struct mesapps *m, int i)
{
    char p[FO_PATH_MAX], err[200];
    if (i < 0 || i >= m->n || fo_join(FAPP_DIR, m->a[i].file, p)) return;
    if (fapp_run_file(p, err, sizeof err)) scopy(m->status, err, sizeof m->status);
    else m->status[0] = 0;
}

static const char *const tools[] = { "Atelier Lua", "Installer un paquet...", "Actualiser", "Tutoriel" };
static const int tool_cmd[] = { MC_ATELIER, MC_INSTALL, MC_REFRESH, MC_TUTO };
#define MA_NTOOLS 4

static int32_t tool_x(int i)
{
    int32_t x = 16;
    for (int k = 0; k < i; k++) x += app_text_w(tools[k], 14, 0) + 36;
    return x;
}

static void ma_paint(int h, void *ctx)
{
    struct mesapps *m = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    app_fill(&c, 0, 0, W, H, AW_BG);
    app_fill(&c, 0, 0, W, MA_TOOL_H, AW_SIDE);
    for (int i = 0; i < MA_NTOOLS; i++) {
        int32_t x = tool_x(i), w = app_text_w(tools[i], 14, 0) + 24;
        app_round(&c, x, 10, w, 32, 6, m->hover_btn == i ? 0xFF3A3A3Au : 0xFF2E2E2Eu);
        app_text(&c, x + 12, 17, tools[i], 14, i == 0 ? AF_BOLD : 0, i == 0 ? AW_ACCENT : AW_TEXT);
    }
    app_fill(&c, 0, MA_TOOL_H - 1, W, 1, AW_BORDER);
    int32_t y = MA_TOOL_H + 12 - m->scroll;
    if (!m->n) {
        app_text(&c, 32, MA_TOOL_H + 40, "Aucune application install\xc3\xa9" "e pour l'instant.", 16, AF_BOLD,
                 AW_TEXT);
        app_text_wrap(&c, 32, MA_TOOL_H + 76, W - 64,
                      "Cr\xc3\xa9" "ez la v\xc3\xb4tre dans l'Atelier Lua (bouton ci-dessus) : "
                      "\xc3\xa9" "crivez le programme, "
                      "essayez-le avec F5, puis Programme > Installer dans Mes applications. Un double-clic sur un "
                      "fichier .fapp l'installe aussi.", 14, 0, AW_TEXT2, 20);
    }
    for (int i = 0; i < m->n; i++, y += MA_ROW_H) {
        if (y + MA_ROW_H < MA_TOOL_H || y > H) continue;
        struct ma_app *a = &m->a[i];
        if (i == m->hover || i == m->sel)
            app_round(&c, 12, y, W - 24, MA_ROW_H - 6, 8, i == m->sel ? AW_SEL : AW_HOVER);
        if (a->icon) {
            gfx_surface_t s;
            gfx_surface_init(&s, a->icon, MA_ICON, MA_ICON, MA_ICON);
            gfx_blit(&c.s, 24, y + 9, &s, 0, 0, MA_ICON, MA_ICON);
        } else app_icon_farfa(&c, FI_LUAAPP, MA_ICON, 24, y + 9);
        char t[120];
        scopy(t, a->fi.m.name, sizeof t);
        int tw = app_text(&c, 80, y + 8, t, 15, AF_BOLD, AW_TEXT);
        char v[64];
        uint32_t o = 0;
        v[o++] = ' '; v[o++] = ' ';
        const char *vv = a->fi.m.version;
        while (*vv && o < 30) v[o++] = *vv++;
        if (a->fi.m.author[0]) {
            const char *by = "  \xc2\xb7  ";
            while (*by && o < 40) v[o++] = *by++;
            const char *au = a->fi.m.author;
            while (*au && o < sizeof v - 1) v[o++] = *au++;
        }
        v[o] = 0;
        app_text(&c, 80 + tw, y + 10, v, 13, 0, AW_TEXT3);
        app_text_fit(&c, 80, y + 32, W - 120,
                     a->fi.m.desc[0] ? a->fi.m.desc : a->fi.fmt == 3 ? "Application en C" : "Application Lua",
                     13, 0, AW_TEXT2);
    }
    if (m->status[0]) {
        app_fill(&c, 0, H - 30, W, 30, AW_SIDE);
        app_text_fit(&c, 16, H - 24, W - 32, m->status, 13, 0, AW_ACCENT);
    }
    app_menu_paint(&c, &m->menu);
    app_dialog_paint(&c, &m->dlg);
}

static int app_at(struct mesapps *m, int32_t cy)
{
    if (cy < MA_TOOL_H) return -1;
    int i = (cy - MA_TOOL_H - 12 + m->scroll) / MA_ROW_H;
    return (cy - MA_TOOL_H - 12 + m->scroll) >= 0 && i < m->n ? i : -1;
}

static void ma_cmd(struct mesapps *m, int cmd)
{
    switch (cmd) {
    case MC_RUN: run_app(m, m->sel); break;
    case MC_UNINSTALL:
        if (m->sel < 0 || m->sel >= m->n) break;
        {
            char t[200];
            scopy(t, "\xc2\xab ", sizeof t);
            uint32_t l = (uint32_t)strlen(t);
            scopy(t + l, m->a[m->sel].fi.m.name, sizeof t - l);
            l = (uint32_t)strlen(t);
            scopy(t + l, " \xc2\xbb sera retir\xc3\xa9" "e de Mes applications. "
                  "Ses donn\xc3\xa9" "es (fichiers et r\xc3\xa9glages) "
                  "sont gard\xc3\xa9" "es.", sizeof t - l);
            app_dialog_show(&m->dlg, MD_UNINSTALL, "D\xc3\xa9sinstaller ?", t, "D\xc3\xa9sinstaller", "Annuler", 1);
            m->dlg_kind = MD_UNINSTALL;
            m->dlg_app = m->sel;
        }
        break;
    case MC_ATELIER: atelier_open(NULL); return;
    case MC_INSTALL:
        app_dialog_show(&m->dlg, MD_INSTALL_PATH, "Installer un paquet",
                        "Le chemin complet du fichier .fapp :", "Installer", "Annuler", 0);
        m->dlg.field_on = 1;
        app_field_set(&m->dlg.field, "C:\\Users\\Default\\Downloads\\");
        m->dlg.field.focused = 1;
        m->dlg_kind = MD_INSTALL_PATH;
        break;
    case MC_REFRESH: ma_scan(m); m->status[0] = 0; break;
    case MC_TUTO: browser_open("file:C:\\FarfaOS\\Web\\Aide\\creer-une-application.html"); return;
    default: break;
    }
    appwin_invalidate(m->h);
}

static void dlg_answer(struct mesapps *m, int r)
{
    int kind = m->dlg_kind;
    m->dlg_kind = MD_NONE;
    if (r != APP_DLG_YES) return;
    char err[200];
    if (kind == MD_UNINSTALL && m->dlg_app >= 0 && m->dlg_app < m->n) {
        char p[FO_PATH_MAX];
        if (!fo_join(FAPP_DIR, m->a[m->dlg_app].file, p) && fo_delete(p, NULL) == 0) {
            scopy(m->status, "Application d\xc3\xa9sinstall\xc3\xa9" "e.", sizeof m->status);
            m->sel = -1;
        } else scopy(m->status, "Impossible de supprimer le paquet.", sizeof m->status);
        ma_scan(m);
    } else if (kind == MD_INSTALL_PATH) {
        if (fapp_install(m->dlg.field.text, err, sizeof err)) scopy(m->status, err, sizeof m->status);
        else { scopy(m->status, "Application install\xc3\xa9" "e.", sizeof m->status); ma_scan(m); }
    }
}

static void ma_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct mesapps *m = ctx;
    int pressed = (buttons & 1) && !(m->prev & 1), rpressed = (buttons & 2) && !(m->prev & 2);
    m->prev = buttons;
    int W = (int)wm_get_client_width(h), H = (int)appwin_client_h(h);
    if (m->dlg.open) {
        int r = app_dialog_mouse(&m->dlg, W, H, cx, cy, pressed);
        if (r != APP_DLG_NONE) dlg_answer(m, r);
        appwin_invalidate(h);
        return;
    }
    if (m->menu.open) {
        int r = app_menu_mouse(&m->menu, cx, cy, pressed || rpressed);
        if (r >= 0) ma_cmd(m, r);
        appwin_invalidate(h);
        return;
    }
    int hb = -1;
    if (cy >= 10 && cy < 42)
        for (int i = 0; i < MA_NTOOLS; i++)
            if (cx >= tool_x(i) && cx < tool_x(i) + app_text_w(tools[i], 14, 0) + 24) hb = i;
    int hv = app_at(m, cy);
    if (hb != m->hover_btn || hv != m->hover) { m->hover_btn = hb; m->hover = hv; appwin_invalidate(h); }
    if (pressed && hb >= 0) { ma_cmd(m, tool_cmd[hb]); return; }
    if (pressed && hv >= 0) { m->sel = hv; run_app(m, hv); appwin_invalidate(h); return; }
    if (rpressed && hv >= 0) {
        m->sel = hv;
        static const app_menu_item_t it[] = {
            { "Lancer", MC_RUN, 1, 0, APP_ICON(ICON_FORWARD), NULL },
            { "D\xc3\xa9sinstaller", MC_UNINSTALL, 1, 1, APP_ICON(ICON_DELETE), NULL },
        };
        app_menu_show(&m->menu, cx, cy, it, 2, W, H);
        appwin_invalidate(h);
    }
}

static int ma_key(int h, void *ctx, const appkey_t *k)
{
    struct mesapps *m = ctx;
    if (m->dlg.open) {
        int r = app_dialog_key(&m->dlg, k);
        if (r != APP_DLG_NONE) dlg_answer(m, r);
        appwin_invalidate(h);
        return 1;
    }
    if (m->menu.open) {
        int r = app_menu_key(&m->menu, k);
        if (r >= 0) ma_cmd(m, r);
        appwin_invalidate(h);
        return 1;
    }
    if (k->code == AK_DOWN && m->sel + 1 < m->n) m->sel++;
    else if (k->code == AK_UP && m->sel > 0) m->sel--;
    else if (k->code == AK_ENTER) run_app(m, m->sel);
    else if (k->code == AK_DELETE) ma_cmd(m, MC_UNINSTALL);
    else if (k->code == AK_F5) ma_cmd(m, MC_REFRESH);
    else return 0;
    appwin_invalidate(h);
    return 1;
}

static void ma_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct mesapps *m = ctx;
    (void)cx; (void)cy;
    int H = (int)appwin_client_h(h), maxs = m->n * MA_ROW_H + 24 - (H - MA_TOOL_H);
    m->scroll += notches * 48;
    if (m->scroll > maxs) m->scroll = maxs;
    if (m->scroll < 0) m->scroll = 0;
    appwin_invalidate(h);
}

static void ma_destroyed(int h, void *ctx)
{
    struct mesapps *m = ctx;
    (void)h;
    ma_clear(m);
    kfree(m);
    s_ma_open = -1;
}

static const app_menubar_entry_t ma_bar[] = { { "Fichier", 'f' }, { "Aide", 'a' } };

static int ma_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct mesapps *m = ctx;
    (void)h;
    int n = 0;
    if (max < 6) return 0;
    m->menu.open = 0;
    if (menu == 0) {
        it[n++] = (app_menu_item_t){ "Nouvelle application (Atelier Lua)", MC_ATELIER, 1, 0, APP_ICON(ICON_NEW), NULL };
        it[n++] = (app_menu_item_t){ "Installer un paquet...", MC_INSTALL, 1, 0, APP_ICON(ICON_DOWNLOAD), NULL };
        it[n++] = (app_menu_item_t){ "Actualiser", MC_REFRESH, 1, 0, APP_ICON(ICON_REFRESH), "F5" };
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), "Alt+F4" };
    } else {
        it[n++] = (app_menu_item_t){ "Tutoriel : cr\xc3\xa9" "er une application", MC_TUTO, 1, 0,
                                     APP_ICON(ICON_INFO), NULL };
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 1, APP_ICON(ICON_INFO), NULL };
    }
    return n;
}

static void ma_menu_cmd(int h, void *ctx, int id) { (void)h; ma_cmd(ctx, id); }

static const appwin_ops_t ma_ops = {
    .paint = ma_paint, .mouse = ma_mouse, .key = ma_key, .wheel = ma_wheel, .destroyed = ma_destroyed,
    .menu_items = ma_menu_items, .menu_cmd = ma_menu_cmd,
};

void mesapps_open(void)
{
    if (s_ma_open >= 0 && appwin_kind(s_ma_open) == APPK_MYAPPS) {
        struct mesapps *m;
        (void)m;
        wm_raise_window(s_ma_open);
        wm_focus_window(s_ma_open);
        return;
    }
    struct mesapps *m = kmalloc_zeroed(sizeof *m);
    if (!m) return;
    m->hover = m->hover_btn = m->sel = -1;
    int h = wm_create_window("Mes applications", 320, 140, 760, 560, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(m); return; }
    m->h = h;
    if (appwin_attach(h, &ma_ops, m)) { wm_destroy_window(h); kfree(m); return; }
    appwin_set_kind(h, APPK_MYAPPS);
    appwin_set_menubar(h, ma_bar, 2);
    s_ma_open = h;
    ma_scan(m);
    wm_raise_window(h);
    wm_focus_window(h);
}

/* ------------------------------------------- a .fapp opened from a folder */

struct fopen_w {
    int  h, hover, ok;
    char path[FO_PATH_MAX];
    struct fapp_info fi;
    char msg[240];
};

static void fw_paint(int h, void *ctx)
{
    struct fopen_w *f = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    app_fill(&c, 0, 0, W, H, AW_BG);
    if (f->ok) {
        app_text(&c, 24, 20, f->fi.m.name, 18, AF_BOLD, AW_TEXT);
        char t[96];
        scopy(t, "Version ", sizeof t);
        uint32_t l = (uint32_t)strlen(t);
        scopy(t + l, f->fi.m.version, sizeof t - l);
        if (f->fi.m.author[0]) {
            l = (uint32_t)strlen(t);
            scopy(t + l, "  \xc2\xb7  par ", sizeof t - l);
            l = (uint32_t)strlen(t);
            scopy(t + l, f->fi.m.author, sizeof t - l);
        }
        app_text(&c, 24, 50, t, 13, 0, AW_TEXT3);
        const int native = f->fi.fmt == 3;
        app_text_wrap(&c, 24, 78, W - 48,
                      f->fi.m.desc[0] ? f->fi.m.desc : native ? "Application en C." : "Application Lua.",
                      14, 0, AW_TEXT2, 20);
        app_text_wrap(&c, 24, H - 100, W - 48,
                      native ? "Programme en C : n'installez que des applications venant de quelqu'un de "
                               "confiance, il peut lire et modifier tous vos fichiers."
                             : "N'installez que des applications venant de quelqu'un de confiance : elles peuvent "
                               "lire et modifier vos documents.", 12, 0, AW_TEXT3, 17);
    } else {
        app_text(&c, 24, 20, "Paquet refus\xc3\xa9", 18, AF_BOLD, AW_TEXT);
        app_text_wrap(&c, 24, 56, W - 48, f->msg, 14, 0, AW_TEXT2, 20);
    }
    static const char *const lab[] = { "Installer", "Essayer", "Annuler" };
    for (int i = f->ok ? 0 : 2; i < 3; i++) {
        int32_t x = W - 24 - (3 - i) * 116, y = H - 52;
        uint32_t bg = i == 0 ? AW_ACCENT : (f->hover == i ? 0xFF454545u : 0xFF3A3A3Au);
        app_round(&c, x, y, 108, 34, 6, bg);
        if (i == 0 && f->hover == 0) gfx_fill_rounded_rect(&c.s, x, y, 108, 34, 6, 0x30FFFFFFu);
        int tw = app_text_w(lab[i], 14, i == 0 ? AF_BOLD : 0);
        app_text(&c, x + (108 - tw) / 2, y + 8, lab[i], 14, i == 0 ? AF_BOLD : 0, i == 0 ? 0xFF102030u : AW_TEXT);
    }
}

static void fw_do(struct fopen_w *f, int i)
{
    char err[200];
    if (i == 0) {
        if (fapp_install(f->path, err, sizeof err)) {
            f->ok = 0;
            scopy(f->msg, err, sizeof f->msg);
            appwin_invalidate(f->h);
            return;
        }
        /* The list first, then the dialog goes: opened after, the list could
         * get the handle of the window being closed, and lose its clicks. */
        mesapps_open();
        app_close_window(f->h);
        return;
    }
    if (i == 1) {
        if (fapp_run_file(f->path, err, sizeof err)) {
            f->ok = 0;
            scopy(f->msg, err, sizeof f->msg);
            appwin_invalidate(f->h);
            return;
        }
    }
    app_close_window(f->h);
}

static void fw_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct fopen_w *f = ctx;
    int W = (int)wm_get_client_width(h), H = (int)appwin_client_h(h), hv = -1;
    for (int i = f->ok ? 0 : 2; i < 3; i++) {
        int32_t x = W - 24 - (3 - i) * 116, y = H - 52;
        if (cx >= x && cx < x + 108 && cy >= y && cy < y + 34) hv = i;
    }
    if (hv != f->hover) { f->hover = hv; appwin_invalidate(h); }
    if ((buttons & 1) && hv >= 0) fw_do(f, hv);
}

static int fw_key(int h, void *ctx, const appkey_t *k)
{
    struct fopen_w *f = ctx;
    (void)h;
    if (k->code == AK_ESC) { fw_do(f, 2); return 1; }
    if (k->code == AK_ENTER && f->ok) { fw_do(f, 0); return 1; }
    return 0;
}

static void fw_destroyed(int h, void *ctx) { (void)h; kfree(ctx); }
static const appwin_ops_t fw_ops = { .paint = fw_paint, .mouse = fw_mouse, .key = fw_key, .destroyed = fw_destroyed };

void fapp_open_file(const char *path)
{
    struct fopen_w *f = kmalloc_zeroed(sizeof *f);
    if (!f) return;
    f->hover = -1;
    scopy(f->path, path, sizeof f->path);
    uint32_t n;
    uint8_t *b = lua_read_file(path, &n, 32u << 20);
    if (!b) scopy(f->msg, "Fichier illisible.", sizeof f->msg);
    else {
        f->ok = fapp_parse(b, n, &f->fi, f->msg, sizeof f->msg) == 0;
        if (f->ok && f->fi.fmt == 1) {
            f->ok = 0;
            scopy(f->msg, "Ce paquet contient un programme en C de FarfaOS 2 : il ne fonctionne pas sur FarfaOS 64.",
                  sizeof f->msg);
        }
        kfree(b);
    }
    int h = wm_create_window(f->ok ? "Installer une application" : "Paquet d'application", 420, 260, 520, 300,
                             WM_DIALOG_FLAGS);
    if (h < 0) { kfree(f); return; }
    f->h = h;
    if (appwin_attach(h, &fw_ops, f)) { wm_destroy_window(h); kfree(f); return; }
    wm_raise_window(h);
    wm_focus_window(h);
}

/* mesapps.exe: Mes applications; mesapps.exe open:<paquet> asks, then
 * installs; mesapps.exe run:<paquet> runs it (the installer of the live
 * system). The Lua programs it starts are windows of this program. */
int farfa_app_main(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : NULL;
    if (a && !strncmp(a, "run:", 4)) {
        char err[160];
        if (fapp_run_file(a + 4, err, sizeof err)) {
            klog(LOG_WARN, "mesapps", "%s: %s", a + 4, err);
            return 1;
        }
    } else if (a && !strncmp(a, "open:", 5)) {
        fapp_open_file(a + 5);
    } else {
        mesapps_open();
    }
    return 0;
}
