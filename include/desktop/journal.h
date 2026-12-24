/* ============================================================================
 * journal.h -- the Journal du système: the kernel's log in a window.
 *
 * A window of the desktop itself, not a program: it opens even when no
 * program can start (Ctrl+Maj+J, or by itself when an application stops
 * before showing its window), so what went wrong can be read, photographed
 * or saved to a USB stick.
 * ============================================================================ */
#pragma once

/* Open the journal (or bring it to the front). headline: a sentence shown
 * above the log (NULL: none). From the compositor's thread. */
void journal_open(const char *headline);

/* From any thread: open the journal with this headline at the compositor's
 * next turn (journal_poll). */
void journal_request(const char *headline);
void journal_poll(void);
