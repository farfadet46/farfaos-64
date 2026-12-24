/* ============================================================================
 * farfa_settings.c -- the FarfaOS settings store (HKLM\SOFTWARE\FarfaOS\
 * Settings) and what the desktop applies from it at start. Paramètres, a
 * program, reads and writes it through the applications' service.
 * ============================================================================ */

#include "desktop/farfa_settings.h"
#include "desktop/appwin.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/drivers/mouse.h"
#include "desktop/lock_screen.h"
#include "kernel/audio.h"
#include "cursor.h"
#include "kernel/time.h"
#include "kernel/boot_info.h"
#include "kernel/klog.h"
#include "registry.h"
#include "libc/string.h"


/* The settings store: HKLM\SOFTWARE\FarfaOS\Settings, in the persisted
 * registry (the SOFTWARE hive). String settings are REG_SZ values, numeric
 * ones REG_DWORD. The hives are loaded once by farfa_settings_apply() before
 * the desktop reads anything; until then the key is simply absent and every
 * get falls back to its default, exactly as on a first boot. */
#define SET_STR_MAX 200          /* a password hash is 160 characters */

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

/* What Paramètres sets besides the look: the mouse, the cursor, double
 * clicks, contrast, the date and time formats, the screen saver and the
 * screen going off. At start, and again for SYSSET_APPLY. */
void farfa_prefs_apply(void)
{
    mouse_set_speed((int)farfa_get_dword("MouseSpeed", 100));
    mouse_set_swap(farfa_get_dword("MouseLeftHanded", 0) != 0);
    cursor_set_size(farfa_get_dword("CursorSize", 24));
    aw_prefs.dblclick_ms = farfa_get_dword("DoubleClickMs", 450);
    aw_set_contrast(farfa_get_dword("HighContrast", 0) != 0);
    aw_prefs.clock_24h = farfa_get_dword("Clock24h", 1) != 0;
    uint32_t df = farfa_get_dword("DateFormat", AW_DATE_SLASH);
    aw_prefs.date_fmt = (int32_t)(df < AW_DATE_COUNT ? df : AW_DATE_SLASH);
    lock_set_idle(farfa_get_dword("ScreenSaverMin", 0), farfa_get_dword("ScreenOffMin", 0));
    audio_set_volume(farfa_get_dword("Volume", 80), farfa_get_dword("Muted", 0) != 0);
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
    farfa_prefs_apply();
    lock_session_start();          /* the lock screen first, when a password is set */
}

