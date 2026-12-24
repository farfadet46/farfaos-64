/* ============================================================================
 * imageview.c -- FarfaOS "Visionneuse d'images", an image viewer
 *
 * Opens PNG, JPEG, BMP, GIF and TGA files (the kernel decoder in
 * kernel/image.c), shows them fitted to the window or at a chosen zoom
 * (wheel, drag to pan when the image overflows), steps through the pictures
 * of the same folder with the arrow keys or the toolbar, and can set the
 * current picture as the desktop wallpaper. Decoding runs on a worker
 * thread (the compositor never waits on the disk); the copy scaled to the
 * window size is cached by the paint side and redone only when the size,
 * the zoom or the picture changes.
 *
 * Keys: Left/Right (Page Up/Page Down, Space) previous/next picture,
 * '+'/'-' zoom, '0' fit to window, '1' actual size, F5 reload.
 * Double-click toggles fit <-> actual size; the wheel zooms.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/desktop.h"
#include "desktop/farfa_icons.h"
#include "desktop/fileops.h"
#include "desktop/wm.h"
#include "kernel/image.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"
#include "farfa.h"
#include "libc/string.h"

#define IV_TOOL_H    44
#define IV_STATUS_H  26
#define IV_ZOOM_MIN  50u        /* 5 % */
#define IV_ZOOM_MAX  1600u      /* 1600 % */
#define IV_MAX_PIXELS (24000000u)

enum { ACT_PREV, ACT_NEXT, ACT_ZOOM_OUT, ACT_ZOOM_IN, ACT_FIT, ACT_REAL, ACT_WALLPAPER, ACT_COUNT };

static const char iv_wp_label[] = "D\xc3\xa9" "finir en fond d'" "\xc3\xa9" "cran";

struct iv_result {
    uint32_t gen;
    int      err;
    image_t  img;
};

struct iv_req {
    struct imageview *v;
    uint32_t          gen;
    char              path[FO_PATH_MAX];
};

struct imageview {
    int                   h;
    int                   refs;        /* window + running workers */
    int                   closed;
    spinlock_t            lock;
    struct iv_result     *done;        /* under lock */
    uint32_t              gen;         /* current load */
    int                   loading;
    char                  path[FO_PATH_MAX];
    char                  status[192];
    image_t               img;         /* current picture, decoded */
    int                   have;
    image_t               scaled;      /* paint-side cache at (scaled_w, scaled_h) */
    uint32_t              scaled_w, scaled_h;
    int                   scaled_failed;
    int                   fit;         /* 1: fit to the window */
    uint32_t              zoom_pm;     /* permille when fit is off */
    int32_t               pan_x, pan_y;
    char                **names;       /* pictures of the folder, sorted */
    uint32_t              n_names;
    app_menu_t            menu;
    int                   hover_btn;
    uint8_t               prev_buttons;
    int                   dragging;
    int32_t               drag_last_x, drag_last_y;
    uint64_t              last_click_ms;
    int32_t               last_click_x, last_click_y;
};

/* ------------------------------------------------------------------ helpers */

static void copy_str(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0;
    if (!cap) return;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static int ch_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static int name_cmp_ci(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = ch_lower((unsigned char)*a), cb = ch_lower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return ch_lower((unsigned char)*a) - ch_lower((unsigned char)*b);
}

static int ext_is_image(const char *name)
{
    static const char *list[] = { "png", "jpg", "jpeg", "bmp", "gif", "tga" };
    const char *e = strrchr(name, '.');
    if (!e) return 0;
    e++;
    for (unsigned i = 0; i < sizeof list / sizeof list[0]; i++)
        if (!name_cmp_ci(e, list[i])) return 1;
    return 0;
}

static void put_str(char *buf, uint32_t cap, uint32_t *o, const char *s)
{
    while (*s && *o + 1 < cap) buf[(*o)++] = *s++;
    buf[*o] = 0;
}

static void put_u32(char *buf, uint32_t cap, uint32_t *o, uint32_t v)
{
    char tmp[11];
    int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n > 0 && *o + 1 < cap) buf[(*o)++] = tmp[--n];
    buf[*o] = 0;
}

static void set_status(struct imageview *v, const char *s) { copy_str(v->status, sizeof v->status, s); }

static void result_free(struct iv_result *r)
{
    if (!r) return;
    if (r->img.pixels) image_free(&r->img);
    kfree(r);
}

static void free_names(struct imageview *v)
{
    for (uint32_t i = 0; i < v->n_names; i++) kfree(v->names[i]);
    kfree(v->names);
    v->names = NULL;
    v->n_names = 0;
}

