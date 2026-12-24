/* ============================================================================
 * settings_pages.c -- Paramètres, continued: the pages Souris, Écran et
 * veille, Accessibilité, Comptes and Mises à jour, and the Formats part of
 * Date, heure et région. See settings_int.h.
 *
 * A choice is saved in the settings store, then SYSSET_APPLY has the desktop
 * read the store again and apply it: the mouse, the cursor, double clicks,
 * contrast and formats at once, in every application. The password is never
 * kept here: it goes to the desktop (FOP_PASSWORD), which keeps its hash.
 * ============================================================================ */

#include "settings_int.h"
#include "desktop/farfa_settings.h"
#include "desktop/farfa_icons.h"
#include "desktop/wm.h"
#include "kernel/mm/heap.h"
#include "kernel/net/http.h"
#include "kernel/time.h"
#include "kernel/klog.h"
#include "build_info.h"
#include "farfa.h"
#include "farfa_sys.h"
#include "libc/string.h"

/* ------------------------------------------------------------- helpers */

static void apply(const char *name, uint32_t value)
{
    farfa_set_dword(name, value);
    (void)farfa_sys_set(SYSSET_APPLY, 0);
}

/* A row of choices; returns the height used. */
static int32_t choices(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w,
                       const char *const *labels, int n, int cur, int id0)
{
    int32_t bx = x, by = y;
    for (int i = 0; i < n; i++) {
        int32_t bw = app_text_w(labels[i], 14, 0) + 32;
        if (bx > x && bx + bw > x + w) { bx = x; by += 40; }
        int id = id0 + i;
        uint32_t fill = i == cur ? AW_ACCENT : st->hover == id ? 0xFF454545u : 0xFF3A3A3Au;
        app_round(c, bx, by, bw, 32, 4, fill);
        if (i != cur && aw_prefs.contrast) app_frame(c, bx, by, bw, 32, AW_BORDER);
        app_text(c, bx + 16, by + 8, labels[i], 14, 0, i == cur ? 0xFF000000u : AW_TEXT);
        zone(st, bx, by, bw, 32, id);
        bx += bw + 6;
    }
    return by - y + 32;
}

/* An on/off switch, right-aligned in a setting card at y. */
static void toggle_r(struct settings *st, app_canvas_t *c, int32_t xr, int32_t y, int on, int id)
{
    int32_t x = xr - 44, ty = y + (ST_CARD_H - 22) / 2;
    if (st->hover == id) app_round(c, x - 6, ty - 5, 56, 32, 6, AW_HOVER);
    app_round(c, x, ty, 44, 22, 11, on ? AW_ACCENT : 0xFF5A5A5Au);
    if (!on) app_round(c, x + 1, ty + 1, 42, 20, 10, AW_CARD);
    app_round(c, on ? x + 25 : x + 4, ty + 4, 14, 14, 7, on ? 0xFF000000u : AW_TEXT2);
    zone(st, x - 6, ty - 5, 56, 32, id);
}

static int index_of(const uint32_t *v, int n, uint32_t x, int def)
{
    for (int i = 0; i < n; i++) if (v[i] == x) return i;
    return def;
}

static void note(app_canvas_t *c, int32_t x, int32_t *y, int32_t w, const char *s)
{
    int lines = app_text_wrap(c, x + 4, *y, w - 8, s, 12, 0, AW_TEXT3, 18);
    *y += lines * 18 + 10;
}

void text_scale_next(void)
{
    int cur = app_text_scale(), idx = 0;
    for (int i = 0; i < 4; i++) if (txt_scales[i] == cur) idx = i;
    farfa_set_dword("TextScale", (uint32_t)txt_scales[(idx + 1) % 4]);
    app_set_text_scale(txt_scales[(idx + 1) % 4]);
    farfa_ui_set(aw_accent, app_text_scale());
}

/* --------------------------------------------------------------- Souris */

static const uint32_t speeds[] = { 50, 75, 100, 150, 200 };
static const char *const speed_l[] = { "Tr\xc3\xa8s lente", "Lente", "Normale", "Rapide", "Tr\xc3\xa8s rapide" };
static const uint32_t dbls[] = { 700, 450, 300 };
static const char *const dbl_l[] = { "Lente", "Normale", "Rapide" };
static const uint32_t cursors[] = { 24, 32, 48 };
static const char *const cursor_l[] = { "Normale", "Grande", "Tr\xc3\xa8s grande" };

static int32_t cursor_part(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    int cur = index_of(cursors, 3, farfa_get_dword("CursorSize", 24), 0);
    setting_card(c, x, y, w, -1, "Taille du pointeur", "La fl\xc3\xa8" "che de la souris, partout.", 0);
    y += ST_CARD_H + 8;
    y += choices(st, c, x + 4, y, w - 8, cursor_l, 3, cur, Z_CUR) + 16;
    return y;
}

