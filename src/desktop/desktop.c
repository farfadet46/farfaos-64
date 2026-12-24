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
#include "kernel/audio.h"
#include "desktop/fileops.h"

static uint8_t s_prev_left;   /* left button at the last sample (desktop icons) */
#include "ui_access.h"
#include "gfx.h"
#include "kernel/drivers/framebuffer.h"
#include "desktop/font.h"       /* bitmap font -- kept for early boot fallback */
#include "font_mgr.h"            /* TrueType fonts -- primary rendering */
#include "kernel/fs/vfs.h"
#include "kernel/fs/partition.h"   /* partition_live_root: the live ISO's installer */
#include "desktop/lua_host.h"
#include "desktop/remote_app.h"
#include "desktop/farfa_abi.h"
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
    audio_start();                      /* FarfaOS: the sound card, in a thread of its own */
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
            const char *def = "C:\\FarfaOS\\Web\\Wallpaper\\default.jpg";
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
    if (kthread_create_detached(wp_worker, rq, 65536u) < 0) { kfree(rq); s_wp_busy = 0; return -1; }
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
        const char *def = "C:\\FarfaOS\\Web\\Wallpaper\\default.jpg";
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

/* The desktop shows three shortcuts (Ce PC, Corbeille, Paramètres) plus
 * every file and folder of the Bureau directory, so a file created there in
 * the Explorer shows up here without a reboot. Items sit in a right-hand
 * column grid by default; dragging one moves it, and the position is kept
 * in HKLM\SOFTWARE\FarfaOS\Desktop (flushed to disk at once). */
/* The folder on disk keeps its Windows name ("Desktop"); the Explorer shows
 * it as "Bureau". Desktop icons must read the same folder, or a file saved in
 * the Explorer's Bureau never shows up here. */
#define DESKTOP_DIR         "C:\\Users\\Default\\Desktop"
/* Earlier FarfaOS builds read (and created) this folder instead: its content
 * is moved to DESKTOP_DIR once, then the empty folder goes. */
#define DESKTOP_OLD_DIR     "C:\\Users\\Default\\Bureau"
#define DESKTOP_POS_SUBKEY  "SOFTWARE\\FarfaOS\\Desktop"
#define DESKTOP_MAX_ITEMS   256
#define DESKTOP_CELL_W      92
#define DESKTOP_CELL_H      (DESKTOP_ICON_SIZE + DESKTOP_LABEL_GAP + 16 + DESKTOP_ICON_PAD)
#define DESKTOP_REFRESH_MS  2000

typedef enum {
    DK_PC = 0,
    DK_RECYCLE,
    DK_SETTINGS,
    DK_INSTALL,          /* the live ISO's installer (only there) */
    DK_FILE
} dk_kind_t;

/* On the live ISO only (C: in RAM): scripts/make-iso.sh puts the installer
 * there; the system disk it installs does not have it. */
#define DESKTOP_INSTALLER   "C:\\FarfaOS\\Live\\installeur.fapp"

typedef struct {
    dk_kind_t     kind;
    system_icon_t icon;
    char          name[64];       /* file name (DK_FILE only; "" for shortcuts) */
    char          label[64];
    int32_t       x, y;           /* icon top-left */
    uint8_t       has_pos;        /* 1 once the user dragged it somewhere */
    uint8_t       is_dir;
} desktop_item_t;

static desktop_item_t s_items[DESKTOP_MAX_ITEMS];
static desktop_item_t s_prev[DESKTOP_MAX_ITEMS];
static uint32_t       s_nitems;
static uint32_t       s_nprev;
static uint64_t       s_last_list_ms;
static int            s_listed;

/* Press/drag state for the icon under the left button (see the click
 * handler below); the compositor keeps every held sample coming here. */
static int     s_drag_idx = -1;
static int     s_dragging;
static int32_t s_press_x, s_press_y, s_cur_x, s_cur_y;
static uint64_t s_last_icon_ms;
static int     s_last_icon = -1;