static void reset_scaled(struct imageview *v)
{
    if (v->scaled.pixels) image_free(&v->scaled);
    memset(&v->scaled, 0, sizeof v->scaled);
    v->scaled_w = v->scaled_h = 0;
    v->scaled_failed = 0;
}

static void put_ref(struct imageview *v)
{
    if (__atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        result_free(v->done);
        if (v->img.pixels) image_free(&v->img);
        if (v->scaled.pixels) image_free(&v->scaled);
        free_names(v);
        kfree(v);
    }
}

static void set_title(struct imageview *v)
{
    char t[128];
    uint32_t o = 0;
    t[0] = 0;
    if (v->path[0]) put_str(t, sizeof t, &o, fo_base(v->path));
    if (o) put_str(t, sizeof t, &o, " - ");
    put_str(t, sizeof t, &o, "Visionneuse d'images");
    wm_set_title(v->h, t);
}

/* The pictures of the current folder, sorted by name (for prev/next). */
static void rebuild_siblings(struct imageview *v)
{
    char dir[FO_PATH_MAX];
    struct vfs_node *d;
    struct vfs_dirent *de;
    uint32_t cap = 0;

    free_names(v);
    if (!v->path[0]) return;
    fo_parent(v->path, dir);
    d = vfs_open_listed(dir);
    if (!d) return;
    de = kmalloc(sizeof *de);
    if (!de) { vfs_close(d); return; }
    for (uint32_t i = 0; i < 100000 && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..") || de->no_file) continue;
        if (de->type == VFS_DIRECTORY || !ext_is_image(de->name)) continue;
        if (v->n_names >= 1024) break;
        if (v->n_names == cap) {
            uint32_t ncap = cap ? cap * 2 : 64;
            char **nn = kmalloc(ncap * sizeof *nn);
            if (!nn) break;
            if (v->names) memcpy(nn, v->names, v->n_names * sizeof *nn);
            kfree(v->names);
            v->names = nn;
            cap = ncap;
        }
        uint32_t len = (uint32_t)strlen(de->name) + 1;
        char *nm = kmalloc(len);
        if (!nm) break;
        memcpy(nm, de->name, len);
        v->names[v->n_names++] = nm;
    }
    kfree(de);
    vfs_close(d);
    for (uint32_t i = 1; i < v->n_names; i++) {
        char *key = v->names[i];
        uint32_t j = i;
        while (j > 0 && name_cmp_ci(v->names[j - 1], key) > 0) { v->names[j] = v->names[j - 1]; j--; }
        v->names[j] = key;
    }
}

static int current_index(const struct imageview *v)
{
    const char *base = fo_base(v->path);
    for (uint32_t i = 0; i < v->n_names; i++)
        if (!name_cmp_ci(v->names[i], base)) return (int)i;
    return -1;
}

static void build_status(struct imageview *v)
{
    char b[192];
    uint32_t o = 0;
    b[0] = 0;
    put_str(b, sizeof b, &o, fo_base(v->path));
    if (v->have) {
        put_str(b, sizeof b, &o, " - ");
        put_u32(b, sizeof b, &o, v->img.width);
        put_str(b, sizeof b, &o, " x ");
        put_u32(b, sizeof b, &o, v->img.height);
    }
    if (v->n_names > 1) {
        int idx = current_index(v);
        put_str(b, sizeof b, &o, " - ");
        put_u32(b, sizeof b, &o, idx >= 0 ? (uint32_t)idx + 1 : 0);
        put_str(b, sizeof b, &o, "/");
        put_u32(b, sizeof b, &o, v->n_names);
    }
    copy_str(v->status, sizeof v->status, b);
}

/* ------------------------------------------------------------------- loading */

static void load_main(void *arg)
{
    struct iv_req *rq = arg;
    struct imageview *v = rq->v;
    struct iv_result *res = kmalloc_zeroed(sizeof *res);
    if (!res) { put_ref(v); kfree(rq); return; }
    res->gen = rq->gen;
    res->err = image_load(&res->img, rq->path);

    uint64_t irq;
    spin_lock_irqsave(&v->lock, &irq);
    struct iv_result *old = NULL;
    if (!__atomic_load_n(&v->closed, __ATOMIC_ACQUIRE) &&
        res->gen == __atomic_load_n(&v->gen, __ATOMIC_ACQUIRE)) {
        old = v->done;
        v->done = res;
        res = NULL;
    }
    spin_unlock_irqrestore(&v->lock, irq);
    result_free(old);
    result_free(res);
    if (!__atomic_load_n(&v->closed, __ATOMIC_ACQUIRE)) appwin_invalidate(v->h);
    kfree(rq);
    put_ref(v);
}

