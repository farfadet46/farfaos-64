/* ============================================================================
 * devtools.h -- the Navigateur's developer tools (F12)
 *
 * A panel under the page with four tabs: Console (the page's messages and
 * errors, and a line to run JavaScript in the page), Éléments (the
 * document tree as the scripts left it), Réseau (each request: status,
 * type, size, time, address) and Source (the HTML as received).
 *
 * The panel belongs to the window's thread (paint, mouse, keys). The
 * workers that load the page, its scripts and its images report to it from
 * their own threads with dt_log / dt_net / dt_source / dt_tree: those only
 * queue the message; dt_drain (window thread) takes the queue in. Each
 * message carries the navigation it belongs to (gen): those of a page that
 * was left are dropped.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "desktop/appwin.h"

struct devtools;

/* console levels (dt_log) */
enum { DT_LOG = 0, DT_WARN, DT_ERR, DT_CODE, DT_IN, DT_OUT, DT_INFO };

/* what the panel asks of the browser (dt_mouse / dt_key) */
enum { DT_A_NONE = 0, DT_A_REDRAW, DT_A_EVAL, DT_A_TREE, DT_A_CLOSE };

struct devtools *dt_new(void);
void dt_free(struct devtools *d);

/* ---- any thread ---- */
void dt_log(struct devtools *d, uint32_t gen, int level, const char *s, uint32_t len);
/* A request done: status the HTTP status (0 none), err 0 or -errno. kind: "document",
 * "script", "style", "image", "fetch", "media". */
void dt_net(struct devtools *d, uint32_t gen, const char *method, const char *kind, const char *url,
            int status, int err, uint32_t size, uint32_t ms);
void dt_source(struct devtools *d, uint32_t gen, const char *s, uint32_t len);     /* copied */
void dt_tree(struct devtools *d, uint32_t gen, char *s, uint32_t len);            /* taken (heap) */

/* ---- the window's thread ---- */
/* A new page (its navigation number): everything is cleared. */
void dt_reset(struct devtools *d, uint32_t gen);
/* Take the queued messages in; 1 if the panel shows something new. */
int  dt_drain(struct devtools *d);
uint32_t dt_errors(const struct devtools *d);
/* The source received, for the browser to build a tree from (NULL none). */
const char *dt_source_text(const struct devtools *d, uint32_t *len);
/* The panel's height for a window client area of client_h. */
int32_t dt_height(const struct devtools *d, int32_t client_h);
/* Which tab is shown (0 Console, 1 Éléments, 2 Réseau, 3 Source). */
void dt_show_tab(struct devtools *d, int tab);
int  dt_tab(const struct devtools *d);
/* The panel takes the keys (one of its fields or its list was clicked). */
int  dt_focused(const struct devtools *d);
void dt_blur(struct devtools *d);
/* A drag that began in the panel goes on (the browser keeps sending the mouse). */
int  dt_capturing(const struct devtools *d);

void dt_paint(struct devtools *d, app_canvas_t *c, int32_t x, int32_t y, int32_t w, int32_t h);
/* mx, my: the pointer (window client coordinates); the panel at px, py, w x h;
 * pressed/released: the left button changed. */
int  dt_mouse(struct devtools *d, int32_t mx, int32_t my, int32_t px, int32_t py, int32_t w, int32_t h,
              uint8_t buttons, int pressed, int released, int32_t client_h);
int  dt_wheel(struct devtools *d, int32_t notches);
int  dt_key(struct devtools *d, const appkey_t *k);
/* After DT_A_EVAL: the code typed (heap), for the page to run. */
char *dt_take_eval(struct devtools *d);
