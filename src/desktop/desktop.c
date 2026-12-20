/* ============================================================================
 * desktop.c -- Desktop shell (wallpaper, taskbar, start menu)
 *
 * - Loads JPEG/PNG wallpaper from C:\ via image_load() + image_scale()
 * - Reads wallpaper path and fit mode from Registry (HKLM\SYSTEM\Theme)
 * - Draws a taskbar at the bottom with start button, window list, clock
 * - Draws a start menu popup with app launcher items
 * ============================================================================ */

#include "desktop/desktop.h"
#include "desktop/appwin.h"
#include "desktop/shell.h"
#include "desktop/farfa_settings.h"
#include "desktop/fileops.h"

static uint8_t s_prev_left;   /* left button at the last sample (desktop icons) */
#include "ui_access.h"
#include "gfx.h"
#include "kernel/drivers/framebuffer.h"
#include "desktop/font.h"       /* bitmap font -- kept for early boot fallback */
#include "font_mgr.h"            /* TrueType fonts -- primary rendering */
#include "kernel/fs/vfs.h"
#include "kernel/timer.h"
#include "kernel/drivers/rtc.h"
#include "kernel/time/wall_clock.h"
#include "kernel/time/timezone.h"
#include "desktop/wm.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"
#include "kernel/sched/task.h"
#include "kernel/acpi.h"
#include "desktop/terminal.h"
#include "kernel/image.h"        /* runtime JPEG/PNG decoding + scaling */
#include "registry.h"           /* Registry for wallpaper settings */
#include "icon_store.h"          /* Color icon rendering from IRES */
#include "desktop/theme.h"
#include <kernel/os_logo.h>      /* Pre-built OS logo arrays (all sizes, no scaling needed) */
#include <kernel/main/shell_loader.h>  /* shell_loader_func -- cmd.exe Terminal launcher */

/* ---- Wallpaper (decoded + scaled) ---- */
static image_t   wallpaper_img;       /* Scaled wallpaper (PMM or kmalloc) */
static uint8_t   wallpaper_loaded;    /* 1 if wallpaper was loaded successfully */

/* The taskbar and the Start menu are in shell.c (FarfaOS 64). */

/* ---- Forward declarations ---- */
static void load_wallpaper(void);


/* ---- Initialization ---- */

void desktop_init(void)
{
    theme_init();
    farfa_settings_apply();             /* FarfaOS: accent colour, keyboard layout */
    /* Load wallpaper from Registry path (JPEG/PNG, runtime decoded). First, because decoding
     * borrows one run of about 15 MB: a small machine may have only one that long, and the
     * tree's pool below is kept for good. */
    load_wallpaper();
    ui_access_init();
    if (ui_access_ready())
        ui_access_rebuild_tree();
}

/* ---- Simple string comparison ---- */
static int str_eq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

/* ---- Wallpaper loading (JPEG/PNG via image_load + image_scale) ---- */