static void go_to(struct imageview *v, const char *path, int rebuild)
{
    struct iv_req *rq;
    if (!path || !path[0]) return;
    copy_str(v->path, sizeof v->path, path);
    reset_scaled(v);
    v->pan_x = v->pan_y = 0;
    v->fit = 1;
    v->zoom_pm = 1000;
    if (rebuild) rebuild_siblings(v);
    rq = kmalloc(sizeof *rq);
    if (!rq) { set_status(v, "M\xc3\xa9" "moire insuffisante."); appwin_invalidate(v->h); return; }
    rq->v = v;
    rq->gen = __atomic_add_fetch(&v->gen, 1, __ATOMIC_ACQ_REL);
    copy_str(rq->path, sizeof rq->path, v->path);
    v->loading = 1;
    set_status(v, "Chargement\xe2\x80\xa6");
    __atomic_add_fetch(&v->refs, 1, __ATOMIC_ACQ_REL);
    if (kthread_create_detached(load_main, rq, 65536u) < 0) {
        put_ref(v);
        kfree(rq);
        v->loading = 0;
        set_status(v, "Impossible de lancer le chargement.");
    }
    set_title(v);
    appwin_invalidate(v->h);
}

static void step_picture(struct imageview *v, int dir)
{
    char target[FO_PATH_MAX];
    char dirpath[FO_PATH_MAX];
    int idx, nidx;

    if (!v->path[0]) return;
    rebuild_siblings(v);
    if (!v->n_names) return;
    idx = current_index(v);
    if (idx < 0) idx = dir > 0 ? -1 : 0;
    nidx = (int)((idx + dir + (int)v->n_names) % (int)v->n_names);
    fo_parent(v->path, dirpath);
    if (fo_join(dirpath, v->names[nidx], target)) return;
    go_to(v, target, 0);
}

/* -------------------------------------------------------------------- sizing */

static void view_size(struct imageview *v, uint32_t *vw, uint32_t *vh)
{
    uint32_t w = wm_get_client_width(v->h), h = appwin_client_h(v->h);
    *vw = w ? w : 1;
    *vh = h > (uint32_t)(IV_TOOL_H + IV_STATUS_H) ? h - IV_TOOL_H - IV_STATUS_H : 1;
}

static void disp_dims(const struct imageview *v, uint32_t vw, uint32_t vh, uint32_t *dw, uint32_t *dh)
{
    uint32_t iw = v->img.width ? v->img.width : 1;
    uint32_t ih = v->img.height ? v->img.height : 1;
    uint32_t w, h;
    if (v->fit) {
        w = vw;
        h = (uint32_t)(((uint64_t)ih * vw) / iw);
        if (!h) h = 1;
        if (h > vh) {
            h = vh;
            w = (uint32_t)(((uint64_t)iw * vh) / ih);
            if (!w) w = 1;
        }
    } else {
        w = (uint32_t)(((uint64_t)iw * v->zoom_pm) / 1000);
        h = (uint32_t)(((uint64_t)ih * v->zoom_pm) / 1000);
        if (!w) w = 1;
        if (!h) h = 1;
    }
    while ((uint64_t)w * h > IV_MAX_PIXELS && w > 1 && h > 1) { w /= 2; h /= 2; }
    *dw = w;
    *dh = h;
}

static uint32_t effective_pm(const struct imageview *v, uint32_t vw, uint32_t vh)
{
    uint32_t dw, dh;
    if (!v->img.width) return 1000;
    disp_dims(v, vw, vh, &dw, &dh);
    uint32_t pm = (uint32_t)(((uint64_t)dw * 1000) / v->img.width);
    return pm ? pm : 1;
}

static void clamp_pan(struct imageview *v, uint32_t vw, uint32_t vh, uint32_t dw, uint32_t dh)
{
    int32_t mx = dw > vw ? (int32_t)(dw - vw) : 0;
    int32_t my = dh > vh ? (int32_t)(dh - vh) : 0;
    if (v->pan_x < 0) v->pan_x = 0;
    if (v->pan_y < 0) v->pan_y = 0;
    if (v->pan_x > mx) v->pan_x = mx;
    if (v->pan_y > my) v->pan_y = my;
}