static void dk_copy(char *dst, uint32_t cap, const char *src)
{
    uint32_t i = 0;
    if (!cap) return;
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static void desktop_clamp_pos(int32_t *x, int32_t *y)
{
    uint32_t sw = fb_get_width(), sh = fb_get_height();
    int32_t max_x = (int32_t)sw - DESKTOP_ICON_SIZE - 4;
    int32_t max_y = (int32_t)(sh > TASKBAR_HEIGHT ? sh - TASKBAR_HEIGHT : 0)
                    - (int32_t)DESKTOP_CELL_H - 4;
    if (max_x < 4) max_x = 4;
    if (max_y < 4) max_y = 4;
    if (*x < 4) *x = 4;
    if (*x > max_x) *x = max_x;
    if (*y < 4) *y = 4;
    if (*y > max_y) *y = max_y;
}

/* Default slot for the i-th item: the historic right-hand column, spilling
 * into a new column to its left once the first one is full. */
static void desktop_slot_pos(uint32_t i, int32_t *x, int32_t *y)
{
    uint32_t sh = fb_get_height();
    uint32_t usable = sh > TASKBAR_HEIGHT ? sh - TASKBAR_HEIGHT : 0;
    uint32_t rows = usable / DESKTOP_CELL_H;
    uint32_t col, row;
    if (!rows) rows = 1;
    col = i / rows;
    row = i % rows;
    *x = (int32_t)fb_get_width() - DESKTOP_ICON_SIZE
         - (int32_t)DESKTOP_ICON_MARGIN - (int32_t)(col * DESKTOP_CELL_W);
    *y = (int32_t)DESKTOP_ICON_MARGIN + (int32_t)(row * DESKTOP_CELL_H);
    desktop_clamp_pos(x, y);
}

static void desktop_pos_value_name(const desktop_item_t *it, char *out, uint32_t cap)
{
    const char *src;
    uint32_t n = 0, i;
    if (it->kind == DK_FILE) {
        const char *pre = "Pos:";
        for (i = 0; pre[i] && n < cap - 1; i++) out[n++] = pre[i];
        src = it->name;
    } else if (it->kind == DK_PC) {
        src = "PosPC";
    } else if (it->kind == DK_RECYCLE) {
        src = "PosCorbeille";
    } else if (it->kind == DK_INSTALL) {
        src = "PosInstalleur";
    } else {
        src = "PosParametres";
    }
    for (i = 0; src[i] && n < cap - 1; i++) out[n++] = src[i];
    out[n] = 0;
}

static void desktop_save_pos(const desktop_item_t *it)
{
    char vn[80];
    HKEY k;
    desktop_pos_value_name(it, vn, sizeof vn);
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, DESKTOP_POS_SUBKEY, 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &k, NULL) != ERROR_SUCCESS)
        return;
    (void)RegSetDword(k, vn, ((uint32_t)(it->y & 0xFFFF) << 16)
                             | (uint32_t)(it->x & 0xFFFF));
    RegCloseKey(k);
    (void)registry_flush_checked();   /* survive a hard power-off */
}

/* Re-apply the registry positions over the current item list. */
static void desktop_apply_saved_pos(void)
{
    HKEY k;
    uint32_t i;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, DESKTOP_POS_SUBKEY, 0, KEY_READ, &k)
        != ERROR_SUCCESS)
        return;
    for (i = 0; i < s_nitems; i++) {
        char vn[80];
        uint32_t v;
        desktop_pos_value_name(&s_items[i], vn, sizeof vn);
        if (RegGetDword(k, vn, &v) == ERROR_SUCCESS) {
            s_items[i].x = (int32_t)(v & 0xFFFF);
            s_items[i].y = (int32_t)((v >> 16) & 0xFFFF);
            s_items[i].has_pos = 1;
            desktop_clamp_pos(&s_items[i].x, &s_items[i].y);
        }
    }
    RegCloseKey(k);
}

/* Move what an earlier build left in C:\Users\Default\Bureau into the real
 * Desktop folder (a taken name gets " (2)"), then remove the old folder if
 * it is empty. Runs once per boot. */
