/* ============================================================================
 * settings_defapps.c -- Paramètres > Applications > Applications par défaut
 *
 * As in Windows 11: a type to look for at the top, the applications below
 * (one opens the list of what it can open, with « Définir par défaut »),
 * every type on a page of its own, and a reset at the bottom. A type's button
 * shows its application; pressing it lists the others to choose from. The
 * table and the choices are assoc.h's, shared with the Explorateur and
 * Démarrer.
 * ============================================================================ */

#include "settings_int.h"
#include "desktop/assoc.h"
#include "desktop/farfa_icons.h"
#include "icon_store.h"
#include "libc/string.h"

static char low(char ch) { return ch >= 'A' && ch <= 'Z' ? (char)(ch + 32) : ch; }

/* Whether type t answers what was typed: its extension starts with it, or
 * its description holds it. */
static int type_matches(int t, const char *q)
{
    const struct assoc_type *ty = &assoc_types[t];
    while (*q == ' ') q++;
    if (*q == '.') q++;
    if (!*q) return 0;
    {
        const char *a = ty->ext, *b = q;
        while (*a && *b && *a == low(*b)) { a++; b++; }
        if (!*b && ty->ext[0]) return 1;
    }
    for (const char *d = ty->desc; *d; d++) {
        const char *a = d, *b = q;
        while (*a && *b && low(*a) == low(*b)) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static void type_title(int t, char *out, uint32_t cap)
{
    out[0] = 0;
    if (!assoc_types[t].ext[0]) { cat(out, cap, "Programme sans extension"); return; }
    cat(out, cap, ".");
    cat(out, cap, assoc_types[t].ext);
}

/* A chevron on the right of a card that opens something. */
static void chevron(app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    app_icon(c, ICON_CHEVRON_RIGHT, 16, x + w - 36, y + (ST_CARD_H - 16) / 2);
}

/* One type: its card, its application's button, and the choices when open. */
static int32_t type_row(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w, int t)
{
    char title[48], label[64];
    int cur = assoc_get(t);
    int open = st->def_open == t + 1;

    type_title(t, title, sizeof title);
    label[0] = 0;
    cat(label, sizeof label, assoc_apps[cur].name);
    setting_card(c, x, y, w, assoc_types[t].icon, title, assoc_types[t].desc, button_w(label) + 8);
    button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, label, Z_DEF_TYPE + t, 0, 1);
    y += ST_CARD_H;
    if (open) {
        int n = 0;
        for (int a = 1; a < ASSOC_APP_COUNT; a++) if (assoc_types[t].can & (1u << a)) n++;
        int32_t ph = 44 + n * 40 + 8;
        app_round(c, x + 24, y + 2, w - 24, ph, 6, AW_CARD);
        app_text(c, x + 44, y + 14, "Ouvrir ce type de fichier avec :", 13, 0, AW_TEXT3);
        int32_t ry = y + 40;
        for (int a = 1; a < ASSOC_APP_COUNT; a++) {
            if (!(assoc_types[t].can & (1u << a))) continue;
            radio(st, c, x + 32, ry, w - 40, assoc_apps[a].name, a == cur, Z_DEF_PICK + a);
            app_text(c, x + 72 + app_text_w(assoc_apps[a].name, 14, 0) + 12, ry + 11, assoc_apps[a].desc, 12, 0,
                     AW_TEXT3);
            ry += 40;
        }
        y += ph + 4;
    }
    return y + 8;
}

static int32_t back_button(struct settings *st, app_canvas_t *c, int32_t x, int32_t y)
{
    int32_t w = app_text_w("Applications par d\xc3\xa9" "faut", 14, 0) + 52;
    if (st->hover == Z_DEF_BACK) app_round(c, x, y, w, 32, 4, AW_HOVER);
    app_icon(c, ICON_CHEVRON_LEFT, 16, x + 8, y + 8);
    app_text(c, x + 32, y + 8, "Applications par d\xc3\xa9" "faut", 14, 0, AW_TEXT);
    zone(st, x, y, w, 32, Z_DEF_BACK);
    return y + 44;
}

static int32_t view_app(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    int a = st->def_app, now = 0;
    int n = assoc_app_types(a, &now);
    char desc[96], k[16];

    y = back_button(st, c, x, y);
    desc[0] = 0;
    u64s((uint64_t)now, k); cat(desc, sizeof desc, k);
    cat(desc, sizeof desc, " type");
    cat(desc, sizeof desc, now > 1 ? "s" : "");
    cat(desc, sizeof desc, " sur ");
    u64s((uint64_t)n, k); cat(desc, sizeof desc, k);
    cat(desc, sizeof desc, now > 1 ? " s'ouvrent avec elle" : " s'ouvre avec elle");
    setting_card(c, x, y, w, assoc_apps[a].icon, assoc_apps[a].name, desc, 180);
    button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, "D\xc3\xa9" "finir par d\xc3\xa9" "faut", Z_DEF_SETAPP,
             1, now < n && a != ASSOC_EXPLORATEUR);
    y += ST_CARD_H + 20;
    app_text_fit(c, x, y, w, "Les types de fichiers que cette application sait ouvrir :", 13, 0, AW_TEXT3);
    y += 26;
    for (int t = 0; t < assoc_ntypes && t < ST_DEF_TYPES; t++)
        if (assoc_types[t].can & (1u << a)) y = type_row(st, c, x, y, w, t);
    return y;
}

static int32_t view_types(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    y = back_button(st, c, x, y);
    section(c, x, y, "Choisir les valeurs par d\xc3\xa9" "faut par type de fichier");
    y += 32;
    for (int t = 0; t < assoc_ntypes && t < ST_DEF_TYPES; t++) y = type_row(st, c, x, y, w, t);
    return y;
}

