/* ============================================================================
 * fileops.h -- FarfaOS file operations for the Explorer
 *
 * Copy and move (files and whole folders), delete, and the Corbeille
 * (C:\Recycle): a deleted item is moved there under a free name, and its
 * original path is written to C:\Recycle\$corbeille.txt so it can be put back.
 * Every function may take long on a big folder: the Explorer calls them on a
 * worker thread. Paths are full paths ("C:\Users\Default\Documents\a.txt").
 * Return values: 0, or a negative error (-ENOENT, -EEXIST, -EINVAL, -EIO...).
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

#define FO_RECYCLE      "C:\\Recycle"
#define FO_RECYCLE_IDX  "C:\\Recycle\\$corbeille.txt"
#define FO_PATH_MAX     512

/* Progress counters a worker updates (read by the window, no lock needed). */
typedef struct {
    volatile uint32_t items;      /* files and folders done */
    volatile uint64_t bytes;      /* bytes copied */
    volatile int      cancel;     /* set by the window: stop at the next file */
} fo_progress_t;

/* "dir" + "\" + "name" into out (FO_PATH_MAX). -EINVAL if too long. */
int fo_join(const char *dir, const char *name, char *out);
/* The last component of a path, and its parent ("C:\a\b" -> "C:\a", "C:\a" -> "C:\"). */
const char *fo_base(const char *path);
void fo_parent(const char *path, char *out);
/* 1 if `inner` is `outer` or inside it (case-insensitive). */
int fo_is_inside(const char *inner, const char *outer);
/* 1 if the path exists. */
int fo_exists(const char *path);
/* A name in `dir` that is not taken: "name", else "name (2).ext", "name (3).ext"...
 * With copy_suffix: "name - Copie.ext", then "name - Copie (2).ext". */
int fo_free_name(const char *dir, const char *name, int copy_suffix, char *out_name);

/* Copy `src` (file or folder) into the folder `dst_dir`, under a free name
 * (a copy into the same folder becomes "x - Copie"). The name made goes to
 * made_name (VFS name size) when not NULL. */
int fo_copy_into(const char *src, const char *dst_dir, char *made_name, fo_progress_t *pr);
/* Move `src` into `dst_dir` (a rename on the same drive, else copy + delete). */
int fo_move_into(const char *src, const char *dst_dir, fo_progress_t *pr);
/* Delete a file, or a folder and all it holds. */
int fo_delete(const char *path, fo_progress_t *pr);
/* Rename in place: `new_name` is a name, not a path. */
int fo_rename(const char *path, const char *new_name);
/* Make "Nouveau dossier" (or a free variant) in dir; its name to out_name. */
int fo_new_folder(const char *dir, char *out_name);
/* Make a file in dir named `name` (or a free variant) holding `content`
 * (NULL: empty); its name to out_name. */
int fo_new_file(const char *dir, const char *name, const char *content, char *out_name);
/* The same with any bytes (a download): written in 1 MiB pieces. */
int fo_new_file_bytes(const char *dir, const char *name, const void *data, uint32_t n, char *out_name);
/* 1 if a name can be a file name (not empty, no \ / : * ? " < > |, not . or ..). */
int fo_valid_name(const char *name);

/* ---- Corbeille ---- */
/* Move `path` to the Corbeille. Items on another drive than C: are deleted
 * (the caller asks first). */
int fo_recycle(const char *path, fo_progress_t *pr);
/* Put back the item `name` (a name inside C:\Recycle) where it came from. */
int fo_restore(const char *name, fo_progress_t *pr);
/* Delete everything in the Corbeille. */
int fo_empty_recycle(fo_progress_t *pr);
/* The original path of a Corbeille item into out, 0 if known. */
int fo_recycle_origin(const char *name, char *out, uint32_t cap);
/* A counter that moves after every change made by these functions (the
 * desktop re-reads its folder when it does). */
uint32_t fo_change_seq(void);

/* 1 if the Corbeille holds anything (reads it). */
int fo_recycle_has_items(void);
/* The same, from what the last operation left (cheap: for drawing). */
int fo_recycle_full_cached(void);

/* The name shown for a volume label: X: is the "BLACKBOX" partition, where
 * the system keeps its logs and crash reports; FarfaOS shows it as
 * "Journaux système". */
const char *fo_volume_label_shown(const char *label);
