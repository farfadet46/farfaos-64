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
