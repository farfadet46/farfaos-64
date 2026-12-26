/* ============================================================================
 * assoc.c -- which application opens which sort of file (assoc.h)
 *
 * Built into the desktop and into the applications (libfarfa): the table is
 * read the same way everywhere, and the registry holds the choices.
 * ============================================================================ */

#include "desktop/assoc.h"
#include "desktop/appwin.h"
#include "desktop/farfa_icons.h"
#include "desktop/farfa_settings.h"
#include "desktop/lua_host.h"
#include "kernel/fs/vfs.h"
#include "libc/string.h"

#define B(a) (uint16_t)(1u << (a))
#define SHOWN B(ASSOC_EXPLORATEUR)
#define TEXT  (B(ASSOC_BLOCNOTES) | B(ASSOC_NAVIGATEUR) | SHOWN)
#define PIC   (B(ASSOC_VISIONNEUSE) | B(ASSOC_NAVIGATEUR) | SHOWN)

const struct assoc_app_info assoc_apps[ASSOC_APP_COUNT] = {
    [ASSOC_NONE]        = { "",            "Aucune",                 "",                                   -1 },
    [ASSOC_BLOCNOTES]   = { "blocnotes",   "Bloc-notes",             "Lire et modifier du texte",          FI_DOC },
    [ASSOC_NAVIGATEUR]  = { "navigateur",  "Navigateur",             "Pages web, texte et images",         FI_WEB },
    [ASSOC_VISIONNEUSE] = { "visionneuse", "Visionneuse d'images",   "Regarder les images",                FI_IMAGE },
    [ASSOC_LECTEUR]     = { "lecteur",     "Lecteur",                "Sons et vid\xc3\xa9os",              FI_VIDEO },
    [ASSOC_ATELIER]     = { "atelier",     "Atelier Lua",            "\xc3\x89" "crire et lancer du Lua",  FI_LUA },
    [ASSOC_MESAPPS]     = { "mesapps",     "Mes applications",       "Installer les paquets",              FI_LUAAPP },
    [ASSOC_TERMINAL]    = { "terminal",    "Invite de commandes",    "Lancer les programmes (Linux aussi)",
                            FI_TERMINAL },
    [ASSOC_EXPLORATEUR] = { "explorateur", "Explorateur de fichiers", "Montrer le fichier dans son dossier",
                            FI_FOLDER },
};

const struct assoc_type assoc_types[] = {
    { "txt",  "Document texte",                FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "md",   "Document Markdown",             FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "log",  "Journal",                       FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "ini",  "Param\xc3\xa8tres de configuration", FI_DOC, ASSOC_BLOCNOTES, TEXT },
    { "cfg",  "Fichier de configuration",      FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "conf", "Fichier de configuration",      FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "json", "Donn\xc3\xa9" "es JSON",         FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "xml",  "Document XML",                  FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "csv",  "Tableau CSV",                   FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "c",    "Source C",                      FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "h",    "En-t\xc3\xaate C",              FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "asm",  "Source assembleur",             FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "py",   "Script Python",                 FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "sh",   "Script shell",                  FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "bat",  "Fichier de commandes",          FI_DOC,   ASSOC_BLOCNOTES,   TEXT },
    { "htm",  "Page web",                      FI_WEB,   ASSOC_NAVIGATEUR,  TEXT },
    { "html", "Page web",                      FI_WEB,   ASSOC_NAVIGATEUR,  TEXT },
    { "xhtml", "Page web XHTML",               FI_WEB,   ASSOC_NAVIGATEUR,  TEXT },
    { "png",  "Image PNG",                     FI_IMAGE, ASSOC_VISIONNEUSE, PIC },
    { "jpg",  "Image JPEG",                    FI_IMAGE, ASSOC_VISIONNEUSE, PIC },
    { "jpeg", "Image JPEG",                    FI_IMAGE, ASSOC_VISIONNEUSE, PIC },
    { "bmp",  "Image BMP",                     FI_IMAGE, ASSOC_VISIONNEUSE, PIC },
    { "gif",  "Image GIF",                     FI_IMAGE, ASSOC_VISIONNEUSE, PIC },
    { "tga",  "Image TGA",                     FI_IMAGE, ASSOC_VISIONNEUSE, B(ASSOC_VISIONNEUSE) | SHOWN },
    { "wav",  "Son WAV",                       FI_AUDIO, ASSOC_LECTEUR,     B(ASSOC_LECTEUR) | SHOWN },
    { "m4a",  "Son AAC",                       FI_AUDIO, ASSOC_LECTEUR,     B(ASSOC_LECTEUR) | SHOWN },
    { "mp4",  "Vid\xc3\xa9o MP4",              FI_VIDEO, ASSOC_LECTEUR,     B(ASSOC_LECTEUR) | SHOWN },
    { "m4v",  "Vid\xc3\xa9o MP4",              FI_VIDEO, ASSOC_LECTEUR,     B(ASSOC_LECTEUR) | SHOWN },
    { "mov",  "Vid\xc3\xa9o QuickTime",        FI_VIDEO, ASSOC_LECTEUR,     B(ASSOC_LECTEUR) | SHOWN },
    { "lua",  "Programme Lua",                 FI_LUA,   ASSOC_ATELIER,
      B(ASSOC_ATELIER) | B(ASSOC_BLOCNOTES) | SHOWN },
    { "fapp", "Paquet d'application",          FI_LUAAPP, ASSOC_MESAPPS,    B(ASSOC_MESAPPS) | SHOWN },
    { "exe",  "Application",                   FI_APPS,  ASSOC_TERMINAL,    B(ASSOC_TERMINAL) | SHOWN },
    { "",     "Programme (Linux, sans extension)", FI_TERMINAL, ASSOC_TERMINAL, B(ASSOC_TERMINAL) | SHOWN },
};
const int assoc_ntypes = (int)(sizeof assoc_types / sizeof assoc_types[0]);

