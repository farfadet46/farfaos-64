/* ============================================================================
 * lua_host.h -- applications written in Lua (FarfaOS 64)
 *
 * A Lua program is an application like the others: it opens windows with
 * fenetre.ouvrir() and FarfaOS calls its functions (f:dessiner, f:souris,
 * f:clavier, f:animer, f:fermeture...). The API names are French and follow
 * FarfaOS 2's (see docs/guides/creer-une-application.md).
 *
 * Each program has its own Lua state and its own kernel thread (with a big
 * stack). The compositor hands it each event and waits for it, at most a
 * few seconds: a program stuck in an endless loop is stopped with a clear
 * message instead of freezing the desktop, and a Lua error stops only that
 * program. Programs never touch memory outside their Lua state.
 *
 * Packages: a ".fapp" file holds one program and its description (the
 * FarfaOS 2 format, version 2 = Lua). Installed applications live in
 * C:\Programmes, one package per application, listed by « Mes applications ».
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Where print(), errors and the end of a program go (the Atelier's
 * console). Called from the program's thread: keep them short. */
typedef struct lua_sink {
    void (*print)(void *ctx, const char *s, uint32_t n);
    void (*error)(void *ctx, const char *msg, int line);   /* line 0: unknown */
    void (*ended)(void *ctx);
    void *ctx;
} lua_sink_t;

/* Start a program (UTF-8 source). name: shown in titles and messages.
 * app_id: the folder of its data (fichier "donnees"), "" for none.
 * sink: NULL for an installed application (errors in a message window).
 * Returns a handle > 0, or a negative value (err filled, in French). */
int  lua_app_start(const char *name, const char *app_id, const char *src, uint32_t len,
                   const lua_sink_t *sink, char *err, uint32_t errcap);
/* Stop it (its windows close); the sink gets ended(). */
void lua_app_stop(int handle);
/* No more calls to its sink (the Atelier closed); it keeps running. */
void lua_app_detach(int handle);
int  lua_app_running(int handle);
int  lua_app_count(void);

/* Syntax check: 0 if correct, otherwise the message (French) and its line. */
int  lua_check(const char *src, uint32_t len, char *err, uint32_t errcap, int *line);

/* ---- the manifest: « -- @cle: valeur » lines at the top of a program ---- */
struct lua_manifest {
    char id[32], name[48], version[16], author[48], cat[16], desc[256], icon[128];
};
/* Fills m (defaults for missing lines); 0 if @nom and @id are there. */
int  lua_manifest_parse(const char *src, uint32_t len, struct lua_manifest *m);
/* A valid id: 1-31 characters, a-z 0-9 and '-'. */
int  lua_id_valid(const char *id);

/* ---- .fapp packages ---- */
#define FAPP_HDR 512
struct fapp_info {
    struct lua_manifest m;
    uint32_t fmt;                 /* 1: ELF (FarfaOS 2, not runnable here), 2: Lua, 3: C (kit) */
    uint32_t api, vnum;
    uint32_t icon_off, icon_len, code_off, code_len;
};
/* Build a Lua package in memory (kmalloc'd *out). icon: PNG or JPEG, or NULL. */
int  fapp_build(const struct lua_manifest *m, const char *code, uint32_t len,
                const uint8_t *icon, uint32_t icon_len, uint8_t **out, uint32_t *out_len,
                char *err, uint32_t errcap);
/* Check a package in memory; 0 and *info if it is a valid FarfaOS package. */
int  fapp_parse(const uint8_t *p, uint32_t n, struct fapp_info *info, char *err, uint32_t errcap);
/* Read a whole file (kmalloc'd, NUL added); NULL on error. */
uint8_t *lua_read_file(const char *path, uint32_t *len, uint32_t max);
/* Write a whole file (created or replaced); 0 on success. */
int  lua_write_file(const char *path, const void *data, uint32_t len);
/* Run a package file. 0, or -1 with err filled. */
int  fapp_run_file(const char *path, char *err, uint32_t errcap);
/* Copy a package into C:\Programmes (replacing an older version of the same
 * application). 0, or -1 with err filled. */
int  fapp_install(const char *path, char *err, uint32_t errcap);
#define FAPP_DIR "C:\\Programmes"

/* ---- the apps ---- */
void atelier_open(const char *path);      /* Atelier Lua (the Bloc-notes in Lua mode) */
void mesapps_open(void);                  /* Mes applications */
void fapp_open_file(const char *path);    /* double-click on a .fapp: ask, then install */

/* Data folder of an application: C:\Users\Default\AppData\<id>. */
void lua_data_dir(const char *app_id, char *out, uint32_t cap);