/* Zoom while keeping the centre of the view at the same image point. */
static void set_zoom_pm(struct imageview *v, uint32_t pm)
{
    uint32_t vw, vh, odw = 0, ndh = 0, ndw = 0;
    int64_t fx = 500, fy = 500;
    view_size(v, &vw, &vh);
    if (v->have) {
        uint32_t odh = 0;
        disp_dims(v, vw, vh, &odw, &odh);
        if (odw) fx = ((int64_t)v->pan_x + (int64_t)vw / 2) * 1000 / (int64_t)odw;
        if (odh) fy = ((int64_t)v->pan_y + (int64_t)vh / 2) * 1000 / (int64_t)odh;
    }
    if (pm < IV_ZOOM_MIN) pm = IV_ZOOM_MIN;
    if (pm > IV_ZOOM_MAX) pm = IV_ZOOM_MAX;
    v->fit = 0;
    v->zoom_pm = pm;
    if (v->have) {
        disp_dims(v, vw, vh, &ndw, &ndh);
        v->pan_x = (int32_t)(fx * (int64_t)ndw / 1000 - (int64_t)vw / 2);
        v->pan_y = (int32_t)(fy * (int64_t)ndh / 1000 - (int64_t)vh / 2);
        clamp_pan(v, vw, vh, ndw, ndh);
    }
    appwin_invalidate(v->h);
}

static void zoom_step(struct imageview *v, int dir)
{
    uint32_t vw, vh, pm;
    if (!v->have) return;
    view_size(v, &vw, &vh);
    pm = effective_pm(v, vw, vh);
    pm = dir > 0 ? pm + pm / 4 + 1 : pm * 4 / 5;
    set_zoom_pm(v, pm);
}

static const image_t *ensure_scaled(struct imageview *v, uint32_t dw, uint32_t dh)
{
    if (dw == v->img.width && dh == v->img.height) return &v->img;
    if (v->scaled.pixels && v->scaled_w == dw && v->scaled_h == dh) return &v->scaled;
    if (v->scaled_failed && v->scaled_w == dw && v->scaled_h == dh) return &v->img;
    reset_scaled(v);
    if (image_scale(&v->scaled, &v->img, dw, dh, IMAGE_FIT_STRETCH) == 0) {
        v->scaled_w = dw;
        v->scaled_h = dh;
        return &v->scaled;
    }
    v->scaled_w = dw;
    v->scaled_h = dh;
    v->scaled_failed = 1;
    return &v->img;
}

static void blit_region(app_canvas_t *c, const image_t *im, int32_t dx, int32_t dy,
                        int32_t sx, int32_t sy, uint32_t w, uint32_t h)
{
    gfx_surface_t s;
    memset(&s, 0, sizeof s);
    s.pixels = im->pixels;
    s.width = im->width;
    s.height = im->height;
    s.stride = im->width;
    s.owner = GFX_BORROWED;
    s.storage = im->pixels;
    s.storage_width = im->width;
    s.storage_height = im->height;
    gfx_blit(&c->s, dx, dy, &s, sx, sy, w, h);
}

/* ------------------------------------------------------------------ painting */

static const struct { system_icon_t icon; const char *tip; } iv_tools[] = {
    { ICON_BACK,        "Image pr\xc3\xa9" "c\xc3\xa9" "dente" },
    { ICON_FORWARD,     "Image suivante" },
    { ICON_ZOOM_OUT,    "Zoom arri\xc3\xa8" "re" },
    { ICON_ZOOM_IN,     "Zoom avant" },
    { ICON_FULLSCREEN,  "Ajuster \xc3\xa0" " la fen\xc3\xaa" "tre" },
    { ICON_GRID,        "Taille r\xc3\xa9" "elle (100 %)" },
};
#define IV_NTOOLS ((int)(sizeof iv_tools / sizeof iv_tools[0]))

static int32_t wp_btn_w(void) { return (int32_t)app_text_w(iv_wp_label, 14, 0) + 28; }

