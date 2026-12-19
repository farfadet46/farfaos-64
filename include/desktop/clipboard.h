/* ============================================================================
 * clipboard.h -- FarfaOS clipboard (text, UTF-8), shared by every app
 *
 * Ctrl+C / Ctrl+X put text here, Ctrl+V takes it: in the text fields of the
 * FarfaOS apps, the browser page, the Explorer ("Copier le chemin d'accès")
 * and the terminal (paste). Any thread; at most CLIPBOARD_MAX bytes.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

#define CLIPBOARD_MAX (1024u * 1024u)

/* Replace the text (cut to CLIPBOARD_MAX). 0, or -1 when out of memory. */
int      clipboard_set_text(const char *s, uint32_t len);
/* Copy the text into out (NUL-terminated, at most cap - 1 bytes, whole UTF-8
 * characters). Returns the full length held. */
uint32_t clipboard_get_text(char *out, uint32_t cap);
uint32_t clipboard_text_len(void);
/* Empty it (and free what it held). */
void     clipboard_clear(void);
/* Bumped at each change. */
uint32_t clipboard_seq(void);