static void load_wallpaper(void)
{
    HKEY hTheme = (HKEY)0;
    char wp_path[128];
    char wp_mode_str[16];
    image_fit_t fit_mode = IMAGE_FIT_STRETCH;
    image_t decoded;
    uint32_t screen_w = fb_get_width();
    uint32_t screen_h = fb_get_height();

    image_free(&wallpaper_img);
    wallpaper_loaded = 0;

    /* Read wallpaper path from Registry (fall back to default) */
    {
        long rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Theme",
                               0, KEY_READ, &hTheme);
        if (rc == ERROR_SUCCESS &&
            RegGetString(hTheme, "Wallpaper", wp_path, sizeof(wp_path))
            == ERROR_SUCCESS) {
            /* Got path from Registry */
        } else {
            /* Default path */
            const char *def = "C:\\Impossible\\Web\\Wallpaper\\default.jpg";
            uint32_t i;
            for (i = 0; def[i] && i < sizeof(wp_path) - 1; i++)
                wp_path[i] = def[i];
            wp_path[i] = '\0';
        }
    }

    /* Read fit mode from Registry */
    if (hTheme &&
        RegGetString(hTheme, "WallpaperMode", wp_mode_str,
                     sizeof(wp_mode_str)) == ERROR_SUCCESS) {
        if (str_eq(wp_mode_str, "fill"))        fit_mode = IMAGE_FIT_FILL;
        else if (str_eq(wp_mode_str, "fit"))    fit_mode = IMAGE_FIT_FIT;
        else if (str_eq(wp_mode_str, "center")) fit_mode = IMAGE_FIT_CENTER;
        else if (str_eq(wp_mode_str, "tile"))   fit_mode = IMAGE_FIT_TILE;
        else                                    fit_mode = IMAGE_FIT_STRETCH;
    }
    if (hTheme) RegCloseKey(hTheme);

    /* No display surface (no GOP framebuffer, or fb_init() refused it): there
     * is nothing to scale to, so do not decode a multi-MiB image only to fail
     * scaling it to 0x0. The boot is already reported degraded via SUBSYS_FB
     * (resilient-boot roadmap); this is the expected consequence, not an error. */
    if (screen_w == 0 || screen_h == 0) {
        klog(LOG_INFO, "DESKTOP", "wallpaper: no display surface -- not loaded");
        return;
    }

    /* Decode the image file (JPEG, PNG, BMP, GIF, TGA) */
    if (image_load(&decoded, wp_path) < 0) {
        klog(LOG_ERROR, "DESKTOP", "wallpaper: failed to decode '%s'", wp_path);
        return;
    }

    /* Scale to screen resolution if needed */
    if (decoded.width == screen_w && decoded.height == screen_h &&
        fit_mode == IMAGE_FIT_STRETCH) {
        /* Already exact match -- use decoded image directly */
        wallpaper_img = decoded;
    } else {
        if (image_scale(&wallpaper_img, &decoded,
                        screen_w, screen_h, fit_mode) < 0) {
            klog(LOG_ERROR, "DESKTOP", "wallpaper: scale failed");
            image_free(&decoded);
            return;
        }
        image_free(&decoded);  /* Free the unscaled original */
    }

    wallpaper_loaded = 1;
    klog(LOG_INFO, "DESKTOP", "wallpaper loaded (%ux%u, %u bytes)",
           (uint64_t)wallpaper_img.width, (uint64_t)wallpaper_img.height,
           (uint64_t)wallpaper_img.alloc_size);
}

/* ---- FarfaOS: changing the wallpaper while the desktop runs ----
 * The new image is decoded and scaled on a worker thread (a 1920x1080 JPEG
 * takes a while), then swapped in by the compositor thread, which is the one
 * that draws it. */
static image_t s_wp_pending;
static volatile int s_wp_ready;
static volatile int s_wp_busy;

struct wp_req { char path[160]; image_fit_t fit; };

static void wp_worker(void *arg)
{
    struct wp_req *rq = arg;
    image_t decoded, scaled;
    uint32_t sw = fb_get_width(), sh = fb_get_height();
    int ok = 0;
    if (sw && sh && image_load(&decoded, rq->path) == 0) {
        if (image_scale(&scaled, &decoded, sw, sh, rq->fit) == 0) ok = 1;
        image_free(&decoded);
    }
    if (ok) {
        s_wp_pending = scaled;
        __atomic_store_n(&s_wp_ready, 1, __ATOMIC_RELEASE);
    } else {
        klog(LOG_WARN, "DESKTOP", "wallpaper: cannot load '%s'", rq->path);
    }
    kfree(rq);
    __atomic_store_n(&s_wp_busy, 0, __ATOMIC_RELEASE);
}

static image_fit_t fit_from(const char *m)
{
    if (str_eq(m, "fill")) return IMAGE_FIT_FILL;
    if (str_eq(m, "fit")) return IMAGE_FIT_FIT;
    if (str_eq(m, "center")) return IMAGE_FIT_CENTER;
    if (str_eq(m, "tile")) return IMAGE_FIT_TILE;
    return IMAGE_FIT_STRETCH;
}

int desktop_set_wallpaper(const char *path, const char *mode)
{
    if (__atomic_exchange_n(&s_wp_busy, 1, __ATOMIC_ACQ_REL)) return -1;   /* one at a time */
    struct wp_req *rq = kmalloc(sizeof *rq);
    if (!rq) { s_wp_busy = 0; return -1; }
    uint32_t i;
    for (i = 0; path[i] && i < sizeof rq->path - 1; i++) rq->path[i] = path[i];
    rq->path[i] = 0;
    rq->fit = fit_from(mode);
    HKEY k;
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Theme", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL)
        == ERROR_SUCCESS) {
        RegSetString(k, "Wallpaper", rq->path);
        RegSetString(k, "WallpaperMode", mode);
        RegCloseKey(k);
    }
    farfa_set_str("Wallpaper", rq->path);           /* kept for the next start */
    farfa_set_str("WallpaperMode", mode);
    if (kthread_create(wp_worker, rq, 65536u) < 0) { kfree(rq); s_wp_busy = 0; return -1; }
    return 0;
}