static void iv_paint(int h, void *ctx)
{
    struct imageview *v = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    int vh = H - IV_TOOL_H - IV_STATUS_H;

    app_fill(&c, 0, 0, W, H, 0xFF1C1C1Cu);

    /* toolbar */
    app_fill(&c, 0, 0, W, IV_TOOL_H, AW_SIDE);
    int on[IV_NTOOLS];
    on[ACT_PREV] = v->n_names > 1;
    on[ACT_NEXT] = v->n_names > 1;
    on[ACT_ZOOM_OUT] = on[ACT_ZOOM_IN] = on[ACT_FIT] = on[ACT_REAL] = v->have;
    for (int i = 0; i < IV_NTOOLS; i++)
        app_button(&c, 8 + i * 38, 8, 32, 28, iv_tools[i].icon, NULL, v->hover_btn == i, on[i]);
    {
        int32_t bw = wp_btn_w(), bx = W - bw - 12;
        int en = v->have && !v->loading;
        uint32_t fill = !en ? 0xFF2A2A2Au : v->hover_btn == ACT_WALLPAPER ? 0xFF454545u : 0xFF3A3A3Au;
        app_round(&c, bx, 8, bw, 28, 4, fill);
        app_text(&c, bx + 14, 15, iv_wp_label, 14, 0, en ? AW_TEXT : AW_TEXT3);
    }
    app_fill(&c, 0, IV_TOOL_H - 1, W, 1, AW_BORDER);

    /* viewport */
    if (vh > 0) app_fill(&c, 0, IV_TOOL_H, W, vh, 0xFF141414u);
    if (v->have) {
        uint32_t vw = W > 0 ? (uint32_t)W : 1, vvh = vh > 0 ? (uint32_t)vh : 1;
        uint32_t dw, dh;
        disp_dims(v, vw, vvh, &dw, &dh);
        const image_t *src = ensure_scaled(v, dw, dh);
        if (src == &v->img) { dw = src->width; dh = src->height; }
        clamp_pan(v, vw, vvh, dw, dh);
        int32_t dx = dw <= vw ? (int32_t)(vw - dw) / 2 : -v->pan_x;
        int32_t dy = dh <= vvh ? (int32_t)(vvh - dh) / 2 : -v->pan_y;
        int32_t sx = dx < 0 ? -dx : 0, sy = dy < 0 ? -dy : 0;
        int32_t ddx = dx < 0 ? 0 : dx, ddy = dy < 0 ? 0 : dy;
        uint32_t cw = dw - (uint32_t)sx, ch = dh - (uint32_t)sy;
        if (cw > vw - (uint32_t)ddx) cw = vw - (uint32_t)ddx;
        if (ch > vvh - (uint32_t)ddy) ch = vvh - (uint32_t)ddy;
        if (cw && ch) blit_region(&c, src, ddx, IV_TOOL_H + ddy, sx, sy, cw, ch);
        if (v->loading) app_fill(&c, 0, IV_TOOL_H, W, 2, AW_ACCENT);
    } else if (v->loading) {
        const char *s = "Chargement\xe2\x80\xa6";
        app_text(&c, (W - app_text_w(s, 14, 0)) / 2, IV_TOOL_H + vh / 2 - 8, s, 14, 0, AW_TEXT2);
    } else if (!v->path[0]) {
        const char *s1 = "Aucune image ouverte";
        const char *s2 = "Double-cliquez une image (.png, .jpg, .bmp, .gif) dans l'Explorateur.";
        app_icon_farfa(&c, FI_IMAGE, 40, (W - 40) / 2, IV_TOOL_H + vh / 2 - 46);
        app_text(&c, (W - app_text_w(s1, 16, AF_BOLD)) / 2, IV_TOOL_H + vh / 2, s1, 16, AF_BOLD, AW_TEXT);
        app_text_fit(&c, 16, IV_TOOL_H + vh / 2 + 24, W - 32, s2, 13, 0, AW_TEXT3);
    } else {
        app_icon(&c, ICON_WARNING, 40, (W - 40) / 2, IV_TOOL_H + vh / 2 - 40);
        app_text_fit(&c, 16, IV_TOOL_H + vh / 2 + 8, W - 32, v->status, 14, 0, AW_TEXT2);
    }

    /* status bar */
    app_fill(&c, 0, H - IV_STATUS_H, W, IV_STATUS_H, AW_SIDE);
    const char *st = v->hover_btn == ACT_WALLPAPER ? iv_wp_label
                   : v->hover_btn >= 0 && v->hover_btn < IV_NTOOLS ? iv_tools[v->hover_btn].tip
                   : v->status;
    app_text_fit(&c, 12, H - IV_STATUS_H + 5, W - 24, st, 13, 0, AW_TEXT2);
    if (v->have) {
        uint32_t vw = W > 0 ? (uint32_t)W : 1, vvh = vh > 0 ? (uint32_t)vh : 1;
        uint32_t pm = effective_pm(v, vw, vvh);
        char zb[24];
        uint32_t o = 0;
        zb[0] = 0;
        put_u32(zb, sizeof zb, &o, pm / 10);
        put_str(zb, sizeof zb, &o, ",");
        put_u32(zb, sizeof zb, &o, pm % 10);
        put_str(zb, sizeof zb, &o, " %");
        app_text(&c, W - 12 - (int)app_text_w(zb, 13, 0), H - IV_STATUS_H + 5, zb, 13, 0, AW_TEXT3);
    }
    app_menu_paint(&c, &v->menu);
}

