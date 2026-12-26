/* ============================================================================
 * notify.h -- the notifications: what the system and the programs have to say
 * outside their windows.
 *
 * notify.c keeps the latest ones (in memory: a restart empties the list) and
 * watches the machine for its own: the network, USB sticks, the space left on
 * C:, the memory. flyouts.c shows them: a card at the bottom right for a few
 * seconds, then the notification centre (the bell, Win+N).
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

#define NOTIFY_MAX 24

/* What a click does. */
enum { NACT_NONE, NACT_OPEN, NACT_FOLDER, NACT_SETTINGS, NACT_JOURNAL };

struct notification {
    uint32_t id;
    int32_t  icon;            /* FI_* */
    uint8_t  act;             /* NACT_* */
    uint8_t  unread;
    uint8_t  toasted;         /* its card was shown, or never will be */
    uint8_t  page;            /* NACT_SETTINGS: SETP_* */
    uint64_t when_ms;         /* app_now_ms() */
    char     app[32];         /* who says it */
    char     title[80];
    char     text[200];
    char     path[260];       /* NACT_OPEN, NACT_FOLDER */
};

/* From any thread. path: for NACT_OPEN / NACT_FOLDER, or NULL. Its id. */
uint32_t notify_post(int icon, const char *app, const char *title, const char *text, int act, const char *path);
uint32_t notify_post_page(int icon, const char *app, const char *title, const char *text, int page);

int  notify_count(void);
int  notify_unread(void);
int  notify_get(int i, struct notification *out);        /* 0 is the newest; 1 if it exists */
int  notify_find(uint32_t id, struct notification *out);
void notify_remove(uint32_t id);
void notify_clear(void);
void notify_read_all(void);
/* The oldest one whose card was not shown yet: 1 and *out, marked shown. */
int  notify_next_card(struct notification *out);

/* Ne pas déranger: no cards, the list still fills. Kept across restarts. */
int  notify_quiet(void);
void notify_set_quiet(int on);

/* A program was stopped by a fault: called in the fault itself, so it only
 * keeps the name; notify_watch() says it. */
void notify_crash(const char *name);

/* The compositor, once a second. */
void notify_watch(void);