int desktop_wallpaper_busy(void) { return s_wp_busy || s_wp_ready; }

void desktop_get_wallpaper(char *path, uint32_t cap, char *mode, uint32_t mcap)
{
    HKEY k = (HKEY)0;
    path[0] = 0;
    if (mode) { mode[0] = 0; }
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Theme", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegGetString(k, "Wallpaper", path, cap) != ERROR_SUCCESS) path[0] = 0;
        if (mode && RegGetString(k, "WallpaperMode", mode, mcap) != ERROR_SUCCESS) mode[0] = 0;
        RegCloseKey(k);
    }
    if (!path[0]) {
        const char *def = "C:\\Impossible\\Web\\Wallpaper\\default.jpg";
        uint32_t i;
        for (i = 0; def[i] && i + 1 < cap; i++) path[i] = def[i];
        path[i] = 0;
    }
        if (mode && !mode[0] && mcap > 7) {
            const char *f = "stretch";
            uint32_t i;
            for (i = 0; f[i]; i++) mode[i] = f[i];
            mode[i] = 0;
        }
}

void desktop_wallpaper_commit(void)
{
    if (!__atomic_load_n(&s_wp_ready, __ATOMIC_ACQUIRE)) return;
    image_free(&wallpaper_img);
    wallpaper_img = s_wp_pending;
    wallpaper_loaded = 1;
    __atomic_store_n(&s_wp_ready, 0, __ATOMIC_RELEASE);
    wm_acrylic_invalidate_all();
    wm_mark_dirty();
}

/* ---- Drawing functions ---- */

void desktop_draw_wallpaper(void)
{
    if (wallpaper_loaded && wallpaper_img.pixels) {
        fb_blit(0, 0, wallpaper_img.pixels,
                wallpaper_img.width, wallpaper_img.height,
                wallpaper_img.width);
    } else {
        /* Fallback: gradient background */
        uint32_t y;
        uint32_t w = fb_get_width();
        uint32_t h = fb_get_height();
        for (y = 0; y < h; y++) {
            /* Dark blue to dark purple gradient */
            uint32_t r = 0x10 + (y * 0x10) / h;
            uint32_t g = 0x10 + (y * 0x08) / h;
            uint32_t b = 0x20 + (y * 0x20) / h;
            uint32_t color = (r << 16) | (g << 8) | b;
            fb_fill_rect(0, y, w, 1, color);
        }
    }
}

void desktop_draw_wallpaper_rect(int32_t rx, int32_t ry, uint32_t rw, uint32_t rh)
{
    uint32_t sw = fb_get_width();
    uint32_t sh = fb_get_height();

    /* Clamp to screen */
    if (rx < 0) { rw = (uint32_t)((int32_t)rw + rx); rx = 0; }
    if (ry < 0) { rh = (uint32_t)((int32_t)rh + ry); ry = 0; }
    if ((uint32_t)rx + rw > sw) rw = sw - (uint32_t)rx;
    if ((uint32_t)ry + rh > sh) rh = sh - (uint32_t)ry;
    if (rw == 0 || rh == 0) return;

    if (wallpaper_loaded && wallpaper_img.pixels) {
        /* Blit only the rectangular sub-region from the wallpaper */
        uint32_t row;
        for (row = 0; row < rh; row++) {
            const uint32_t *src_row = wallpaper_img.pixels +
                ((uint32_t)ry + row) * wallpaper_img.width + (uint32_t)rx;
            fb_blit((uint32_t)rx, (uint32_t)ry + row,
                    src_row, rw, 1, rw);
        }
    } else {
        /* Fallback: gradient fill for the dirty region */
        uint32_t y;
        for (y = (uint32_t)ry; y < (uint32_t)ry + rh; y++) {
            uint32_t r = 0x10 + (y * 0x10) / sh;
            uint32_t g = 0x10 + (y * 0x08) / sh;
            uint32_t b = 0x20 + (y * 0x20) / sh;
            uint32_t color = (r << 16) | (g << 8) | b;
            fb_fill_rect((uint32_t)rx, y, rw, 1, color);
        }
    }
}