/* --------------------------------------------------------------------- input */

static void do_wallpaper(struct imageview *v)
{
    char mode[24], p[FO_PATH_MAX];
    mode[0] = 0;
    desktop_get_wallpaper(p, sizeof p, mode, sizeof mode);
    if (!mode[0]) copy_str(mode, sizeof mode, "fill");
    if (desktop_set_wallpaper(v->path, mode) == 0)
        set_status(v, "Fond d'" "\xc3\xa9" "cran mis \xc3\xa0" " jour.");
    else
        set_status(v, "L'arri\xc3\xa8" "re-plan est d\xc3\xa9" "j\xc3\xa0 en cours de changement\xe2\x80\xa6");
    appwin_invalidate(v->h);
}

static void do_action(struct imageview *v, int act)
{
    switch (act) {
    case ACT_PREV:     step_picture(v, -1); break;
    case ACT_NEXT:     step_picture(v, 1); break;
    case ACT_ZOOM_OUT: zoom_step(v, -1); break;
    case ACT_ZOOM_IN:  zoom_step(v, 1); break;
    case ACT_FIT:      v->fit = 1; v->pan_x = v->pan_y = 0; appwin_invalidate(v->h); break;
    case ACT_REAL:     v->pan_x = v->pan_y = 0; set_zoom_pm(v, 1000); break;
    case ACT_WALLPAPER:
        if (v->have && !v->loading) do_wallpaper(v);
        break;
    default: break;
    }
}

static int btn_at(struct imageview *v, int32_t cx, int32_t cy, int32_t W)
{
    int32_t bw = wp_btn_w();
    if (cy >= 8 && cy < 36) {
        if (cx >= W - bw - 12 && cx < W - 12) return ACT_WALLPAPER;
        for (int i = 0; i < IV_NTOOLS; i++)
            if (cx >= 8 + i * 38 && cx < 40 + i * 38) return i;
    }
    (void)v;
    return -1;
}

static void iv_mouse(int h, void *ctx, int32_t cx, int32_t cy, uint8_t buttons)
{
    struct imageview *v = ctx;
    int pressed = (buttons & 1) && !(v->prev_buttons & 1);
    int released = !(buttons & 1) && (v->prev_buttons & 1);
    int rpressed = (buttons & 2) && !(v->prev_buttons & 2);
    v->prev_buttons = buttons;
    int32_t W = (int32_t)wm_get_client_width(h);

    if (v->menu.open) {
        int hv = v->menu.hover;
        int r = app_menu_mouse(&v->menu, cx, cy, pressed || rpressed);
        if (r >= 0) do_action(v, r);
        if (r != APP_MENU_NONE || hv != v->menu.hover) appwin_invalidate(h);
        return;
    }

    int hb = btn_at(v, cx, cy, W);
    if (hb != v->hover_btn) { v->hover_btn = hb; appwin_invalidate(h); }

    if (v->dragging) {
        if (released || !(buttons & 1)) { v->dragging = 0; return; }
        if (v->have) {
            uint32_t vw, vh, dw, dh;
            view_size(v, &vw, &vh);
            disp_dims(v, vw, vh, &dw, &dh);
            v->pan_x -= cx - v->drag_last_x;
            v->pan_y -= cy - v->drag_last_y;
            clamp_pan(v, vw, vh, dw, dh);
        }
        v->drag_last_x = cx;
        v->drag_last_y = cy;
        appwin_invalidate(h);
        return;
    }

    if (pressed && cy < IV_TOOL_H) {
        int b = btn_at(v, cx, cy, W);
        if (b >= 0) do_action(v, b);
        return;
    }

    if (rpressed) {
        if (v->have) {
            app_menu_item_t it[5];
            int n = 0;
            it[n++] = (app_menu_item_t){ "Image pr\xc3\xa9" "c\xc3\xa9" "dente", ACT_PREV,
                                         (uint8_t)(v->n_names > 1), 0, APP_ICON(ICON_BACK), NULL };
            it[n++] = (app_menu_item_t){ "Image suivante", ACT_NEXT,
                                         (uint8_t)(v->n_names > 1), 0, APP_ICON(ICON_FORWARD), NULL };
            it[n++] = (app_menu_item_t){ "Ajuster \xc3\xa0" " la fen\xc3\xaa" "tre", ACT_FIT, 1, 1, 0, "0" };
            it[n++] = (app_menu_item_t){ "Taille r\xc3\xa9" "elle", ACT_REAL, 1, 0, 0, "1" };
            it[n++] = (app_menu_item_t){ "D\xc3\xa9" "finir en fond d'" "\xc3\xa9" "cran", ACT_WALLPAPER,
                                         1, 1, 0, NULL };
            app_menu_show(&v->menu, cx, cy, it, n, W, (int32_t)appwin_client_h(h));
            appwin_invalidate(h);
        }
        return;
    }

    if (pressed && cy >= IV_TOOL_H && v->have) {
        uint64_t now = app_now_ms();
        int dbl = now - v->last_click_ms < app_dblclick_ms() &&
                  cx - v->last_click_x < 8 && v->last_click_x - cx < 8 &&
                  cy - v->last_click_y < 8 && v->last_click_y - cy < 8;
        v->last_click_ms = now;
        v->last_click_x = cx;
        v->last_click_y = cy;
        if (dbl) {
            if (v->fit) { v->pan_x = v->pan_y = 0; set_zoom_pm(v, 1000); }
            else { v->fit = 1; v->pan_x = v->pan_y = 0; appwin_invalidate(h); }
            return;
        }
        uint32_t vw, vh, dw, dh;
        view_size(v, &vw, &vh);
        disp_dims(v, vw, vh, &dw, &dh);
        if (dw > vw || dh > vh) {
            v->dragging = 1;
            v->drag_last_x = cx;
            v->drag_last_y = cy;
        }
    }
}