static void desktop_migrate_old_dir(void)
{
    static int done;
    struct vfs_node *d;
    struct vfs_dirent *de;
    char (*names)[VFS_MAX_NAME] = NULL;
    uint32_t n = 0, i;
    if (done) return;
    done = 1;
    if (!fo_exists(DESKTOP_OLD_DIR)) return;
    d = vfs_open_listed(DESKTOP_OLD_DIR);
    if (!d) return;
    de = kmalloc(sizeof *de);
    names = kmalloc(64 * VFS_MAX_NAME);
    if (de && names)
        for (i = 0; i < 100000 && n < 64 && vfs_readdir_entry(d, i, de) == VFS_DIR_ENTRY; i++)
            if (!str_eq(de->name, ".") && !str_eq(de->name, "..") && !de->no_file)
                dk_copy(names[n++], VFS_MAX_NAME, de->name);
    vfs_close(d);
    kfree(de);
    for (i = 0; names && i < n; i++) {
        char src[FO_PATH_MAX];
        if (fo_join(DESKTOP_OLD_DIR, names[i], src) == 0 &&
            fo_move_into(src, DESKTOP_DIR, NULL) != 0)
            klog(LOG_WARN, "DESKTOP", "could not move '%s' to the Desktop folder", src);
    }
    kfree(names);
    if (n < 64) (void)vfs_unlink(DESKTOP_OLD_DIR);      /* only goes if empty */
    klog(LOG_INFO, "DESKTOP", "moved %u item(s) from the old Bureau folder", (uint64_t)n);
}

static void desktop_push(dk_kind_t kind, system_icon_t icon, const char *label,
                         const char *name, uint8_t is_dir)
{
    desktop_item_t *it;
    uint32_t i;
    if (s_nitems >= DESKTOP_MAX_ITEMS) return;
    it = &s_items[s_nitems];
    it->kind = kind;
    it->icon = icon;
    it->is_dir = is_dir;
    it->has_pos = 0;
    dk_copy(it->label, sizeof it->label, label);
    dk_copy(it->name, sizeof it->name, name ? name : "");
    /* A dragged position survives the refresh that recreated this item. */
    for (i = 0; i < s_nprev; i++) {
        if (s_prev[i].kind == kind && s_prev[i].has_pos
            && str_eq(s_prev[i].name, it->name)) {
            it->x = s_prev[i].x;
            it->y = s_prev[i].y;
            it->has_pos = 1;
            break;
        }
    }
    if (!it->has_pos)
        desktop_slot_pos(s_nitems, &it->x, &it->y);
    s_nitems++;
}

/* Rebuild the item list: the three shortcuts, then the Bureau contents. */
static void desktop_list_icons(void)
{
    struct vfs_node *dir;
    struct vfs_dirent *de;
    uint32_t i;

    for (i = 0; i < s_nitems; i++)
        s_prev[i] = s_items[i];
    s_nprev = s_nitems;
    s_nitems = 0;

    desktop_push(DK_PC, ICON_DESKTOP_COMPUTER, "Ce PC", "", 0);
    desktop_push(DK_RECYCLE, ICON_RECYCLE_BIN_EMPTY, "Corbeille", "", 0);
    desktop_push(DK_SETTINGS, ICON_CONTROL_PANEL, "Param\xc3\xa8tres", "", 0);
    if (partition_live_root() && fo_exists(DESKTOP_INSTALLER))
        desktop_push(DK_INSTALL, ICON_EXE_DEFAULT, "Installer", "", 0);

    if (!fo_exists(DESKTOP_DIR))
        (void)vfs_mkdir_listed(DESKTOP_DIR);
    desktop_migrate_old_dir();
    dir = vfs_open_listed(DESKTOP_DIR);
    if (dir) {
        de = kmalloc(sizeof *de);
        if (de) {
            for (i = 0; i < 100000
                 && vfs_readdir_entry(dir, i, de) == VFS_DIR_ENTRY; i++) {
                uint8_t is_dir;
                system_icon_t ic;
                if (str_eq(de->name, ".") || str_eq(de->name, "..") || de->no_file)
                    continue;
                is_dir = de->type == VFS_DIRECTORY;
                if (is_dir) {
                    ic = ICON_FOLDER_CLOSED;
                } else {
                    char ext[16];
                    const char *dot = 0;
                    uint32_t j, e = 0;
                    for (j = 0; de->name[j]; j++)
                        if (de->name[j] == '.') dot = de->name + j;
                    if (dot)
                        for (j = 0; dot[j] && e < sizeof ext - 1; j++)
                            ext[e++] = dot[j];
                    ext[e] = 0;
                    ic = icon_for_extension(ext);
                }
                desktop_push(DK_FILE, ic, de->name, de->name, is_dir);
            }
            kfree(de);
        }
        vfs_close(dir);
    }

    desktop_apply_saved_pos();
    s_listed = 1;
    s_last_list_ms = app_now_ms();
}

