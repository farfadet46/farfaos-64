/* ============================================================================
 * js.h -- JavaScript for the FarfaOS browser (QuickJS, src/desktop/js)
 *
 * A page: its document tree (desktop/dom.h), its QuickJS context, its
 * timers. Everything here is synchronous: the browser runs a page on its
 * own thread (one per window) and tests call it directly. Long scripts are
 * stopped (a time budget per call), and a page's memory is capped.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "desktop/dom.h"

struct fjs_page;

/* What a page needs from the browser: fetch a script (src as written in the
 * page, resolved by the browser against url). 0 and a heap body, or -errno. */
typedef int (*fjs_fetch_fn)(void *user, const char *src, char **body, uint32_t *len);

struct fjs_page *fjs_page_new(const char *url, const char *html, uint32_t len, fjs_fetch_fn fetch, void *user);
void fjs_page_free(struct fjs_page *pg);

/* Run the page's scripts in document order, then DOMContentLoaded and load.
 * budget_ms: for all of them together. */
void fjs_page_start(struct fjs_page *pg, uint32_t budget_ms);

/* User actions on node (click, input, change, submit). 1 if a script
 * prevented the default action (following a link, sending a form). */
enum { FJS_EV_CLICK = 1, FJS_EV_INPUT, FJS_EV_CHANGE, FJS_EV_SUBMIT };
int  fjs_page_event(struct fjs_page *pg, int type, int32_t node, uint32_t budget_ms);

/* The user typed into or ticked a form control: the tree follows it
 * (without counting as a change to draw again). */
void fjs_page_field(struct fjs_page *pg, int32_t node, const char *value, int checked, int sel);

/* Run the timers that are due; *next_ms: when the next one is (0 none). */
void fjs_page_timers(struct fjs_page *pg, uint64_t now_ms, uint64_t *next_ms, uint32_t budget_ms);

/* The page changed since it was last drawn: its HTML (heap), else NULL. */
char *fjs_page_render(struct fjs_page *pg, uint32_t *len);
struct dom *fjs_page_dom(struct fjs_page *pg);

/* Requests the scripts made (each taken once; heap strings or NULL):
 * an address to go to (location.href = ...), one for a new window
 * (window.open), a message to show (alert), and the console's new lines. */
char *fjs_page_take_nav(struct fjs_page *pg, int *new_window);
char *fjs_page_take_alert(struct fjs_page *pg);
char *fjs_page_take_log(struct fjs_page *pg);
/* Errors met so far (scripts that threw, or were stopped). */
uint32_t fjs_page_errors(const struct fjs_page *pg);

/* Developer tools (F12): run code typed in the console (its result goes to
 * the log, the line starting with \x02), and the tree as indented text (heap). */
void fjs_page_eval(struct fjs_page *pg, const char *code, uint32_t budget_ms);
char *fjs_page_tree(struct fjs_page *pg, uint32_t *len);

/* Monotonic milliseconds (the clock timers use). */
uint64_t fjs_now_ms(void);