static int32_t view_main(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    section(c, x, y, "D\xc3\xa9" "finir une valeur par d\xc3\xa9" "faut pour un type de fichier");
    y += 30;
    app_field_paint(c, &st->def_field, x, y, w, 34,
                    "Tapez une extension ou un type : .txt, image, vid\xc3\xa9o\xe2\x80\xa6");
    zone(st, x, y, w, 34, Z_DEF_FIELD);
    y += 34 + 12;
    if (st->def_field.len) {
        int shown = 0;
        for (int t = 0; t < assoc_ntypes && t < ST_DEF_TYPES && shown < 8; t++)
            if (type_matches(t, st->def_field.text)) { y = type_row(st, c, x, y, w, t); shown++; }
        if (!shown) {
            app_text_fit(c, x + 4, y, w, "Aucun type de fichier connu ne correspond.", 13, 0, AW_TEXT3);
            y += 28;
        }
        y += 8;
    }

    section(c, x, y, "Applications");
    y += 30;
    for (int a = 1; a < ASSOC_APP_COUNT; a++) {
        int now = 0, n = assoc_app_types(a, &now);
        char desc[96], k[16];
        desc[0] = 0;
        cat(desc, sizeof desc, assoc_apps[a].desc);
        cat(desc, sizeof desc, " \xc2\xb7 par d\xc3\xa9" "faut pour ");
        u64s((uint64_t)now, k); cat(desc, sizeof desc, k);
        cat(desc, sizeof desc, " type");
        cat(desc, sizeof desc, now > 1 ? "s" : "");
        cat(desc, sizeof desc, " sur ");
        u64s((uint64_t)n, k); cat(desc, sizeof desc, k);
        setting_card(c, x, y, w, assoc_apps[a].icon, assoc_apps[a].name, desc, 40);
        if (st->hover == Z_DEF_APP + a) app_frame(c, x, y, w, ST_CARD_H, AW_BORDER);
        chevron(c, x, y, w);
        zone(st, x, y, w, ST_CARD_H, Z_DEF_APP + a);
        y += ST_CARD_H + 4;
    }
    y += 20;

    section(c, x, y, "Param\xc3\xa8tres associ\xc3\xa9s");
    y += 30;
    setting_card(c, x, y, w, FI_FILES, "Choisir les valeurs par d\xc3\xa9" "faut par type de fichier",
                 "Chaque extension et l'application qui l'ouvre", 40);
    if (st->hover == Z_DEF_BYTYPE) app_frame(c, x, y, w, ST_CARD_H, AW_BORDER);
    chevron(c, x, y, w);
    zone(st, x, y, w, ST_CARD_H, Z_DEF_BYTYPE);
    y += ST_CARD_H + 4;
    setting_card(c, x, y, w, FI_RESTART, "R\xc3\xa9initialiser toutes les applications par d\xc3\xa9" "faut",
                 st->def_msg[0] ? st->def_msg
                                : "Chaque type retrouve l'application de FarfaOS qui l'ouvrait au d\xc3\xa9part",
                 button_w("R\xc3\xa9initialiser") + 8);
    button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, "R\xc3\xa9initialiser", Z_DEF_RESET, 0, 1);
    y += ST_CARD_H;
    return y;
}

int32_t page_defapps(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    if (st->def_view == 1 && st->def_app > 0 && st->def_app < ASSOC_APP_COUNT) return view_app(st, c, x, y, w);
    if (st->def_view == 2) return view_types(st, c, x, y, w);
    return view_main(st, c, x, y, w);
}

void defapps_reset_view(struct settings *st)
{
    st->def_view = 0;
    st->def_open = 0;
    st->def_field.focused = 0;
    st->def_msg[0] = 0;
}

int defapps_click(struct settings *st, int id)
{
    if (id != Z_DEF_FIELD) st->def_field.focused = 0;
    if (id == Z_DEF_FIELD) { st->def_field.focused = 1; return 1; }
    if (id >= Z_DEF_APP && id < Z_DEF_APP + ASSOC_APP_COUNT) {
        st->def_view = 1; st->def_app = id - Z_DEF_APP; st->def_open = 0; st->scroll = 0;
        return 1;
    }
    if (id >= Z_DEF_TYPE && id < Z_DEF_TYPE + ST_DEF_TYPES) {
        int t = id - Z_DEF_TYPE + 1;
        st->def_open = st->def_open == t ? 0 : t;
        return 1;
    }
    if (id >= Z_DEF_PICK && id < Z_DEF_PICK + ASSOC_APP_COUNT) {
        if (st->def_open) assoc_set(st->def_open - 1, id - Z_DEF_PICK);
        st->def_open = 0;
        st->def_msg[0] = 0;
        return 1;
    }
    switch (id) {
    case Z_DEF_BACK:   st->def_view = 0; st->def_open = 0; st->scroll = 0; return 1;
    case Z_DEF_BYTYPE: st->def_view = 2; st->def_open = 0; st->scroll = 0; return 1;
    case Z_DEF_SETAPP: assoc_set_app_default(st->def_app); return 1;
    case Z_DEF_RESET:
        assoc_reset_all();
        st->def_open = 0;
        st->def_msg[0] = 0;
        cat(st->def_msg, sizeof st->def_msg,
            "Fait : chaque type de fichier a retrouv\xc3\xa9 son application d'origine.");
        return 1;
    default:
        return 0;
    }
}

int defapps_key(struct settings *st, const appkey_t *k)
{
    if (!st->def_field.focused) return 0;
    if (k->code == AK_ESC) { st->def_field.focused = 0; return 1; }
    if (app_field_key(&st->def_field, k)) { st->def_open = 0; return 1; }
    return 0;
}
