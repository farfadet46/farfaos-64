/* mplayer.c -- see mplayer.h. */
#include "mplayer.h"
#include "kernel/mm/heap.h"
#include "farfa.h"
#include "farfa_sys.h"
#include "desktop/appwin.h"
#include "libc/string.h"

#define MP_LEAD 24000u                  /* frames (48 kHz) of sound kept queued: 0.5 s */
#define MP_LATE 120u                    /* ms: a picture later than this is not shown */

void mplayer_init(struct mplayer *p)
{
    p->stream = -1;
    p->playing = 0;
    p->quit = 0;
    p->seek_ms = -1;
    p->at_ms = 0;
    p->ended = 0;
    p->front = -1;
    p->painting = -1;
    for (int k = 0; k < 2; k++) { p->buf[k] = 0; p->buf_w[k] = p->buf_h[k] = p->buf_cap[k] = 0; }
}

/* Show pic: drawn into the buffer not being blitted, then made the front one. */
static void show(struct mplayer *p, const struct media_picture *pic)
{
    uint32_t w = 0, h = 0;
    p->size(p->user, &w, &h);
    if (w < 2 || h < 2) return;
    int k = p->front == 0 ? 1 : 0;
    for (int i = 0; i < 200 && p->painting == k; i++) fs_sleep_ms(1);
    if (p->painting == k) return;
    uint32_t need = w * h;
    if (need > p->buf_cap[k]) {
        if (p->buf[k]) kfree(p->buf[k]);
        p->buf[k] = kmalloc((size_t)need * 4);
        p->buf_cap[k] = p->buf[k] ? need : 0;
        if (!p->buf[k]) return;
    }
    media_picture_to_rgb(&p->m, pic, p->buf[k], w, w, h);
    p->buf_w[k] = w;
    p->buf_h[k] = h;
    __atomic_store_n(&p->front, k, __ATOMIC_RELEASE);
    p->repaint(p->user);
}

void mplayer_run(struct mplayer *p)
{
    struct media *m = &p->m;
    struct media_picture pic;
    int have_pic = 0, sound_done = !m->has_audio, pics_done = !m->has_video;
    uint64_t written = 0;                         /* sound frames sent since start_ms */
    uint32_t start_ms = 0;
    uint64_t wall0 = app_now_ms(), last_paint = 0;
    int was_playing = 0;
    while (!p->quit) {
        int32_t sk = __atomic_exchange_n(&p->seek_ms, -1, __ATOMIC_ACQ_REL);
        if (sk >= 0) {
            if (p->stream >= 0) farfa_audio_flush(p->stream);
            media_seek(m, (uint32_t)sk);
            start_ms = (uint32_t)sk;
            written = 0;
            wall0 = app_now_ms();
            have_pic = 0;
            sound_done = !m->has_audio;
            pics_done = !m->has_video;
            p->at_ms = start_ms;
            if (m->has_video && !p->playing) {          /* paused: show where it is */
                while (!p->quit && media_next_picture(m, &pic)) {
                    if (pic.time_ms + 40 >= start_ms) { show(p, &pic); break; }
                }
            }
            p->repaint(p->user);
        }
        if (!p->playing) {
            was_playing = 0;
            fs_sleep_ms(30);
            continue;
        }
        if (!was_playing) { wall0 = app_now_ms() - (p->at_ms - start_ms); was_playing = 1; p->ended = 0; }

        /* sound: keep half a second queued */
        int q = p->stream >= 0 ? farfa_audio_queued(p->stream) : -1;
        while (!sound_done && q >= 0 && (uint32_t)q < MP_LEAD && !p->quit) {
            const int16_t *pcm;
            uint32_t frames, t;
            if (!media_next_sound(m, &pcm, &frames, &t)) { sound_done = 1; break; }
            if (!written && t > start_ms + 60) start_ms = t;             /* the first sound after a seek */
            uint32_t done = 0;
            while (done < frames && p->playing && !p->quit) {
                int w = farfa_audio_write(p->stream, pcm + done * m->channels, frames - done);
                if (w < 0) { sound_done = 1; break; }
                done += (uint32_t)w;
                if (done < frames) fs_sleep_ms(5);
            }
            written += done;
            q = farfa_audio_queued(p->stream);
        }

        /* the clock: the sound heard, or the time gone by */
        uint32_t now_ms;
        if (m->has_audio && p->stream >= 0) {
            uint64_t back = q > 0 ? (uint64_t)q * m->rate / 48000u : 0;
            uint64_t heard = written > back ? written - back : 0;
            now_ms = start_ms + (uint32_t)(heard * 1000 / m->rate);
        } else {
            now_ms = start_ms + (uint32_t)(app_now_ms() - wall0);
        }
        p->at_ms = now_ms;

        /* pictures: the next one decoded ahead, shown at its time, dropped when late;
         * a few at a time, so that catching up (after a seek) never starves the sound */
        for (int n = 0; !pics_done && !p->quit && n < 4; ) {
            if (!have_pic) {
                if (!media_next_picture(m, &pic)) { pics_done = 1; break; }
                have_pic = 1;
                n++;
            }
            if (pic.time_ms > now_ms) break;
            if (pic.time_ms + MP_LATE >= now_ms) show(p, &pic);
            have_pic = 0;
        }

        int sound_left = m->has_audio && p->stream >= 0 && !sound_done;
        int queued = m->has_audio && p->stream >= 0 && q > 0;
        int clock_left = !(m->has_audio && p->stream >= 0) && now_ms < m->duration_ms;
        if (pics_done && !sound_left && !queued && !clock_left) {
            p->playing = 0;                                  /* the end: back to the start, paused */
            p->ended = 1;
            __atomic_store_n(&p->seek_ms, 0, __ATOMIC_RELEASE);
            p->repaint(p->user);
            continue;
        }
        uint64_t t = app_now_ms();
        if (t - last_paint > 250) { last_paint = t; p->repaint(p->user); }
        if (!have_pic || pic.time_ms > now_ms) fs_sleep_ms(m->has_video ? 4 : 20);
    }
}

