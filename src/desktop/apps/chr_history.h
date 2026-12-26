/* ============================================================================
 * chr_history.h -- the pages visited in Chromium, kept by FarfaOS
 *
 * The headless Chromium keeps no history of its own: chromium.c tells this
 * file each page it shows, and the list is written next to its profile
 * (C:\Linux\chromium\profil\farfaos-historique.txt), the newest last, one
 * "<local time>\t<address>\t<title>" per line. Safe from any thread.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

#define CHR_HIST_MAX 400

struct chr_visit {
    int64_t when;                   /* local time, Unix seconds */
    char    url[512];
    char    title[160];
};

void chr_hist_load(void);
/* A page shown. The same address as the newest entry only updates it (a title
 * that came late, a reload). about:, data: and the like are not kept. */
void chr_hist_add(const char *url, const char *title);
int  chr_hist_count(void);
int  chr_hist_get(int i, struct chr_visit *out);      /* 0 is the newest; 1 if it exists */
void chr_hist_remove(int64_t when, const char *url);
void chr_hist_clear(void);
/* The distinct "scheme://host[:port]" of the list: up to max, into out[][96]. */
int  chr_hist_origins(char (*out)[96], int max);
/* "scheme://host[:port]" of url into out; 0 when it has none. */
int  chr_origin_of(const char *url, char *out, uint32_t cap);