/* ---- types --------------------------------------------------------------- */

static int lower_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        if (x != *b) return 0;
        a++; b++;
    }
    return !*a && !*b;
}

static int looks_like_program(const char *path)
{
    uint8_t h[4];
    struct vfs_node *f = vfs_open(path, VFS_O_READ);
    int ok = 0;
    if (!f) return 0;
    if (vfs_read(f, 0, sizeof h, h) == (int)sizeof h)
        ok = h[0] == 0x7F && h[1] == 'E' && h[2] == 'L' && h[3] == 'F';
    vfs_close(f);
    return ok;
}

int assoc_type_of(const char *path)
{
    const char *base = path, *dot = NULL;
    if (!path) return -1;
    for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    for (const char *p = base; *p; p++) if (*p == '.') dot = p;
    if (dot && dot != base) {
        for (int i = 0; i < assoc_ntypes; i++)
            if (assoc_types[i].ext[0] && lower_eq(dot + 1, assoc_types[i].ext)) return i;
        return -1;
    }
    if (looks_like_program(path))
        for (int i = 0; i < assoc_ntypes; i++)
            if (!assoc_types[i].ext[0]) return i;
    return -1;
}

/* ---- choices ------------------------------------------------------------- */

static void key_of(int type, char *k, uint32_t cap)
{
    k[0] = 0;
    strlcpy(k, "Ouvrir_", cap);
    strlcat(k, assoc_types[type].ext[0] ? assoc_types[type].ext : "programme", cap);
}

/* What the first Paramètres page kept, for a whole kind of file. */
static const char *legacy_key(int type)
{
    const struct assoc_type *t = &assoc_types[type];
    if (t->icon == FI_IMAGE) return "DefautImage";
    if (t->icon == FI_WEB) return "DefautHtml";
    if (t->icon == FI_DOC) return "DefautTexte";
    return NULL;
}

static int app_by_id(const char *v)
{
    for (int a = 1; a < ASSOC_APP_COUNT; a++)
        if (!strcmp(v, assoc_apps[a].id)) return a;
    return ASSOC_NONE;
}

static int chosen(int type)
{
    char k[32], v[24];
    const char *lk;
    int a;
    key_of(type, k, sizeof k);
    v[0] = 0;
    if (farfa_get_str(k, v, sizeof v) && v[0]) {
        a = app_by_id(v);
        if (a && (assoc_types[type].can & B(a))) return a;
    }
    lk = legacy_key(type);
    v[0] = 0;
    if (lk && farfa_get_str(lk, v, sizeof v) && v[0]) {
        a = app_by_id(v);
        if (a && (assoc_types[type].can & B(a))) return a;
    }
    return ASSOC_NONE;
}

int assoc_get(int type)
{
    int a;
    if (type < 0 || type >= assoc_ntypes) return ASSOC_NONE;
    a = chosen(type);
    return a ? a : assoc_types[type].stock;
}

int assoc_is_chosen(int type)
{
    if (type < 0 || type >= assoc_ntypes) return 0;
    return chosen(type) != ASSOC_NONE && chosen(type) != assoc_types[type].stock;
}

void assoc_set(int type, int app)
{
    char k[32];
    if (type < 0 || type >= assoc_ntypes || app <= 0 || app >= ASSOC_APP_COUNT) return;
    if (!(assoc_types[type].can & B(app))) return;
    key_of(type, k, sizeof k);
    farfa_set_str(k, assoc_apps[app].id);
}

void assoc_reset_all(void)
{
    char k[32];
    for (int i = 0; i < assoc_ntypes; i++) {
        key_of(i, k, sizeof k);
        farfa_set_str(k, "");
    }
    farfa_set_str("DefautTexte", "");
    farfa_set_str("DefautImage", "");
    farfa_set_str("DefautHtml", "");
}

int assoc_app_types(int app, int *now_default)
{
    int n = 0, d = 0;
    for (int i = 0; i < assoc_ntypes; i++) {
        if (!(assoc_types[i].can & B(app))) continue;
        n++;
        if (assoc_get(i) == app) d++;
    }
    if (now_default) *now_default = d;
    return n;
}

void assoc_set_app_default(int app)
{
    for (int i = 0; i < assoc_ntypes; i++)
        if (assoc_types[i].can & B(app)) assoc_set(i, app);
}

/* ---- opening ------------------------------------------------------------- */

int assoc_open_with(const char *path, int app)
{
    char url[300];
    switch (app) {
    case ASSOC_BLOCNOTES:   notepad_open(path); return 0;
    case ASSOC_VISIONNEUSE: imageview_open(path); return 0;
    case ASSOC_LECTEUR:     player_open(path); return 0;
    case ASSOC_ATELIER:     atelier_open(path); return 0;
    case ASSOC_MESAPPS:     fapp_open_file(path); return 0;
    case ASSOC_TERMINAL:    run_in_terminal(path); return 0;
    case ASSOC_NAVIGATEUR:
        if (strlen(path) + 6 > sizeof url) return -1;
        strlcpy(url, "file:", sizeof url);
        strlcat(url, path, sizeof url);
        browser_open(url);
        return 0;
    default:
        return -1;
    }
}
