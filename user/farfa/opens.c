/* opens.c -- libfarfa: one application opening another starts its program.
 * Weak: an application's own entry point (explorer_open in the Explorateur)
 * wins over these. */

#include "kernel/types.h"
#include "desktop/farfa_abi.h"
#include "include/farfa.h"

#define WEAK __attribute__((weak))

WEAK void explorer_open(const char *path)  { (void)farfa_open_app(FAPP_EXPLORER, path); }
WEAK void notepad_open(const char *path)   { (void)farfa_open_app(FAPP_NOTEPAD, path); }
WEAK void atelier_open(const char *path)   { (void)farfa_open_app(FAPP_ATELIER, path); }
WEAK void imageview_open(const char *path) { (void)farfa_open_app(FAPP_IMAGEVIEW, path); }
WEAK void player_open(const char *path)    { (void)farfa_open_app(FAPP_PLAYER, path); }
WEAK void browser_open(const char *url)    { (void)farfa_open_app(FAPP_BROWSER, url); }
WEAK void chromium_open(const char *url)   { (void)farfa_open_app(FAPP_CHROMIUM, url); }
WEAK void taskmgr_open(void)               { (void)farfa_open_app(FAPP_TASKMGR, 0); }
WEAK void mesapps_open(void)               { (void)farfa_open_app(FAPP_MESAPPS, 0); }
WEAK void fapp_open_file(const char *path) { (void)farfa_open_app(FAPP_LUA, path); }
WEAK void run_in_terminal(const char *path) { (void)farfa_open_app(FAPP_RUN, path); }

WEAK void settings_open(int page)
{
    char arg[4] = { 0, 0, 0, 0 };                  /* "11": two digits, as app_launch.c reads them */
    if (page >= 10) { arg[0] = (char)('0' + page / 10 % 10); arg[1] = (char)('0' + page % 10); }
    else arg[0] = (char)('0' + (page < 0 ? 0 : page));
    (void)farfa_open_app(FAPP_SETTINGS, page < 0 ? 0 : arg);
}

/* The drawing code's direct-to-screen path: a program has no screen. */
WEAK void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color) { (void)x; (void)y; (void)color; }
