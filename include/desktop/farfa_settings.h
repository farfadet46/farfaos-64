/* ============================================================================
 * farfa_settings.h -- FarfaOS settings and the "Paramètres" window
 *
 * Settings live in C:\Impossible\System\Config\farfaos.ini; at start they
 * are copied where the rest of the system reads them (the wallpaper into
 * HKLM\SYSTEM\Theme, the time zone into the clock).
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* The registry of this kernel lives in memory only, so the settings are kept
 * in a file of their own, read at each start. */
#define FARFA_INI "C:\\Impossible\\System\\Config\\farfaos.ini"

/* Read every setting and apply it (desktop start, before the wallpaper loads). */
void     farfa_settings_apply(void);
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
    SETP_SYSTEM, SETP_PERSO, SETP_NETWORK, SETP_TIME, SETP_STORAGE, SETP_ABOUT, SETP_COUNT
};
void settings_open(int page);