/* ---- Desktop icon rendering ---- */

void desktop_copy_wallpaper_rect(uint32_t *dst, int32_t rx, int32_t ry,
                                  uint32_t rw, uint32_t rh)
{
    uint32_t sw = fb_get_width();
    uint32_t sh = fb_get_height();
    uint32_t row, col;

    if (!dst || rw == 0 || rh == 0) return;

    for (row = 0; row < rh; row++) {
        int32_t sy = ry + (int32_t)row;
        for (col = 0; col < rw; col++) {
            int32_t sx = rx + (int32_t)col;
            uint32_t px;

            if (wallpaper_loaded && wallpaper_img.pixels &&
                sx >= 0 && (uint32_t)sx < sw &&
                sy >= 0 && (uint32_t)sy < sh) {
                px = wallpaper_img.pixels[(uint32_t)sy * wallpaper_img.width + (uint32_t)sx];
            } else {
                /* Fallback gradient */
                uint32_t r = 0x10 + ((uint32_t)sy * 0x10) / sh;
                uint32_t g = 0x10 + ((uint32_t)sy * 0x08) / sh;
                uint32_t b = 0x20 + ((uint32_t)sy * 0x20) / sh;
                px = 0xFF000000 | (r << 16) | (g << 8) | b;
            }
            dst[row * rw + col] = px;
        }
    }
}

/* ---- Desktop icon rendering ---- */

int desktop_get_wallpaper_surface(gfx_surface_t *out)
{
    if (!wallpaper_loaded || !wallpaper_img.pixels || !out)
        return -1;
    gfx_surface_init(out, wallpaper_img.pixels,
                     wallpaper_img.width, wallpaper_img.height,
                     wallpaper_img.width);
    return 0;
}

/* ---- Desktop icon rendering ---- */

/* Desktop icon layout: column on right side, 48px icons with labels */
#define DESKTOP_ICON_SIZE   48
#define DESKTOP_ICON_PAD    16   /* Padding between icon grid cells */
#define DESKTOP_ICON_MARGIN 20   /* Margin from screen edge */
#define DESKTOP_LABEL_GAP    4   /* Gap between icon and label */

typedef struct {
    system_icon_t id;
    const char   *label;
} desktop_icon_item_t;

static const desktop_icon_item_t desktop_icon_items[] = {
    { ICON_DESKTOP_COMPUTER,  "Ce PC"        },
    { ICON_RECYCLE_BIN_EMPTY, "Corbeille"    },
    { ICON_CONTROL_PANEL,     "Param\xc3\xa8tres" },
};
#define DESKTOP_ICON_COUNT (sizeof(desktop_icon_items) / sizeof(desktop_icon_items[0]))

