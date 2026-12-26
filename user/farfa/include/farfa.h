/* ============================================================================
 * farfa.h -- libfarfa, what an application program has besides the kernel
 * names it was written with (kmalloc, vfs_open, wm_create_window...).
 * ============================================================================ */
#pragma once

#include "kernel/types.h"
#include "desktop/farfa_abi.h"

/* The application's own start: open its window(s), then return. libfarfa
 * then runs the windows until the last one is gone (or farfa_quit). */
int  farfa_app_main(int argc, char **argv);
void farfa_quit(int code);

/* A thread with a stack of at least 256 KiB. 0, or -1. */
int  farfa_thread(void (*entry)(void *), void *arg, uint32_t stack_size);

/* Started again while running (a single-window application): arg is what the
 * new start asked for (a page number), or -1. */
void farfa_on_open(void (*fn)(int arg));
/* The accent colour or the text size changed (after farfa_ui(1) is current). */
void farfa_on_ui(void (*fn)(void));

const struct farfa_ui *farfa_ui(int refresh);

/* Start another application (FAPP_*) on a file, or none. pid, or -1. */
int  farfa_open_app(int app, const char *path);

/* A notification: a card at the bottom right, then the notification centre.
 * icon: FI_*; open: the file (or folder) a click opens, or NULL. For a program
 * that is not FarfaOS's own, app is its name whatever is given and open is
 * ignored; one a second at most. 0, or -1. */
int  farfa_notify(int icon, const char *app, const char *title, const char *text, const char *open, int folder);

int  farfa_proc_list(struct farfa_proc *out, int max);
int  farfa_proc_kill(uint32_t pid);
int  farfa_sys_stats(struct farfa_sys *out);
int  farfa_win_list(struct farfa_win_entry *out, int max);
int  farfa_win_close(int handle, uint32_t gen);
int  farfa_win_switch(int handle, uint32_t gen);

/* Paramètres: a change to the machine (SYSSET_*), and the network test. */
int  farfa_sys_set(int what, int64_t value);
int  farfa_net_test(const char *host, uint16_t port, uint32_t timeout_ms);

/* Paramètres: the accent colour and the text size, for the whole desktop. */
int  farfa_ui_set(uint32_t accent, int text_scale);
/* Paramètres > Écran et veille: the firmware's display modes (count), and
 * the resolution of the next start in boot.conf (0, 0: automatic): 0, -2 no
 * boot.conf found, -3 it could not be written. */
int  farfa_display_modes(struct farfa_mode *out, int max);
int  farfa_boot_resolution(uint32_t w, uint32_t h);
/* Paramètres > Comptes: change the password (new "" removes it): 0, -1 the
 * old one is wrong, -2 refused. Both NULL: 1 if a password is set. */
int  farfa_password(const char *old_pw, const char *new_pw);
/* Sound: a stream at `rate` Hz, 1 or 2 channels (-1: no sound card). Write
 * 16-bit samples (interleaved when stereo): the frames taken, fewer when the
 * stream's second of sound is full (write the rest later). queued: frames
 * (48 kHz) still to be heard. The stream closes with the program. */
int  farfa_audio_open(uint32_t rate, uint32_t channels);
int  farfa_audio_write(int s, const int16_t *pcm, uint32_t frames);
int  farfa_audio_queued(int s);
int  farfa_audio_flush(int s);
int  farfa_audio_close(int s);
int  farfa_audio_info(struct farfa_audio *out);
