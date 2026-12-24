/* ============================================================================
 * bonjour.c -- l'application d'exemple du kit FarfaOS 64.
 *
 * Une fenêtre, un texte et un bouton qui compte les clics. Le programme :
 *   1. farfa_app_main ouvre sa fenêtre et rend la main ;
 *   2. libfarfa fait tourner la fenêtre : elle appelle paint() pour la
 *      dessiner, mouse() pour les clics, key() pour le clavier ;
 *   3. le programme s'arrête quand sa dernière fenêtre est fermée.
 *
 * Compiler : make           Empaqueter : make paquet  (donne bonjour.fapp)
 * ============================================================================ */

#include "farfa.h"
#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "kernel/mm/heap.h"
#include "libc/string.h"

struct bonjour {
    int clics;
    int survol;          /* la souris est sur le bouton */
    int appui;           /* le bouton gauche était enfoncé */
};

/* Le bouton, en coordonnées de la fenêtre. */
#define BX 32
#define BY 120
#define BW 180
#define BH 40

static void paint(int h, void *ctx)
{
    struct bonjour *b = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;

    app_fill(&c, 0, 0, (int)c.w, (int)c.h, AW_BG);
    app_text(&c, 32, 28, "Bonjour !", 28, AF_BOLD, AW_TEXT);

    char t[64];
    snprintf(t, sizeof t, "Vous avez cliqu\xc3\xa9 %d fois.", b->clics);
    app_text(&c, 32, 76, t, 15, 0, AW_TEXT2);

    uint32_t fond = b->survol ? ((AW_ACCENT & 0x00FFFFFFu) | 0xD0000000u) : AW_ACCENT;
    app_round(&c, BX, BY, BW, BH, 8, fond);
    const char *lib = "Cliquez ici";
    int tw = app_text_w(lib, 15, AF_BOLD);
    app_text(&c, BX + (BW - tw) / 2, BY + (BH - app_text_h(15, AF_BOLD)) / 2, lib, 15, AF_BOLD, 0xFF102030u);

    app_text(&c, 32, (int)c.h - 36, "Échap ferme la fenêtre.", 12, 0, AW_TEXT3);
}

static void mouse(int h, void *ctx, int32_t x, int32_t y, uint8_t boutons)
{
    struct bonjour *b = ctx;
    int dessus = x >= BX && x < BX + BW && y >= BY && y < BY + BH;
    int appui = boutons & 1;
    if (dessus && appui && !b->appui) b->clics++;      /* un nouvel appui sur le bouton */
    if (dessus != b->survol || appui != b->appui) appwin_invalidate(h);
    b->survol = dessus;
    b->appui = appui;
}

static int key(int h, void *ctx, const appkey_t *k)
{
    (void)ctx;
    if (k->code == AK_ESC) { wm_destroy_window(h); return 1; }
    return 0;
}

static void destroyed(int h, void *ctx)
{
    (void)h;
    kfree(ctx);
}

static const appwin_ops_t ops = {
    .paint = paint, .mouse = mouse, .key = key, .destroyed = destroyed,
};

int farfa_app_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct bonjour *b = kmalloc_zeroed(sizeof *b);
    if (!b) return 1;
    int h = wm_create_window("Bonjour", 300, 200, 460, 260, WM_DEFAULT_FLAGS);
    if (h < 0) { kfree(b); return 1; }
    if (appwin_attach(h, &ops, b)) { wm_destroy_window(h); kfree(b); return 1; }
    wm_raise_window(h);
    wm_focus_window(h);
    return 0;
}