int32_t page_mouse(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    section(c, x, y, "Pointeur");
    y += 30;
    int sp = index_of(speeds, 5, farfa_get_dword("MouseSpeed", 100), 2);
    setting_card(c, x, y, w, -1, "Vitesse du pointeur",
                 "Pour une souris. Sans effet sur une tablette graphique (ni sur la souris de QEMU).", 0);
    y += ST_CARD_H + 8;
    y += choices(st, c, x + 4, y, w - 8, speed_l, 5, sp, Z_MS_SPEED) + 16;

    int left = farfa_get_dword("MouseLeftHanded", 0) != 0;
    setting_card(c, x, y, w, -1, "Souris pour gaucher",
                 "Le bouton droit devient le bouton principal, et le gauche ouvre les menus.", 70);
    toggle_r(st, c, x + w - 18, y, left, Z_MS_SWAP);
    y += ST_CARD_H + 24;

    section(c, x, y, "Double-clic");
    y += 30;
    int dc = index_of(dbls, 3, farfa_get_dword("DoubleClickMs", 450), 1);
    setting_card(c, x, y, w, -1, "Vitesse du double-clic",
                 "Le temps laiss\xc3\xa9 entre les deux clics. Essayez dans le carr\xc3\xa9 ci-dessous.", 0);
    y += ST_CARD_H + 8;
    y += choices(st, c, x + 4, y, w - 8, dbl_l, 3, dc, Z_MS_DBL) + 12;
    {
        uint32_t col = st->dbl_ok ? AW_ACCENT : 0xFF3A3A3Au;
        app_round(c, x + 4, y, 260, 64, 8, col);
        const char *t = st->dbl_ok ? "Double-clic re\xc3\xa7u !" : "Double-cliquez ici";
        int tw = app_text_w(t, 14, AF_BOLD);
        app_text(c, x + 4 + (260 - tw) / 2, y + 22, t, 14, AF_BOLD, st->dbl_ok ? 0xFF000000u : AW_TEXT);
        zone(st, x + 4, y, 260, 64, Z_MS_TEST);
        y += 64 + 24;
    }

    section(c, x, y, "Apparence");
    y += 30;
    return cursor_part(st, c, x, y, w);
}

/* ------------------------------------------------------ Écran et veille */

static const uint32_t savers[] = { 0, 1, 5, 10, 15, 30 };
static const char *const saver_l[] = { "Jamais", "1 min", "5 min", "10 min", "15 min", "30 min" };
static const uint32_t offs[] = { 0, 5, 10, 15, 30, 60 };
static const char *const off_l[] = { "Jamais", "5 min", "10 min", "15 min", "30 min", "1 h" };

static void read_modes(struct settings *st)
{
    struct farfa_mode all[ST_MODES * 2];
    int n = farfa_display_modes(all, ST_MODES * 2), k = 0;
    for (int i = 0; i < n && k < ST_MODES; i++) {
        if (all[i].width < 800 || all[i].height < 600) continue;
        int dup = 0;
        for (int j = 0; j < k; j++)
            if (st->modes[j].width == all[i].width && st->modes[j].height == all[i].height) {
                st->modes[j].current |= all[i].current;
                dup = 1;
            }
        if (!dup) st->modes[k++] = all[i];
    }
    for (int i = 1; i < k; i++)                       /* largest first */
        for (int j = i; j > 0 && (uint64_t)st->modes[j].width * st->modes[j].height >
                                 (uint64_t)st->modes[j - 1].width * st->modes[j - 1].height; j--) {
            struct farfa_mode t = st->modes[j]; st->modes[j] = st->modes[j - 1]; st->modes[j - 1] = t;
        }
    st->nmodes = k;
}

static void wxh(char *o, uint32_t cap, uint32_t w, uint32_t h)
{
    snprintf(o, cap, "%u \xc3\x97 %u", w, h);
}

int32_t page_display(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    char v[64], chosen[24];
    if (st->nmodes < 0) read_modes(st);
    const struct farfa_ui *ui = farfa_ui(0);
    section(c, x, y, "R\xc3\xa9solution");
    y += 30;
    wxh(v, sizeof v, ui->screen_w, ui->screen_h);
    row(c, x, y, w, "R\xc3\xa9solution actuelle", v);
    y += ST_ROW_H + 4;
    note(c, x, &y, w, "La r\xc3\xa9solution se choisit au d\xc3\xa9marrage : celle-ci sera prise au prochain "
                      "d\xc3\xa9marrage (elle est \xc3\xa9" "crite dans boot.conf, sur la partition EFI).");
    if (!farfa_get_str("BootResolution", chosen, sizeof chosen) || !chosen[0]) memcpy(chosen, "auto", 5);
    radio(st, c, x, y, w, "Automatique (la meilleure jusqu'\xc3\xa0 1920 \xc3\x97 1080)", !strcmp(chosen, "auto"),
          Z_RES_AUTO);
    y += 38;
    {
        int cols = w >= 600 ? 3 : 2;
        int32_t cw = w / cols;
        for (int i = 0; i < st->nmodes; i++) {
            char key[24];
            snprintf(key, sizeof key, "%ux%u", st->modes[i].width, st->modes[i].height);
            wxh(v, sizeof v, st->modes[i].width, st->modes[i].height);
            if (st->modes[i].current) cat(v, sizeof v, " (actuelle)");
            radio(st, c, x + (i % cols) * cw, y + (i / cols) * 38, cw - 6, v, !strcmp(chosen, key), Z_RES + i);
        }
        y += ((st->nmodes + cols - 1) / cols) * 38;
    }
    if (!st->nmodes) {
        app_text(c, x + 8, y, "Le micrologiciel n'a pas donn\xc3\xa9 la liste de ses modes.", 13, 0, AW_TEXT3);
        y += 26;
    }
    if (st->res_msg[0]) {
        y += 6;
        note(c, x, &y, w, st->res_msg);
    }
    y += 16;

    section(c, x, y, "\xc3\x89" "cran de veille");
    y += 30;
    setting_card(c, x, y, w, -1, "Apr\xc3\xa8s",
                 "Une horloge qui se d\xc3\xa9place sur fond noir. Une touche ou la souris la fait partir.", 0);
    y += ST_CARD_H + 8;
    y += choices(st, c, x + 4, y, w - 8, saver_l, 6, index_of(savers, 6, farfa_get_dword("ScreenSaverMin", 0), 0),
                 Z_SAVER) + 24;

    section(c, x, y, "\xc3\x89teindre l'\xc3\xa9" "cran");
    y += 30;
    setting_card(c, x, y, w, -1, "Apr\xc3\xa8s", "L'\xc3\xa9" "cran devient noir ; les programmes continuent.", 0);
    y += ST_CARD_H + 8;
    y += choices(st, c, x + 4, y, w - 8, off_l, 6, index_of(offs, 6, farfa_get_dword("ScreenOffMin", 0), 0),
                 Z_OFF) + 12;
    note(c, x, &y, w, "Avec un mot de passe (Comptes), il est demand\xc3\xa9 au retour de l'\xc3\xa9" "cran de veille "
                      "et de l'\xc3\xa9" "cran \xc3\xa9teint.");
    return y;
}

