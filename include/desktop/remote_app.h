/* remote_app.h -- the FarfaOS applications as programs: the kernel side.
 * See include/desktop/farfa_abi.h and src/desktop/remote_app.c. */
#pragma once

#include "kernel/types.h"

struct task;
struct ra_proc;

void remote_app_init(void);
/* SSDT_NtFarfaUser (src/kernel/nt/nt_farfa.c). */
int remote_app_dispatch(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
/* The compositor, between two frames: window requests, ended programs. */
void remote_app_service(void);
/* A task ends (task_death_teardown): its windows and files go. */
void remote_app_task_dead(struct task *t);
/* Accent colour or text size changed: every program hears of it. */
void remote_app_ui_changed(void);

/* Start an application (FAPP_*), with a file to open or NULL. Returns the
 * new process's pid, or -1. Any thread. */
int farfa_app_launch(int app, const char *path);
/* Show the first window of program `pid` (a second start of a single-window
 * application), and send it FEV_OPEN with `arg` (>= 0). 0, or -1 if it has
 * no window. Any thread: the compositor does it at its next frame. */
int remote_app_focus_pid(uint32_t pid, int arg);
/* The calling program is one of C:\FarfaOS\Apps\: it may change settings. */
int farfa_app_trusted(void);
/* 1 if the program pid has a window on the desktop. */
int remote_app_pid_has_window(uint32_t pid);
/* Each compositor turn: applications that end without a window (app_launch.c). */
void app_launch_watch(void);
/* The program inside a format-3 (.fapp, C) package: 0 and its place, or -1. */
int native_program(const uint8_t *p, uint32_t n, uint32_t *off, uint32_t *len);
/* Run fn(payload) in the compositor's thread and wait (kernel work that may
 * start kernel threads, which must not belong to the calling program). The
 * payload (at most REMOTE_CALL_PAYLOAD bytes) is copied there and back. */
#define REMOTE_CALL_PAYLOAD 512
int64_t remote_app_call(int64_t (*fn)(void *payload), void *payload, uint32_t size);
/* The operations of remote_app_more.c (settings, network, Lua...). */
int remote_app_more(struct ra_proc *p, uint32_t op, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5);