static int iv_key(int h, void *ctx, const appkey_t *k)
{
    struct imageview *v = ctx;
    (void)h;
    if (v->menu.open) {
        int r = app_menu_key(&v->menu, k);
        if (r >= 0) do_action(v, r);
        if (r != APP_MENU_NONE) appwin_invalidate(v->h);
        return 1;
    }
    switch (k->code) {
    case AK_LEFT:  step_picture(v, -1); return 1;
    case AK_RIGHT: step_picture(v, 1); return 1;
    case AK_PGUP:  step_picture(v, -1); return 1;
    case AK_PGDN:  step_picture(v, 1); return 1;
    case AK_F5:
        if (v->path[0]) go_to(v, v->path, 1);
        return 1;
    case AK_CHAR:
        switch (k->ch) {
        case ' ': step_picture(v, 1); return 1;
        case '+': case '=': zoom_step(v, 1); return 1;
        case '-': case '_': zoom_step(v, -1); return 1;
        case '0': v->fit = 1; v->pan_x = v->pan_y = 0; appwin_invalidate(v->h); return 1;
        case '1': v->pan_x = v->pan_y = 0; set_zoom_pm(v, 1000); return 1;
        default: return 0;
        }
    default: return 0;
    }
}

static void iv_wheel(int h, void *ctx, int32_t cx, int32_t cy, int32_t notches)
{
    struct imageview *v = ctx;
    (void)h; (void)cx; (void)cy;
    if (!v->have || !notches) return;
    int steps = notches > 0 ? notches : -notches;
    if (steps > 3) steps = 3;
    for (int i = 0; i < steps; i++) zoom_step(v, notches < 0 ? 1 : -1);
}

static void iv_tick(int h, void *ctx)
{
    struct imageview *v = ctx;
    (void)h;
    uint64_t irq;
    spin_lock_irqsave(&v->lock, &irq);
    struct iv_result *res = v->done;
    v->done = NULL;
    spin_unlock_irqrestore(&v->lock, irq);
    if (!res) return;
    if (v->img.pixels) image_free(&v->img);
    memset(&v->img, 0, sizeof v->img);
    reset_scaled(v);
    v->loading = 0;
    if (res->err == 0 && res->img.pixels) {
        v->img = res->img;
        res->img.pixels = NULL;
        v->have = 1;
        build_status(v);
    } else {
        v->have = 0;
        set_status(v, "Impossible d'ouvrir cette image (format non pris en charge ou fichier endommag\xc3\xa9" "e).");
    }
    result_free(res);
    appwin_invalidate(v->h);
}

static void iv_destroyed(int h, void *ctx)
{
    struct imageview *v = ctx;
    (void)h;
    uint64_t irq;
    spin_lock_irqsave(&v->lock, &irq);
    __atomic_store_n(&v->closed, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&v->lock, irq);
    put_ref(v);                                    /* a running load keeps it alive */
}

/* ---- menu bar ---- */
enum { MB_FOLDER = 50, MB_RELOAD };
static const app_menubar_entry_t iv_bar[] = {
    { "Fichier", 'f' }, { "Affichage", 'h' }, { "Image", 'i' }, { "Aide", 'a' },
};