void desktop_draw_icons(void)
{
    uint32_t sh = fb_get_height();
    uint32_t sw = fb_get_width();
    uint32_t cell_h = DESKTOP_ICON_SIZE + DESKTOP_LABEL_GAP + 16 + DESKTOP_ICON_PAD;
    int32_t  start_x = (int32_t)(sw - DESKTOP_ICON_SIZE - DESKTOP_ICON_MARGIN);
    int32_t  start_y = (int32_t)DESKTOP_ICON_MARGIN;
    uint32_t i;

    gfx_surface_t scr;
    gfx_surface_init(&scr, fb_get_backbuffer(),
                     sw, sh, fb_get_stride());

    for (i = 0; i < DESKTOP_ICON_COUNT; i++) {
        int32_t ix = start_x;
        int32_t iy = start_y + (int32_t)(i * cell_h);

        /* Get the color icon bitmap from IRES */
        system_icon_t dicon = desktop_icon_items[i].id;
        if (dicon == ICON_RECYCLE_BIN_EMPTY && fo_recycle_full_cached()) dicon = ICON_RECYCLE_BIN_FULL;
        icon_bitmap_t *bmp = icon_get_colored(dicon,
                                               DESKTOP_ICON_SIZE, 0xFFFFFFFF);
        if (bmp && bmp->pixels) {
            /* Alpha-blend icon onto screen back buffer */
            int32_t py, px;
            for (py = 0; py < (int32_t)bmp->height && (iy + py) < (int32_t)sh; py++) {
                for (px = 0; px < (int32_t)bmp->width && (ix + px) < (int32_t)sw; px++) {
                    uint32_t src_px = bmp->pixels[py * bmp->width + px];
                    uint8_t  alpha  = (uint8_t)(src_px >> 24);
                    if (alpha == 0) continue;

                    if (alpha == 255) {
                        fb_put_pixel((uint32_t)(ix + px), (uint32_t)(iy + py),
                                     src_px & 0x00FFFFFF);
                    } else {
                        /* Simple alpha blend */
                        uint32_t dst_px = fb_read_pixel((uint32_t)(ix + px),
                                                       (uint32_t)(iy + py));
                        uint32_t sr = (src_px >> 16) & 0xFF;
                        uint32_t sg = (src_px >>  8) & 0xFF;
                        uint32_t sb = (src_px >>  0) & 0xFF;
                        uint32_t dr = (dst_px >> 16) & 0xFF;
                        uint32_t dg = (dst_px >>  8) & 0xFF;
                        uint32_t db = (dst_px >>  0) & 0xFF;
                        uint32_t a  = alpha;
                        uint32_t ia = 255 - a;
                        uint32_t rr = (sr * a + dr * ia) / 255;
                        uint32_t rg = (sg * a + dg * ia) / 255;
                        uint32_t rb = (sb * a + db * ia) / 255;
                        fb_put_pixel((uint32_t)(ix + px), (uint32_t)(iy + py),
                                     (rr << 16) | (rg << 8) | rb);
                    }
                }
            }
        }

        /* Draw label text centered below icon */
        {
            ttf_font_t *tf = ttf_get(0, 14);
            if (tf) {
                int tw = ttf_measure_width(tf, desktop_icon_items[i].label);
                int32_t tx = ix + (int32_t)DESKTOP_ICON_SIZE / 2 - tw / 2;
                int32_t ty = iy + (int32_t)DESKTOP_ICON_SIZE + DESKTOP_LABEL_GAP;

                /* Draw shadow for readability on wallpaper */
                ttf_draw_string(&scr, tf, tx + 1, ty + 1,
                                desktop_icon_items[i].label, 0x00000000);
                /* Draw white text */
                ttf_draw_string(&scr, tf, tx, ty,
                                desktop_icon_items[i].label, 0x00FFFFFF);
            }
        }
    }
}

/* Composed on the back buffer after windows, before overlay contents.
 * The cached result excludes text, icons, border and interaction states. */
static gfx_cached_layer_t glass[GLASS_COUNT];
static desktop_rect_t visible[GLASS_COUNT], damaged[GLASS_COUNT];

static void damage_glass(desktop_glass_t kind, desktop_rect_t rect)
{
    if (!rect.w || !rect.h) return;
    desktop_rect_t *d = &damaged[kind];
    if (!d->w) {
        *d = rect;
        return;
    }
    uint32_t right = d->x + d->w, bottom = d->y + d->h;
    if (rect.x < d->x) d->x = rect.x;
    if (rect.y < d->y) d->y = rect.y;
    if (rect.x + rect.w > right) right = rect.x + rect.w;
    if (rect.y + rect.h > bottom) bottom = rect.y + rect.h;
    d->w = right - d->x;
    d->h = bottom - d->y;
}

int desktop_take_layer_damage(desktop_glass_t kind, int foreground_changed, desktop_rect_t *out)
{
    if (!out || (unsigned)kind >= GLASS_COUNT) return 0;
    /* Text can change even when the backdrop is an exact cache hit. */
    if (foreground_changed) damage_glass(kind, visible[kind]);
    if (!damaged[kind].w) return 0;
    *out = damaged[kind];
    damaged[kind] = (desktop_rect_t){0};
    return 1;
}

void desktop_release_glass(desktop_glass_t kind)
{
    if ((unsigned)kind >= GLASS_COUNT) return;
    damage_glass(kind, visible[kind]);
    visible[kind] = (desktop_rect_t){0};
    gfx_cache_destroy(&glass[kind]);
}