static int desktop_hit_item(int32_t mx, int32_t my)
{
    uint32_t i;
    for (i = 0; i < s_nitems; i++) {
        int32_t x = s_items[i].x - 22;
        int32_t y = s_items[i].y - 6;
        if (mx >= x && mx < x + DESKTOP_CELL_W
            && my >= y && my < y + (int32_t)DESKTOP_CELL_H)
            return (int)i;
    }
    return -1;
}

/* Translucent accent wash behind a pressed icon. */
static void desktop_tint_rect(int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    uint32_t sw = fb_get_width(), sh = fb_get_height();
    int32_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int32_t x1 = x + (int32_t)w, y1 = y + (int32_t)h;
    int32_t px, py;
    const uint32_t A = 90;
    if (x1 > (int32_t)sw) x1 = (int32_t)sw;
    if (y1 > (int32_t)sh) y1 = (int32_t)sh;
    for (py = y0; py < y1; py++) {
        for (px = x0; px < x1; px++) {
            uint32_t d = fb_read_pixel((uint32_t)px, (uint32_t)py);
            uint32_t r = (0x2F * A + ((d >> 16) & 0xFF) * (255 - A)) / 255;
            uint32_t g = (0x6F * A + ((d >> 8) & 0xFF) * (255 - A)) / 255;
            uint32_t b = (0xED * A + (d & 0xFF) * (255 - A)) / 255;
            fb_put_pixel((uint32_t)px, (uint32_t)py, (r << 16) | (g << 8) | b);
        }
    }
}

