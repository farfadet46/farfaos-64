/* ============================================================================
 * lock_screen.h -- the session lock, the screen saver and the screen going
 * off (Paramètres > Écran et veille, Comptes).
 *
 * The compositor asks lock_frame() at each turn of its loop: while the
 * screen is locked, shows the screen saver or is off, this module draws the
 * whole screen and the desktop gets no mouse event; input_dispatch hands it
 * every key first (lock_take_key). The password is kept as an Argon2i hash
 * (kernel/auth.h) in the settings store, never readable by a program.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

struct key_event;

/* Screen saver and screen off after this many idle minutes (0: never). */
void lock_set_idle(uint32_t saver_min, uint32_t off_min);
/* Desktop start: locked from the start when a password is set. */
void lock_session_start(void);
/* Lock now (Win+L, Démarrer, Paramètres); -1 when no password is set. */
int  lock_now(void);
int  lock_has_password(void);
/* Change the password: old must match the one set (any when none is);
 * new_pw "" removes it. 0, -1 wrong old password, -2 refused (too long,
 * hashing failed). Hashes in the calling thread (about a second). */
int  lock_set_password(const char *old_pw, const char *new_pw);

/* The compositor, each turn once the desktop has shown its first frame:
 * 1 when this module owns the screen (the desktop must not be drawn, nor get
 * the mouse); activity: the mouse moved or a button changed. */
int  lock_frame(int32_t mx, int32_t my, uint8_t buttons, int activity);
/* Every key, before the desktop sees it: 1 if this module took it. */
int  lock_take_key(const struct key_event *ev);