int desktop_draw_glass(gfx_surface_t *dst, desktop_glass_t kind,
                       int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    static const struct {
        gfx_color_t tint;
        uint8_t opacity, blur, noise;
    } material[GLASS_COUNT] = {
#define GLASS_ROW(name) [GLASS_##name] = {THEME_MAT_DARK_##name##_TINT, THEME_MAT_DARK_##name##_TINT_OPACITY, \
                                          THEME_MAT_DARK_##name##_BLUR, THEME_MAT_DARK_##name##_NOISE}
        GLASS_ROW(TASKBAR), GLASS_ROW(START), GLASS_ROW(FLYOUT), GLASS_ROW(MENU)
#undef GLASS_ROW
    };
    if ((unsigned)kind >= GLASS_COUNT) return -1;
    if (!dst || !dst->pixels) return -1;
    int64_t left = x < 0 ? 0 : x, top = y < 0 ? 0 : y;
    int64_t right = (int64_t)x + w, bottom = (int64_t)y + h;
    if (right > dst->width) right = dst->width;
    if (bottom > dst->height) bottom = dst->height;
    if (left >= right || top >= bottom) {
        desktop_release_glass(kind);
        return -1;
    }
    desktop_rect_t rect = {left, top, right - left, bottom - top};
    int rc = gfx_cached_acrylic(&glass[kind], dst, x, y, w, h, material[kind].tint,
                                material[kind].opacity, material[kind].blur, material[kind].noise);
    desktop_rect_t prev = visible[kind];
    if (rc < 0 || prev.x != rect.x || prev.y != rect.y || prev.w != rect.w || prev.h != rect.h) {
        damage_glass(kind, prev);
        damage_glass(kind, rect);
        visible[kind] = rect;
    } else if (!rc) {
        const gfx_cached_layer_t *layer = &glass[kind];
        damage_glass(kind, (desktop_rect_t){rect.x + layer->dirty_x, rect.y + layer->dirty_y,
                                             layer->dirty_w, layer->dirty_h});
    }
    return rc;
}

/* ---- Click handling ---- */

int desktop_handle_click(int32_t mx, int32_t my, uint8_t buttons)
{
    uint32_t sh = fb_get_height();
    uint32_t ty = sh - TASKBAR_HEIGHT;
    int was_open = shell_menu_open();
    uint8_t left_pressed = (buttons & 0x01) && !s_prev_left;
    s_prev_left = buttons & 0x01;

    /* Taskbar and Start menu (shell.c) */
    if (shell_handle_click(mx, my, buttons))
        return 1;
    if (!left_pressed || was_open)
        return 0;

    /* Desktop icons: a double-click opens (FarfaOS). Only where no window
     * covers the desktop. */
    if (my < (int32_t)ty && wm_window_at(mx, my) < 0) {
        uint32_t sw = fb_get_width();
        uint32_t cell_h = DESKTOP_ICON_SIZE + DESKTOP_LABEL_GAP + 16 + DESKTOP_ICON_PAD;
        int32_t ix = (int32_t)(sw - DESKTOP_ICON_SIZE - DESKTOP_ICON_MARGIN) - 16;
        static uint64_t s_last_icon_ms;
        static int s_last_icon = -1;
        if (mx >= ix && mx < ix + (int32_t)DESKTOP_ICON_SIZE + 32 && my >= (int32_t)DESKTOP_ICON_MARGIN) {
            int32_t idx = (my - (int32_t)DESKTOP_ICON_MARGIN) / (int32_t)cell_h;
            if (idx >= 0 && idx < (int32_t)DESKTOP_ICON_COUNT) {
                uint64_t now = app_now_ms();
                if (idx == s_last_icon && now - s_last_icon_ms < 450) {
                    s_last_icon = -1;
                    if (idx == 0) explorer_open(NULL);
                    else if (idx == 1) explorer_open("C:\\Recycle");
                    else if (idx == 2) settings_open(-1);
                } else {
                    s_last_icon = idx;
                    s_last_icon_ms = now;
                }
                return 1;
            }
        }
    }

    return 0;
}

int desktop_in_taskbar(int32_t my)
{
    return my >= (int32_t)(fb_get_height() - TASKBAR_HEIGHT);
}

uint32_t desktop_get_usable_height(void)
{
    return fb_get_height() - TASKBAR_HEIGHT;
}

/* ============================================================================
 * Cursor context -- determine cursor shape for desktop elements
 * ============================================================================ */

#include "cursor.h"

cursor_shape_t desktop_get_cursor_context(int32_t mx, int32_t my)
{
    cursor_shape_t shape;
    if (shell_cursor(mx, my, &shape))
        return shape;
    return CURSOR_ARROW;
}