static int iv_menu_items(int h, void *ctx, int menu, app_menu_item_t *it, int max)
{
    struct imageview *v = ctx;
    int n = 0;
    uint8_t have = (uint8_t)(v->have != 0), many = (uint8_t)(v->n_names > 1);
    (void)h;
    if (max < 8) return 0;
    v->menu.open = 0;                       /* its right-click menu, if open */
    switch (menu) {
    case 0:
        it[n++] = (app_menu_item_t){ "Ouvrir le dossier", MB_FOLDER, (uint8_t)(v->path[0] != 0), 0,
                                     APP_ICON(ICON_FOLDER_OPEN), NULL };
        it[n++] = (app_menu_item_t){ "D\xc3\xa9" "finir en fond d'" "\xc3\xa9" "cran", ACT_WALLPAPER, have, 0,
                                     APP_ICON(ICON_GRID), NULL };
        it[n++] = (app_menu_item_t){ "Fermer", APP_CMD_CLOSE, 1, 1, APP_ICON(ICON_CLOSE), "Alt+F4" };
        break;
    case 1:
        it[n++] = (app_menu_item_t){ "Zoom avant", ACT_ZOOM_IN, have, 0, APP_ICON(ICON_ZOOM_IN), "+" };
        it[n++] = (app_menu_item_t){ "Zoom arri\xc3\xa8re", ACT_ZOOM_OUT, have, 0, APP_ICON(ICON_ZOOM_OUT), "-" };
        it[n++] = (app_menu_item_t){ "Ajuster \xc3\xa0 la fen\xc3\xaatre", ACT_FIT, have,
                                     1, APP_ICON(ICON_FULLSCREEN), "0" };
        it[n++] = (app_menu_item_t){ "Taille r\xc3\xa9" "elle", ACT_REAL, have, 0, 0, "1" };
        it[n++] = (app_menu_item_t){ "Actualiser", MB_RELOAD, (uint8_t)(v->path[0] != 0),
                                     1, APP_ICON(ICON_REFRESH), "F5" };
        break;
    case 2:
        it[n++] = (app_menu_item_t){ "Image pr\xc3\xa9" "c\xc3\xa9" "dente", ACT_PREV, many, 0, APP_ICON(ICON_BACK),
                                     "Gauche" };
        it[n++] = (app_menu_item_t){ "Image suivante", ACT_NEXT, many, 0, APP_ICON(ICON_FORWARD), "Droite" };
        break;
    default:
        it[n++] = (app_menu_item_t){ "\xc3\x80 propos de FarfaOS 64", APP_CMD_ABOUT, 1, 0, APP_ICON(ICON_INFO), NULL };
        break;
    }
    return n;
}

static void iv_menu_cmd(int h, void *ctx, int id)
{
    struct imageview *v = ctx;
    if (id == MB_FOLDER) {
        char dir[FO_PATH_MAX];
        fo_parent(v->path, dir);
        explorer_open(dir);
    } else if (id == MB_RELOAD) {
        if (v->path[0]) go_to(v, v->path, 1);
    } else {
        do_action(v, id);
    }
    appwin_invalidate(h);
}

static const appwin_ops_t iv_ops = {
    .paint = iv_paint, .mouse = iv_mouse, .key = iv_key, .wheel = iv_wheel,
    .tick = iv_tick, .destroyed = iv_destroyed,
    .menu_items = iv_menu_items, .menu_cmd = iv_menu_cmd,
};

void imageview_open(const char *path)
{
    struct imageview *v = kmalloc_zeroed(sizeof *v);
    if (!v) return;
    static int cascade;
    int32_t off = (cascade++ % 6) * 28;
    int h = wm_create_window("Visionneuse d'images", 240 + off, 90 + off, 1040, 720, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(v); return; }
    v->h = h;
    v->refs = 1;
    v->lock = (spinlock_t)SPINLOCK_INIT;
    v->fit = 1;
    v->zoom_pm = 1000;
    v->hover_btn = -1;
    if (appwin_attach(h, &iv_ops, v)) { wm_destroy_window(h); kfree(v); return; }
    appwin_set_kind(h, APPK_IMAGEVIEW);
    appwin_set_menubar(h, iv_bar, 4);
    if (path && path[0]) {
        app_recent_add(path);
        go_to(v, path, 1);
    } else {
        set_status(v, "Aucune image ouverte.");
    }
    wm_raise_window(h);
    wm_focus_window(h);
    klog(LOG_INFO, "imageview", "opened '%s'", (const char *)(path && path[0] ? path : "(none)"));
}

/* imageview.exe [image] */
int farfa_app_main(int argc, char **argv)
{
    imageview_open(argc > 1 && argv[1][0] ? argv[1] : NULL);
    return 0;
}