static void desktop_draw_icon_at(gfx_surface_t *scr, system_icon_t dicon,
                                 int32_t ix, int32_t iy, const char *label,
                                 uint32_t sw, uint32_t sh)
{
    icon_bitmap_t *bmp = icon_get_colored(dicon, DESKTOP_ICON_SIZE, 0xFFFFFFFF);

    if (bmp && bmp->pixels) {
        /* Alpha-blend icon onto screen back buffer */
        int32_t py, px;
        for (py = 0; py < (int32_t)bmp->height && iy + py >= 0
             && (iy + py) < (int32_t)sh; py++) {
            for (px = 0; px < (int32_t)bmp->width && ix + px >= 0
                 && (ix + px) < (int32_t)sw; px++) {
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
            int tw = ttf_measure_width(tf, label);
            int32_t tx = ix + (int32_t)DESKTOP_ICON_SIZE / 2 - tw / 2;
            int32_t ty = iy + (int32_t)DESKTOP_ICON_SIZE + DESKTOP_LABEL_GAP;

            /* Draw shadow for readability on wallpaper */
            ttf_draw_string(scr, tf, tx + 1, ty + 1, label, 0x00000000);
            /* Draw white text */
            ttf_draw_string(scr, tf, tx, ty, label, 0x00FFFFFF);
        }
    }
}

void desktop_draw_icons(void)
{
    uint32_t sh = fb_get_height();
    uint32_t sw = fb_get_width();
    uint32_t i;
    gfx_surface_t scr;

    static uint32_t seen_seq;
    if (!s_listed || app_now_ms() - s_last_list_ms >= DESKTOP_REFRESH_MS ||
        seen_seq != fo_change_seq()) {
        seen_seq = fo_change_seq();
        desktop_list_icons();
    }

    gfx_surface_init(&scr, fb_get_backbuffer(), sw, sh, fb_get_stride());

    for (i = 0; i < s_nitems; i++) {
        const desktop_item_t *it = &s_items[i];
        system_icon_t dicon = it->icon;
        int32_t ix = it->x, iy = it->y;

        if (dicon == ICON_RECYCLE_BIN_EMPTY && fo_recycle_full_cached())
            dicon = ICON_RECYCLE_BIN_FULL;

        if ((int)i == s_drag_idx) {
            if (s_dragging) {
                ix = s_cur_x - DESKTOP_ICON_SIZE / 2;
                iy = s_cur_y - DESKTOP_ICON_SIZE / 2;
            } else {
                desktop_tint_rect(ix - 22, iy - 6,
                                  DESKTOP_CELL_W, DESKTOP_CELL_H);
            }
        }
        desktop_draw_icon_at(&scr, dicon, ix, iy, it->label, sw, sh);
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

static void desktop_open_item(int idx)
{
    const desktop_item_t *it = &s_items[idx];
    if (it->kind == DK_PC) {
        explorer_open("");                     /* "Ce PC" */
    } else if (it->kind == DK_RECYCLE) {
        explorer_open("C:\\Recycle");
    } else if (it->kind == DK_SETTINGS) {
        settings_open(-1);
    } else if (it->kind == DK_INSTALL) {
        if (farfa_app_launch(FAPP_LUA, "run:" DESKTOP_INSTALLER) < 0)
            klog(LOG_WARN, "desktop", "installer: mesapps.exe would not start");
    } else {
        char path[280];
        uint32_t n = 0, i;
        const char *d = DESKTOP_DIR;
        for (i = 0; d[i] && n < sizeof path - 1; i++) path[n++] = d[i];
        if (n < sizeof path - 1) path[n++] = '\\';
        for (i = 0; it->name[i] && n < sizeof path - 1; i++) path[n++] = it->name[i];
        path[n] = 0;
        shell_open_path(path, it->is_dir);
    }
}

int desktop_handle_click(int32_t mx, int32_t my, uint8_t buttons)
{
    uint32_t sh = fb_get_height();
    uint32_t ty = sh - TASKBAR_HEIGHT;
    int was_open = shell_menu_open();
    uint8_t left = buttons & 0x01;
    uint8_t left_pressed = left && !s_prev_left;
    uint8_t left_released = !left && s_prev_left;
    s_prev_left = left;

    /* Taskbar and Start menu (shell.c) */
    if (shell_handle_click(mx, my, buttons)) {
        s_drag_idx = -1;
        s_dragging = 0;
        return 1;
    }

    /* An icon press is in flight: follow the drag, finish on release. */
    if (s_drag_idx >= 0) {
        int idx = s_drag_idx;
        s_cur_x = mx;
        s_cur_y = my;
        if (left_released) {
            int was_drag = s_dragging;
            s_drag_idx = -1;
            s_dragging = 0;
            if ((uint32_t)idx < s_nitems) {
                if (was_drag) {
                    desktop_item_t *it = &s_items[idx];
                    it->x = mx - DESKTOP_ICON_SIZE / 2;
                    it->y = my - DESKTOP_ICON_SIZE / 2;
                    desktop_clamp_pos(&it->x, &it->y);
                    it->has_pos = 1;
                    desktop_save_pos(it);
                } else {
                    uint64_t now = app_now_ms();
                    if (idx == s_last_icon && now - s_last_icon_ms < app_dblclick_ms()) {
                        s_last_icon = -1;
                        desktop_open_item(idx);
                    } else {
                        s_last_icon = idx;
                        s_last_icon_ms = now;
                    }
                }
                wm_mark_dirty();
            }
            return 1;
        }
        if (left && !s_dragging) {
            int32_t dx = mx - s_press_x, dy = my - s_press_y;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx > 6 || dy > 6) s_dragging = 1;
        }
        if (s_dragging) wm_mark_dirty();
        return 1;
    }

    if (!left_pressed || was_open)
        return 0;

    /* Desktop icons: a press arms click-or-drag; a double-click (FarfaOS)
     * opens. Only where no window covers the desktop. */
    if (my < (int32_t)ty && wm_window_at(mx, my) < 0) {
        int idx;
        if (!s_listed)
            desktop_list_icons();
        idx = desktop_hit_item(mx, my);
        if (idx >= 0) {
            s_drag_idx = idx;
            s_dragging = 0;
            s_press_x = s_cur_x = mx;
            s_press_y = s_cur_y = my;
            wm_mark_dirty();
            return 1;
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
