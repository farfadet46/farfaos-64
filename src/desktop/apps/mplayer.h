/* mplayer.h -- plays an opened MP4 (media.h) for a window: the Lecteur's
 * video, the Navigateur's <video>.
 *
 * mplayer_run() is the playing thread's loop: it keeps the sound queued in
 * the mixer, shows each picture when the sound heard reaches its time (with
 * no sound, the clock), drops late ones, and does what the window asked
 * (play, pause, seek) itself, so that it alone reads the file. The window
 * paints the picture shown with mplayer_blit(). */
#ifndef FARFA_MPLAYER_H
#define FARFA_MPLAYER_H

#include "kernel/types.h"
#include "gfx.h"
#include "media.h"

struct mplayer {
    struct media m;                      /* opened by the caller */
    int stream;                          /* farfa_audio stream, -1: none */
    volatile int playing, quit;
    volatile int32_t seek_ms;            /* asked of the thread, or -1 */
    volatile uint32_t at_ms;             /* where the playing is */
    volatile int ended;                  /* played to the end (back at 0, paused) */
    /* the size pictures are drawn at, asked each time */
    void (*size)(void *user, uint32_t *w, uint32_t *h);
    void (*repaint)(void *user);
    void *user;
    /* two buffers: one shown, one drawn into */
    uint32_t *buf[2];
    uint32_t buf_w[2], buf_h[2], buf_cap[2];
    volatile int front;                  /* buf[front] is shown, or -1 */
    volatile int painting;               /* the buffer being blitted, or -1 */
};

/* After media_open() into p->m: no picture, not playing, stream -1. */
void mplayer_init(struct mplayer *p);
/* The loop (a thread's); returns when p->quit is set. */
void mplayer_run(struct mplayer *p);
/* The window's side: pause / play, go to ms. */
void mplayer_toggle(struct mplayer *p);
void mplayer_seek(struct mplayer *p, int64_t ms);
/* Draw the picture shown, centred in (x, y, w, h): 1, or 0 if none yet. */
int mplayer_blit(struct mplayer *p, gfx_surface_t *dst, int32_t x, int32_t y, int32_t w, int32_t h);
/* Once the thread has returned: the buffers, the stream, the file. */
void mplayer_free(struct mplayer *p);

#endif