void mplayer_seek(struct mplayer *p, int64_t ms)
{
    int64_t len = p->m.duration_ms;
    if (ms > len) ms = len;
    if (ms < 0) ms = 0;
    p->at_ms = (uint32_t)ms;
    __atomic_store_n(&p->seek_ms, (int32_t)ms, __ATOMIC_RELEASE);
}

void mplayer_toggle(struct mplayer *p)
{
    if (p->playing) {
        uint32_t at = p->at_ms;
        p->playing = 0;
        mplayer_seek(p, at);                             /* drops the queued sound, keeps the place */
    } else {
        mplayer_seek(p, p->at_ms >= p->m.duration_ms ? 0 : p->at_ms);
        p->playing = 1;
    }
}

int mplayer_blit(struct mplayer *p, gfx_surface_t *dst, int32_t x, int32_t y, int32_t w, int32_t h)
{
    int k = __atomic_load_n(&p->front, __ATOMIC_ACQUIRE);
    if (k < 0) return 0;
    __atomic_store_n(&p->painting, k, __ATOMIC_RELEASE);
    int k2 = __atomic_load_n(&p->front, __ATOMIC_ACQUIRE);              /* swapped meanwhile */
    if (k2 != k) { k = k2; __atomic_store_n(&p->painting, k, __ATOMIC_RELEASE); }
    int drawn = 0;
    if (p->buf[k]) {
        uint32_t bw = p->buf_w[k], bh = p->buf_h[k];
        gfx_surface_t s;
        memset(&s, 0, sizeof s);
        s.pixels = p->buf[k];
        s.width = bw;
        s.height = bh;
        s.stride = bw;
        s.owner = GFX_BORROWED;
        s.storage = p->buf[k];
        s.storage_width = bw;
        s.storage_height = bh;
        uint32_t cw = bw < (uint32_t)w ? bw : (uint32_t)w, ch = bh < (uint32_t)h ? bh : (uint32_t)h;
        gfx_blit(dst, x + (w - (int32_t)cw) / 2, y + (h - (int32_t)ch) / 2, &s, 0, 0, cw, ch);
        drawn = 1;
    }
    __atomic_store_n(&p->painting, -1, __ATOMIC_RELEASE);
    return drawn;
}

void mplayer_free(struct mplayer *p)
{
    if (p->stream >= 0) farfa_audio_close(p->stream);
    p->stream = -1;
    media_close(&p->m);
    for (int k = 0; k < 2; k++) {
        if (p->buf[k]) kfree(p->buf[k]);
        p->buf[k] = 0;
        p->buf_cap[k] = 0;
    }
    p->front = -1;
}
