/* ============================================================================
 * farfa_settings.h -- FarfaOS settings and the "Paramètres" window
 *
 * Settings live in HKLM\SOFTWARE\FarfaOS\Settings, persisted in the
 * SOFTWARE hive; at start the hives are loaded and the values applied where
 * the rest of the system reads them (the wallpaper into HKLM\SYSTEM\Theme,
 * the time zone into the clock).
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* The registry key holding every FarfaOS setting (REG_SZ and REG_DWORD
 * values). Its hive is loaded at desktop start by farfa_settings_apply(). */
#define FARFA_SETTINGS_KEY "SOFTWARE\\FarfaOS\\Settings"

/* Read every setting and apply it (desktop start, before the wallpaper loads). */
void     farfa_settings_apply(void);
/* Apply again what Paramètres changes besides the look (SYSSET_APPLY). */
void     farfa_prefs_apply(void);
uint32_t farfa_get_dword(const char *name, uint32_t def);
void     farfa_set_dword(const char *name, uint32_t value);   /* saved on disk at once */
int      farfa_get_str(const char *name, char *out, uint32_t cap);  /* 1 if set */
void     farfa_set_str(const char *name, const char *value);

/* The accent colours offered (0xFFRRGGBB), FARFA_ACCENTS of them. */
#define FARFA_ACCENTS 8
extern const uint32_t farfa_accents[FARFA_ACCENTS];
extern const char *const farfa_accent_names[FARFA_ACCENTS];

/* Pages of the Paramètres window. */
enum {
    SETP_SYSTEM, SETP_DISPLAY, SETP_SOUND, SETP_MOUSE, SETP_PERSO, SETP_ACCESS, SETP_NETWORK, SETP_ACCOUNT,
    SETP_TIME, SETP_KEYBOARD, SETP_STORAGE, SETP_APPS, SETP_UPDATE, SETP_ABOUT, SETP_COUNT
};
void settings_open(int page);