static void set_resolution(struct settings *st, uint32_t w, uint32_t h)
{
    int r = farfa_boot_resolution(w, h);
    char key[24];
    if (w) snprintf(key, sizeof key, "%ux%u", w, h);
    else memcpy(key, "auto", 5);
    if (r == 0) {
        farfa_set_str("BootResolution", key);
        snprintf(st->res_msg, sizeof st->res_msg, "Enregistr\xc3\xa9 : %s au prochain d\xc3\xa9marrage.",
                 w ? key : "r\xc3\xa9solution automatique");
    } else if (r == -2) {
        snprintf(st->res_msg, sizeof st->res_msg,
                 "Pas de boot.conf trouv\xc3\xa9 sur la partition EFI : la r\xc3\xa9solution n'a pas \xc3\xa9t\xc3\xa9 "
                 "chang\xc3\xa9" "e (syst\xc3\xa8me lanc\xc3\xa9 depuis l'ISO ?).");
    } else {
        snprintf(st->res_msg, sizeof st->res_msg,
                 "Impossible d'\xc3\xa9" "crire boot.conf sur la partition EFI : la r\xc3\xa9solution n'a pas "
                 "\xc3\xa9t\xc3\xa9 chang\xc3\xa9" "e.");
    }
}

/* -------------------------------------------------------- Accessibilité */

int32_t page_access(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    section(c, x, y, "Vision");
    y += 30;
    setting_card(c, x, y, w, -1, "Contraste \xc3\xa9lev\xc3\xa9",
                 "Fonds noirs, texte blanc et bords bien visibles dans les applications.", 70);
    toggle_r(st, c, x + w - 18, y, aw_prefs.contrast, Z_HC);
    y += ST_CARD_H + 8;
    {
        int cur = app_text_scale(), idx = 0;
        for (int i = 0; i < 4; i++) if (txt_scales[i] == cur) idx = i;
        setting_card(c, x, y, w, -1, "Taille du texte", "Appliqu\xc3\xa9" "e tout de suite aux applications.", 200);
        button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, txt_scale_labels[idx], Z_TXTSCALE, 0, 1);
        y += ST_CARD_H + 8;
    }
    y = cursor_part(st, c, x, y, w);
    y += 8;
    section(c, x, y, "Souris et clavier");
    y += 30;
    note(c, x, &y, w, "La vitesse du pointeur, du double-clic et la souris pour gaucher se r\xc3\xa8glent dans "
                      "Souris. Win+L verrouille la session quand un mot de passe est choisi (Comptes).");
    return y;
}

/* -------------------------------------------------------------- Comptes */

void account_name(char *out, uint32_t cap)
{
    if (!farfa_get_str("UserName", out, cap) || !out[0]) {
        out[0] = 0;
        cat(out, cap, "Utilisateur");
    }
}

