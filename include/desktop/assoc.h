/* ============================================================================
 * assoc.h -- which application opens which sort of file (src/desktop/assoc.c)
 *
 * One table for the whole system: the desktop (Démarrer), the Explorateur and
 * Paramètres > Applications > Applications par défaut all read it. Each type
 * is an extension (".txt") or, for programs without one, the "programme"
 * type. The choice is kept in the registry (HKLM\SOFTWARE\FarfaOS\Settings,
 * "Ouvrir_<ext>"); without one, the type's own default applies.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

enum assoc_app {
    ASSOC_NONE = 0,
    ASSOC_BLOCNOTES, ASSOC_NAVIGATEUR, ASSOC_VISIONNEUSE, ASSOC_LECTEUR, ASSOC_ATELIER,
    ASSOC_MESAPPS, ASSOC_TERMINAL, ASSOC_EXPLORATEUR,
    ASSOC_APP_COUNT
};

struct assoc_app_info {
    const char *id;       /* registry value */
    const char *name;     /* shown */
    const char *desc;     /* one line, shown under the name */
    int         icon;     /* FI_* */
};

struct assoc_type {
    const char *ext;      /* lower case, without the dot; "" for a program without one */
    const char *desc;     /* "Document texte" */
    int         icon;     /* FI_* */
    uint8_t     stock;    /* enum assoc_app: the default without a choice */
    uint16_t    can;      /* 1 << enum assoc_app: the applications that can open it */
};

extern const struct assoc_app_info assoc_apps[ASSOC_APP_COUNT];
extern const struct assoc_type assoc_types[];
extern const int assoc_ntypes;

/* The type of a file, by its extension (a file without one: by its first
 * bytes, a program if it is ELF), or -1. */
int  assoc_type_of(const char *path);
/* The application chosen for a type (its default when none is). */
int  assoc_get(int type);
/* 1 when the type follows a choice made in Paramètres. */
int  assoc_is_chosen(int type);
void assoc_set(int type, int app);
/* Every type back to its default. */
void assoc_reset_all(void);
/* How many types an application can open, and how many it opens now. */
int  assoc_app_types(int app, int *now_default);
/* Make an application the default of every type it can open. */
void assoc_set_app_default(int app);

/* Open a file with an application. 0, or -1 when the application cannot
 * (ASSOC_NONE, or ASSOC_EXPLORATEUR: the caller shows the file in its folder). */
int  assoc_open_with(const char *path, int app);

/* Run a program in the Invite de commandes (opened if need be). */
void run_in_terminal(const char *path);