void account_picture(app_canvas_t *c, int32_t x, int32_t y, int32_t size)
{
    char name[48], ini[5] = { 0 };
    account_name(name, sizeof name);
    uint32_t n = ((uint8_t)name[0] & 0xE0) == 0xC0 ? 2 : ((uint8_t)name[0] & 0xF0) == 0xE0 ? 3 : 1;
    memcpy(ini, name, n);
    if (n == 1 && ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
    app_round(c, x, y, size, size, (uint32_t)size / 2, farfa_get_dword("UserColor", AW_ACCENT) | 0xFF000000u);
    int ts = size / 2, tw = app_text_w(ini, ts, AF_BOLD);
    app_text(c, x + (size - tw) / 2, y + (size - app_text_h(ts, AF_BOLD)) / 2, ini, ts, AF_BOLD, 0xFF102030u);
}

static void pw_paint(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w, int which,
                     const char *label, int id)
{
    const struct pw_field *f = &st->pw[which];
    int focus = st->pw_focus == which + 1;
    app_text(c, x, y + 10, label, 14, 0, AW_TEXT);
    int32_t fx = x + 220, fw = w - 220;
    if (fw > 300) fw = 300;
    app_round(c, fx, y, fw, 36, 4, AW_FIELD);
    app_frame(c, fx, y, fw, 36, focus ? AW_ACCENT : AW_BORDER);
    char dots[3 * 32 + 1];
    uint32_t o = 0, letters = 0;
    for (uint32_t i = 0; i < f->n; i++) if (((uint8_t)f->s[i] & 0xC0) != 0x80) letters++;
    for (uint32_t i = 0; i < letters && i < 32; i++) {                 /* • */
        dots[o++] = (char)0xE2; dots[o++] = (char)0x80; dots[o++] = (char)0xA2;
    }
    dots[o] = 0;
    int tw = app_text(c, fx + 10, y + 9, dots, 14, 0, AW_TEXT);
    if (focus) app_fill(c, fx + 10 + tw + 1, y + 8, 1, 20, AW_TEXT);
    zone(st, fx, y, fw, 36, id);
}

static void pw_clear(struct settings *st)
{
    for (int i = 0; i < 3; i++) { memset(st->pw[i].s, 0, sizeof st->pw[i].s); st->pw[i].n = 0; }
}

int32_t page_account(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    char name[48];
    if (st->has_pw < 0) {
        st->has_pw = farfa_password(NULL, NULL) == 1;
        account_name(name, sizeof name);
        app_field_set(&st->name_field, name);
    }
    account_name(name, sizeof name);
    app_round(c, x, y, w, 104, 8, AW_CARD);
    account_picture(c, x + 22, y + 20, 64);
    app_text_fit(c, x + 104, y + 26, w - 124, name, 20, AF_BOLD, AW_TEXT);
    app_text(c, x + 104, y + 58, st->has_pw ? "Compte local, prot\xc3\xa9g\xc3\xa9 par un mot de passe"
                                            : "Compte local, sans mot de passe", 13, 0, AW_TEXT3);
    y += 120;

    section(c, x, y, "Nom");
    y += 30;
    {
        int32_t fw = w - 160 > 360 ? 360 : w - 160;
        app_field_paint(c, &st->name_field, x, y, fw, 36, "Votre nom");
        zone(st, x, y, fw, 36, Z_UNAME);
        button(st, c, x + fw + 12, y + 2, "Enregistrer", Z_UNAME_SAVE, 0, 1);
        y += 56;
    }

    section(c, x, y, "Couleur de l'image");
    y += 32;
    {
        uint32_t cur = farfa_get_dword("UserColor", AW_ACCENT) | 0xFF000000u;
        for (int i = 0; i < FARFA_ACCENTS; i++) {
            int32_t sx = x + i * 52;
            int id = Z_UCOL + i;
            if (cur == farfa_accents[i]) app_round(c, sx - 4, y - 4, 44, 44, 22, AW_TEXT);
            else if (st->hover == id) app_round(c, sx - 3, y - 3, 42, 42, 21, 0x80FFFFFFu);
            app_round(c, sx, y, 36, 36, 18, farfa_accents[i]);
            zone(st, sx - 4, y - 4, 44, 44, id);
        }
        y += 64;
    }

    section(c, x, y, "Mot de passe");
    y += 32;
    if (st->has_pw) { pw_paint(st, c, x, y, w, 0, "Mot de passe actuel", Z_PW_OLD); y += 46; }
    pw_paint(st, c, x, y, w, 1, "Nouveau mot de passe", Z_PW_NEW); y += 46;
    pw_paint(st, c, x, y, w, 2, "Confirmer", Z_PW_NEW2); y += 52;
    {
        int32_t bx = x;
        button(st, c, bx, y, st->pw_busy ? "Enregistrement\xe2\x80\xa6" : "Enregistrer le mot de passe",
               Z_PW_SAVE, 1, !st->pw_busy);
        bx += button_w("Enregistrer le mot de passe") + 10;
        if (st->has_pw) {
            button(st, c, bx, y, "Supprimer le mot de passe", Z_PW_DEL, 0, !st->pw_busy);
            bx += button_w("Supprimer le mot de passe") + 10;
            button(st, c, bx, y, "Verrouiller maintenant", Z_LOCK_NOW, 0, !st->pw_busy);
        }
        y += 44;
    }
    if (st->acc_msg[0]) {
        app_text_wrap(c, x + 4, y, w - 8, st->acc_msg, 13, 0, st->acc_err ? 0xFFFF8A8Au : 0xFF7BD88Fu, 18);
        y += 28;
    }
    note(c, x, &y, w, "Le mot de passe est demand\xc3\xa9 au d\xc3\xa9marrage, au retour de l'\xc3\xa9"
                      "cran de veille et avec Win+L. FarfaOS n'en garde qu'une empreinte (Argon2), "
                      "jamais le mot de passe lui-m\xc3\xaame. Oubli\xc3\xa9, il ne se retrouve pas : "
                      "il faudrait r\xc3\xa9installer.");
    return y;
}

struct pw_job { struct settings *st; char old_pw[PW_FIELD_MAX], new_pw[PW_FIELD_MAX]; int remove; };

static void pw_main(void *arg)
{
    struct pw_job *j = arg;
    struct settings *st = j->st;
    int r = farfa_password(j->old_pw, j->remove ? "" : j->new_pw);
    memset(j, 0, sizeof *j);
    kfree(j);
    st->acc_err = r != 0;
    if (r == 0) {
        st->has_pw = farfa_password(NULL, NULL) == 1;
        snprintf(st->acc_msg, sizeof st->acc_msg, "%s", st->has_pw ? "Mot de passe enregistr\xc3\xa9."
                                                                   : "Mot de passe supprim\xc3\xa9.");
    } else {
        snprintf(st->acc_msg, sizeof st->acc_msg, "%s",
                 r == -1 ? "Le mot de passe actuel est faux."
                         : "Le mot de passe n'a pas pu \xc3\xaatre enregistr\xc3\xa9.");
    }
    pw_clear(st);
    st->pw_busy = 0;
    appwin_invalidate(st->h);
    put_ref(st);
}

static void pw_start(struct settings *st, int remove)
{
    if (st->pw_busy) return;
    if (!remove) {
        if (!st->pw[1].n) {
            st->acc_err = 1;
            snprintf(st->acc_msg, sizeof st->acc_msg, "Tapez le nouveau mot de passe.");
            return;
        }
        if (st->pw[1].n != st->pw[2].n || memcmp(st->pw[1].s, st->pw[2].s, st->pw[1].n)) {
            st->acc_err = 1;
            snprintf(st->acc_msg, sizeof st->acc_msg, "Les deux nouveaux mots de passe ne sont pas les m\xc3\xaames.");
            return;
        }
    }
    struct pw_job *j = kmalloc_zeroed(sizeof *j);
    if (!j) return;
    j->st = st;
    j->remove = remove;
    memcpy(j->old_pw, st->pw[0].s, st->pw[0].n);
    memcpy(j->new_pw, st->pw[1].s, st->pw[1].n);
    st->pw_busy = 1;
    st->acc_msg[0] = 0;
    __atomic_add_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
    if (farfa_thread(pw_main, j, 0) != 0) {
        __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
        memset(j, 0, sizeof *j);
        kfree(j);
        st->pw_busy = 0;
    }
}

static void name_save(struct settings *st)
{
    char n[48];
    uint32_t l = st->name_field.len < sizeof n - 1 ? st->name_field.len : sizeof n - 1;
    memcpy(n, st->name_field.text, l);
    n[l] = 0;
    while (l && n[l - 1] == ' ') n[--l] = 0;
    farfa_set_str("UserName", n);
    st->acc_err = 0;
    snprintf(st->acc_msg, sizeof st->acc_msg, "Nom enregistr\xc3\xa9.");
    wm_mark_dirty();                                   /* the Start menu shows it */
}

/* ------------------------------------------------------- Mises à jour */

/* "farfa-v0.10.2" -> 1002 (0.10.2 = 0 * 1000000 + 10 * 1000 + 2); -1 if none. */
static int64_t vnum(const char *t)
{
    const char *p = t;
    int64_t part[3] = { 0, 0, 0 };
    int k = 0;
    while (*p && (*p < '0' || *p > '9')) p++;
    if (!*p) return -1;
    for (; *p && k < 3; p++) {
        if (*p == '.') { k++; continue; }
        if (*p < '0' || *p > '9') break;
        part[k] = part[k] * 10 + (*p - '0');
    }
    return part[0] * 1000000 + part[1] * 1000 + part[2];
}

/* The value of the first "key": "value" of a JSON text (no escapes kept). */
static int json_str(const char *j, const char *key, char *out, uint32_t cap)
{
    char k[40];
    snprintf(k, sizeof k, "\"%s\"", key);
    const char *p = strstr(j, k);
    if (!p) return 0;
    p += strlen(k);
    while (*p == ' ' || *p == ':' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return 0;
    p++;
    uint32_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = 0;
    return 1;
}

static void shown_version(char *out, uint32_t cap)
{
    const char *r = BUILD_RELEASE;
    if (!strncmp(r, "farfa-v", 7)) r += 7;
    snprintf(out, cap, "%s", r);
}

static void upd_main(void *arg)
{
    struct settings *st = arg;
    struct http_response r;
    char msg[200], tag[48], url[200], date[32];
    int state = 3;
    url[0] = 0;
    int rc = http_get("https://api.github.com/repos/farfadet46/farfaos-64/releases/latest", &r, 512u << 10, 20000);
    if (rc == 0 && r.status == 200 && r.body && json_str((const char *)r.body, "tag_name", tag, sizeof tag)) {
        int64_t have = vnum(BUILD_RELEASE), got = vnum(tag);
        const char *t = !strncmp(tag, "farfa-v", 7) ? tag + 7 : tag;
        if (!json_str((const char *)r.body, "html_url", url, sizeof url)) url[0] = 0;
        if (!json_str((const char *)r.body, "published_at", date, sizeof date)) date[0] = 0;
        if (got > have) {
            state = 2;
            if (strlen(date) >= 10) {
                char d[32];
                int yy = (date[0] - '0') * 1000 + (date[1] - '0') * 100 + (date[2] - '0') * 10 + (date[3] - '0');
                int mm = (date[5] - '0') * 10 + date[6] - '0', dd = (date[8] - '0') * 10 + date[9] - '0';
                app_fmt_date(d, sizeof d, yy, mm, dd);
                snprintf(msg, sizeof msg,
                         "Une nouvelle version est disponible : FarfaOS 64 %s, publi\xc3\xa9" "e le %s.", t, d);
            } else {
                snprintf(msg, sizeof msg, "Une nouvelle version est disponible : FarfaOS 64 %s.", t);
            }
        } else {
            state = 1;
            snprintf(msg, sizeof msg,
                     "FarfaOS 64 est \xc3\xa0 jour (la derni\xc3\xa8re version publi\xc3\xa9" "e est la %s).", t);
        }
    } else if (rc == 0 && r.status == 404) {
        snprintf(msg, sizeof msg,
                 "Aucune version publi\xc3\xa9" "e n'a \xc3\xa9t\xc3\xa9 trouv\xc3\xa9" "e sur GitHub.");
    } else if (rc == 0 && (r.status == 403 || r.status == 429)) {
        snprintf(msg, sizeof msg, "GitHub limite les demandes pour le moment : r\xc3\xa9" "essayez dans une heure.");
    } else if (rc == 0) {
        snprintf(msg, sizeof msg, "GitHub a r\xc3\xa9pondu par une erreur (%d).", r.status);
    } else if (rc == -129 || (r.tls && r.cert)) {      /* -EKEYREJECTED */
        snprintf(msg, sizeof msg,
                 "Le certificat de GitHub a \xc3\xa9t\xc3\xa9 refus\xc3\xa9 : la recherche est annul\xc3\xa9" "e.");
    } else {
        snprintf(msg, sizeof msg, "GitHub ne r\xc3\xa9pond pas : v\xc3\xa9rifiez la connexion \xc3\xa0 Internet "
                                  "(R\xc3\xa9seau et Internet).");
    }
    http_response_free(&r);
    klog(LOG_INFO, "settings", "update check: %d (%s)", state, (const char *)msg);
    memcpy(st->upd_msg, msg, sizeof msg);
    memcpy(st->upd_url, url, sizeof url);
    st->upd_state = state;
    st->upd_busy = 0;
    appwin_invalidate(st->h);
    put_ref(st);
}

int32_t page_update(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    char v[96], d[160];
    shown_version(v, sizeof v);
    snprintf(d, sizeof d, "Version install\xc3\xa9" "e (compilation %u, %s)",
             (unsigned)VERSION_BUILD, VERSION_GIT_HASH);
    {
        char t[64];
        snprintf(t, sizeof t, "FarfaOS 64 %s", v);
        setting_card(c, x, y, w, FI_INFO, t, d, button_w("Rechercher les mises \xc3\xa0 jour") + 20);
    }
    button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2,
             st->upd_busy ? "Recherche\xe2\x80\xa6" : "Rechercher les mises \xc3\xa0 jour", Z_UPD_CHECK, 1,
             !st->upd_busy);
    y += ST_CARD_H + 16;
    if (st->upd_state) {
        uint32_t col = st->upd_state == 3 ? 0xFFFF8A8Au : st->upd_state == 2 ? AW_ACCENT : 0xFF7BD88Fu;
        int lines = app_text_wrap(c, x + 4, y, w - 8, st->upd_msg, 14, 0, col, 20);
        y += lines * 20 + 12;
        if (st->upd_state == 2 && st->upd_url[0]) {
            button(st, c, x + 4, y, "Ouvrir la page de t\xc3\xa9l\xc3\xa9" "chargement", Z_UPD_OPEN, 0, 1);
            y += 48;
        }
    }
    y += 8;
    note(c, x, &y, w, "La recherche demande \xc3\xa0 GitHub (github.com/farfadet46/farfaos-64) la "
                      "derni\xc3\xa8re version publi\xc3\xa9" "e, par une connexion chiffr\xc3\xa9" "e dont "
                      "le certificat est v\xc3\xa9rifi\xc3\xa9. Rien n'est t\xc3\xa9l\xc3\xa9" "charg\xc3\xa9 ni "
                      "install\xc3\xa9 tout seul : la page de la version "
                      "s'ouvre dans le Navigateur, avec l'ISO et l'image disque.");
    return y;
}

/* ------------------------------------------------------------------ Son */

/* Two notes (E5 then A5), each fading out: generated, then played. */
static void chime_main(void *arg)
{
    struct settings *st = arg;
    const uint32_t rate = 48000, n = rate * 7 / 10;
    int16_t *pcm = kmalloc(n * sizeof(int16_t));
    int s = pcm ? farfa_audio_open(rate, 1) : -1;
    if (s >= 0) {
        static const float freq[2] = { 659.25f, 880.0f };
        for (uint32_t i = 0; i < n; i++) pcm[i] = 0;
        for (int k = 0; k < 2; k++) {
            /* a sine by rotation: (c, s) turns by w at each sample */
            float w = 6.2831853f * freq[k] / (float)rate;
            float cw = 1.0f - w * w / 2.0f + w * w * w * w / 24.0f, sw = w - w * w * w / 6.0f;
            float x = 1.0f, y = 0.0f, env = 1.0f;
            uint32_t from = (uint32_t)k * rate * 22 / 100;
            for (uint32_t i = from; i < n; i++) {
                float nx = x * cw - y * sw, ny = x * sw + y * cw;
                float r = 1.5f - 0.5f * (nx * nx + ny * ny);   /* keep the length at 1 */
                x = nx * r; y = ny * r;
                if (i - from < 240) env = (float)(i - from) / 240.0f;   /* 5 ms attack */
                else env *= 0.99985f;
                int32_t v = pcm[i] + (int32_t)(y * env * 9000.0f);
                pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
        }
        uint32_t done = 0;
        while (done < n) {
            int w = farfa_audio_write(s, pcm + done, n - done);
            if (w < 0) break;
            done += (uint32_t)w;
            if (done < n) fs_sleep_ms(20);
        }
        while (farfa_audio_queued(s) > 0) fs_sleep_ms(20);
        farfa_audio_close(s);
    }
    kfree(pcm);
    st->snd_busy = 0;
    appwin_invalidate(st->h);
    put_ref(st);
}

int32_t page_sound(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    struct farfa_audio ai;
    memset(&ai, 0, sizeof ai);
    (void)farfa_audio_info(&ai);
    section(c, x, y, "Sortie");
    y += 30;
    setting_card(c, x, y, w, FI_AUDIO, ai.present ? ai.device : "Aucune carte son",
                 ai.present ? "Haut-parleurs, casque et sortie ligne de la carte son."
                            : "FarfaOS lit le son des cartes Intel HD Audio, celles de presque tous les PC.",
                 ai.present ? button_w("Tester le son") + 20 : 0);
    if (ai.present)
        button_r(st, c, x + w - 18, y + (ST_CARD_H - 32) / 2, st->snd_busy ? "Lecture\xe2\x80\xa6" : "Tester le son",
                 Z_SND_TEST, 1, !st->snd_busy);
    y += ST_CARD_H + 24;

    section(c, x, y, "Volume");
    y += 32;
    {
        char v[16];
        int32_t bx = x + 4, bw = w - 140 > 420 ? 420 : w - 140, step = bw / 10;
        uint32_t vol = ai.volume;
        app_round(c, bx, y + 12, bw, 6, 3, 0xFF3A3A3Au);
        app_round(c, bx, y + 12, (int32_t)((uint64_t)vol * (uint64_t)bw / 100u) > 6
                                  ? (int32_t)((uint64_t)vol * (uint64_t)bw / 100u) : 6, 6, 3,
                  ai.muted ? 0xFF6A6A6Au : AW_ACCENT);
        int32_t kx = bx + (int32_t)((uint64_t)vol * (uint64_t)bw / 100u);
        app_round(c, kx - 8, y + 7, 16, 16, 8, ai.muted ? 0xFF8A8A8Au : AW_TEXT);
        for (int i = 0; i <= 10; i++) zone(st, bx + i * step - step / 2, y, step, 30, Z_VOL + i);
        snprintf(v, sizeof v, "%u %%", vol);
        app_text(c, bx + bw + 20, y + 6, v, 15, AF_BOLD, AW_TEXT);
        y += 48;
    }
    setting_card(c, x, y, w, -1, "Couper le son",
                 "Plus aucun son ne sort, jusqu'\xc3\xa0 ce que vous le remettiez.", 70);
    toggle_r(st, c, x + w - 18, y, (int)ai.muted, Z_MUTE);
    y += ST_CARD_H + 12;
    note(c, x, &y, w, "Le Lecteur lit les fichiers WAV : double-cliquez dessus dans l'Explorateur.");
    return y;
}

static void set_volume(uint32_t vol, int muted)
{
    (void)farfa_sys_set(SYSSET_VOLUME, (int64_t)((vol > 100 ? 100 : vol) | (muted ? 0x100u : 0u)));
}

/* ------------------------------------------------------------ Formats */

static const char *const clock_l[] = { "24 heures (14:05)", "12 heures (2:05 PM)" };

int32_t region_part(struct settings *st, app_canvas_t *c, int32_t x, int32_t y, int32_t w)
{
    section(c, x, y, "Formats");
    y += 30;
    setting_card(c, x, y, w, -1, "Heure",
                 "Dans la barre des t\xc3\xa2" "ches, l'Explorateur et l'\xc3\xa9" "cran de verrouillage.", 0);
    y += ST_CARD_H + 8;
    y += choices(st, c, x + 4, y, w - 8, clock_l, 2, aw_prefs.clock_24h ? 0 : 1, Z_CLOCK) + 16;

    setting_card(c, x, y, w, -1, "Date", "Exemple avec la date d'aujourd'hui.", 0);
    y += ST_CARD_H + 8;
    struct datetime dt;
    time_to_datetime(time_now_local(), 0, &dt);
    int keep = aw_prefs.date_fmt;
    for (int i = 0; i < AW_DATE_COUNT; i++) {
        char t[40];
        aw_prefs.date_fmt = i;
        app_fmt_date(t, sizeof t, dt.year, dt.month, dt.day);
        aw_prefs.date_fmt = keep;
        radio(st, c, x, y, w, t, keep == i, Z_DATE + i);
        y += 38;
    }
    return y + 12;
}

/* --------------------------------------------------------------- input */

int pages_click(struct settings *st, int id)
{
    if (id >= Z_MS_SPEED && id < Z_MS_SPEED + 5) { apply("MouseSpeed", speeds[id - Z_MS_SPEED]); return 1; }
    if (id == Z_MS_SWAP) { apply("MouseLeftHanded", farfa_get_dword("MouseLeftHanded", 0) ? 0 : 1); return 1; }
    if (id >= Z_MS_DBL && id < Z_MS_DBL + 3) { apply("DoubleClickMs", dbls[id - Z_MS_DBL]); return 1; }
    if (id == Z_MS_TEST) {
        uint64_t now = app_now_ms();
        if (st->dbl_last_ms && now - st->dbl_last_ms < app_dblclick_ms()) {
            st->dbl_ok = !st->dbl_ok;
            st->dbl_last_ms = 0;
        } else {
            st->dbl_last_ms = now;
        }
        return 1;
    }
    if (id >= Z_CUR && id < Z_CUR + 3) { apply("CursorSize", cursors[id - Z_CUR]); return 1; }
    if (id >= Z_SAVER && id < Z_SAVER + 6) { apply("ScreenSaverMin", savers[id - Z_SAVER]); return 1; }
    if (id >= Z_OFF && id < Z_OFF + 6) { apply("ScreenOffMin", offs[id - Z_OFF]); return 1; }
    if (id == Z_RES_AUTO) { set_resolution(st, 0, 0); return 1; }
    if (id >= Z_RES && id < Z_RES + ST_MODES) {
        int i = id - Z_RES;
        if (i < st->nmodes) set_resolution(st, st->modes[i].width, st->modes[i].height);
        return 1;
    }
    if (id == Z_HC) { apply("HighContrast", aw_prefs.contrast ? 0 : 1); return 1; }
    if (id >= Z_CLOCK && id < Z_CLOCK + 2) { apply("Clock24h", id == Z_CLOCK ? 1 : 0); return 1; }
    if (id >= Z_DATE && id < Z_DATE + AW_DATE_COUNT) { apply("DateFormat", (uint32_t)(id - Z_DATE)); return 1; }
    if (id == Z_UNAME) { st->name_field.focused = 1; st->pw_focus = 0; return 1; }
    if (id == Z_UNAME_SAVE) { name_save(st); return 1; }
    if (id >= Z_UCOL && id < Z_UCOL + FARFA_ACCENTS) {
        farfa_set_dword("UserColor", farfa_accents[id - Z_UCOL]);
        wm_mark_dirty();
        return 1;
    }
    if (id == Z_PW_OLD || id == Z_PW_NEW || id == Z_PW_NEW2) {
        st->pw_focus = id - Z_PW_OLD + 1;
        st->name_field.focused = 0;
        return 1;
    }
    if (id == Z_PW_SAVE) { pw_start(st, 0); return 1; }
    if (id == Z_PW_DEL) { pw_start(st, 1); return 1; }
    if (id == Z_LOCK_NOW) { (void)farfa_sys_set(SYSSET_LOCK, 0); return 1; }
    if (id == Z_UPD_CHECK) {
        if (st->upd_busy) return 1;
        st->upd_busy = 1;
        __atomic_add_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
        if (farfa_thread(upd_main, st, 0) != 0) {
            __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
            st->upd_busy = 0;
        }
        return 1;
    }
    if (id == Z_UPD_OPEN) { if (st->upd_url[0]) browser_open(st->upd_url); return 1; }
    if (id >= Z_VOL && id <= Z_VOL + 10) {
        set_volume((uint32_t)(id - Z_VOL) * 10u, 0);
        return 1;
    }
    if (id == Z_MUTE) {
        struct farfa_audio ai;
        memset(&ai, 0, sizeof ai);
        (void)farfa_audio_info(&ai);
        set_volume(ai.volume, !ai.muted);
        return 1;
    }
    if (id == Z_SND_TEST) {
        if (st->snd_busy) return 1;
        st->snd_busy = 1;
        __atomic_add_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
        if (farfa_thread(chime_main, st, 0) != 0) {
            __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL);
            st->snd_busy = 0;
        }
        return 1;
    }
    return 0;
}

int pages_key(struct settings *st, const appkey_t *k)
{
    if (st->name_field.focused) {
        if (k->code == AK_ESC) { st->name_field.focused = 0; return 1; }
        int r = app_field_key(&st->name_field, k);
        if (r == 2) { name_save(st); st->name_field.focused = 0; }
        if (r) appwin_invalidate(st->h);
        return r != 0 || k->code == AK_CHAR;
    }
    if (st->pw_focus) {
        struct pw_field *f = &st->pw[st->pw_focus - 1];
        if (k->code == AK_ESC) { st->pw_focus = 0; }
        else if (k->code == AK_TAB) {
            st->pw_focus = st->pw_focus % 3 + 1;
            if (!st->has_pw && st->pw_focus == 1) st->pw_focus = 2;
        }
        else if (k->code == AK_ENTER) { st->pw_focus = 0; pw_start(st, 0); }
        else if (k->code == AK_BACKSPACE) {
            while (f->n && ((uint8_t)f->s[f->n - 1] & 0xC0) == 0x80) f->n--;
            if (f->n) f->n--;
            f->s[f->n] = 0;
        } else if (k->code == AK_CHAR) {
            char u[4];
            uint32_t n = app_key_utf8(k->ch, u);
            if (n && f->n + n < PW_FIELD_MAX) { memcpy(f->s + f->n, u, n); f->n += n; f->s[f->n] = 0; }
        } else {
            return 0;
        }
        appwin_invalidate(st->h);
        return 1;
    }
    return 0;
}
