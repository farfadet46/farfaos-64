/* ============================================================================
 * lecteur.c -- the Lecteur: plays a sound file (WAV) or a video (MP4).
 *
 * A WAV file (PCM, 8/16/24/32-bit, mono or stereo, any rate) is read from
 * the disk a piece at a time by a playing thread, which keeps about half a
 * second queued in the mixer (FOP_AUDIO_*, kernel/audio.h).
 *
 * An MP4 file (H.264 Baseline pictures, AAC sound: media.c) is played by the
 * same thread through mplayer.c (shared with the Navigateur's <video>).
 *
 * Pause drops what is queued and remembers the place; the bar seeks with a
 * click. Keys: Space play / pause, Left / Right 5 s back / forward, Home
 * start, Esc close.
 * ============================================================================ */

#include "desktop/appwin.h"
#include "desktop/wm.h"
#include "desktop/farfa_icons.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/heap.h"
#include "farfa.h"
#include "farfa_sys.h"
#include "libc/string.h"
#include "mplayer.h"

#define LE_W      560
#define LE_H      230
#define LE_LEAD   24000u            /* frames (48 kHz) kept queued: 0.5 s */
#define LE_CHUNK  4096u             /* frames read at once */
#define LE_CTRL   118               /* the controls under a video */
#define LE_VMAX_W 960               /* the largest window a video opens in */
#define LE_VMAX_H 540

struct lecteur {
    int      h;
    char     path[260];
    char     name[96];
    char     err[160];
    /* the file */
    uint32_t rate, channels, bits, block;
    uint32_t data_off, data_len, frames;
    /* playing */
    int      stream;
    volatile int playing, quit, refs;
    volatile uint32_t pos;          /* WAV: the next frame to send */
    volatile int dirty;
    int      hover;                 /* 1 play, 2 stop, 3 bar */
    uint8_t  prev_buttons;

    /* MP4 */
    int      video;                 /* 1: an MP4 file, played by mp */
    struct mplayer mp;
    struct vfs_node *file;
};

/* ------------------------------------------------------------- the WAV file */

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

static int wav_open(struct lecteur *l)
{
    uint8_t hd[12], ch[8], fmt[40];
    struct vfs_node *f = vfs_open(l->path, VFS_O_READ);
    if (!f) { snprintf(l->err, sizeof l->err, "Le fichier ne s'ouvre pas."); return -1; }
    uint32_t size = (uint32_t)f->size, off = 12;
    int ok = vfs_read(f, 0, 12, hd) == 12 && !memcmp(hd, "RIFF", 4) && !memcmp(hd + 8, "WAVE", 4);
    int have_fmt = 0;
    while (ok && off + 8 <= size) {
        if (vfs_read(f, off, 8, ch) != 8) { ok = 0; break; }
        uint32_t len = rd32(ch + 4);
        if (!memcmp(ch, "fmt ", 4) && len >= 16) {
            uint32_t n = len < sizeof fmt ? len : sizeof fmt;
            if (vfs_read(f, off + 8, n, fmt) != (int)n) { ok = 0; break; }
            uint32_t tag = rd16(fmt);
            if (tag == 0xFFFE && n >= 26) tag = rd16(fmt + 24);           /* extensible: the subformat */
            if (tag != 1) {
                snprintf(l->err, sizeof l->err, "Ce WAV est compress\xc3\xa9 : seul le PCM se lit.");
                ok = 0;
                break;
            }
            l->channels = rd16(fmt + 2);
            l->rate = rd32(fmt + 4);
            l->block = rd16(fmt + 12);
            l->bits = rd16(fmt + 14);
            have_fmt = 1;
        } else if (!memcmp(ch, "data", 4) && have_fmt) {
            l->data_off = off + 8;
            l->data_len = len > size - l->data_off ? size - l->data_off : len;
            break;
        }
        off += 8 + len + (len & 1);
    }
    vfs_close(f);
    if (ok && (!have_fmt || !l->data_off)) ok = 0;
    if (ok && (l->channels < 1 || l->channels > 8 || l->rate < 8000 || l->rate > 192000 ||
               (l->bits != 8 && l->bits != 16 && l->bits != 24 && l->bits != 32) ||
               l->block != l->channels * (l->bits / 8))) {
        snprintf(l->err, sizeof l->err, "Format de WAV non pris en charge (%u Hz, %u bits, %u canaux).",
                 l->rate, l->bits, l->channels);
        ok = 0;
    }
    if (!ok) {
        if (!l->err[0]) snprintf(l->err, sizeof l->err, "Ce fichier n'est pas un WAV lisible.");
        return -1;
    }
    l->frames = l->data_len / l->block;
    return 0;
}

/* frames [from, from + n) as 16-bit, 1 or 2 channels; returns frames read */
static uint32_t wav_read(struct lecteur *l, uint32_t from, uint32_t n, int16_t *out, uint8_t *raw)
{
    if (from >= l->frames) return 0;
    if (n > l->frames - from) n = l->frames - from;
    struct vfs_node *f = vfs_open(l->path, VFS_O_READ);
    if (!f) return 0;
    int got = vfs_read(f, l->data_off + from * l->block, n * l->block, raw);
    vfs_close(f);
    if (got <= 0) return 0;
    n = (uint32_t)got / l->block;
    uint32_t oc = l->channels >= 2 ? 2 : 1, bps = l->bits / 8;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < oc; c++) {
            const uint8_t *s = raw + i * l->block + c * bps;
            int32_t v;
            if (bps == 1) v = ((int32_t)s[0] - 128) << 8;
            else if (bps == 2) v = (int16_t)rd16(s);
            else if (bps == 3) v = (int16_t)rd16(s + 1);
            else v = (int16_t)rd16(s + 2);
            out[i * oc + c] = (int16_t)v;
        }
    return n;
}

/* ------------------------------------------------------------- the MP4 file */

static long mp4_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    struct lecteur *l = ctx;
    if (!l->file || off >= l->file->size) return 0;
    int got = vfs_read(l->file, (uint32_t)off, n, (uint8_t *)buf);
    return got < 0 ? 0 : got;
}

static int mp4_open(struct lecteur *l)
{
    l->file = vfs_open(l->path, VFS_O_READ);
    if (!l->file) { snprintf(l->err, sizeof l->err, "Le fichier ne s'ouvre pas."); return -1; }
    mplayer_init(&l->mp);
    if (media_open(&l->mp.m, mp4_read, l, l->file->size) != 0) {
        strlcpy(l->err, l->mp.m.error, sizeof l->err);
        vfs_close(l->file);
        l->file = 0;
        return -1;
    }
    l->video = 1;
    return 0;
}

/* The video's place in the window: the largest it fits, centred. */
static void video_box(struct lecteur *l, int32_t W, int32_t H, int32_t *x, int32_t *y, int32_t *w, int32_t *h)
{
    int32_t aw = W, ah = H - LE_CTRL;
    if (ah < 16) ah = 16;
    int32_t vw = (int32_t)l->mp.m.width, vh = (int32_t)l->mp.m.height;
    if (vw <= 0 || vh <= 0) { vw = 16; vh = 9; }
    int32_t dw = aw, dh = (int32_t)((int64_t)aw * vh / vw);
    if (dh > ah) { dh = ah; dw = (int32_t)((int64_t)ah * vw / vh); }
    if (dw < 2) dw = 2;
    if (dh < 2) dh = 2;
    *x = (aw - dw) / 2;
    *y = (ah - dh) / 2;
    *w = dw;
    *h = dh;
}

/* mplayer's callbacks: the picture's size, a repaint */
static void mp_size(void *u, uint32_t *w, uint32_t *h)
{
    struct lecteur *l = u;
    int32_t x, y, vw, vh;
    video_box(l, (int32_t)wm_get_client_width(l->h), (int32_t)wm_get_client_height(l->h), &x, &y, &vw, &vh);
    *w = (uint32_t)vw;
    *h = (uint32_t)vh;
}

static void mp_repaint(void *u)
{
    appwin_invalidate(((struct lecteur *)u)->h);
}

/* ------------------------------------------------------------- playing */

/* The last of the window and the thread to let go frees everything. */
static void le_put(struct lecteur *l)
{
    if (__atomic_sub_fetch(&l->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    if (l->video) mplayer_free(&l->mp);
    if (l->file) vfs_close(l->file);
    kfree(l);
}

static uint32_t heard(struct lecteur *l)
{
    if (!l->playing || l->stream < 0) return l->pos;
    int q = farfa_audio_queued(l->stream);
    uint64_t back = q > 0 ? (uint64_t)q * l->rate / 48000u : 0;
    return l->pos > back ? (uint32_t)(l->pos - back) : 0;
}

static void play_main(void *arg)
{
    struct lecteur *l = arg;
    if (l->video) {
        mplayer_run(&l->mp);
        le_put(l);
        return;
    }
    int16_t *pcm = kmalloc(LE_CHUNK * 2 * sizeof(int16_t));
    uint8_t *raw = kmalloc(LE_CHUNK * l->block);
    uint64_t last_paint = 0;
    while (pcm && raw && !l->quit) {
        if (!l->playing) { fs_sleep_ms(30); continue; }
        int q = farfa_audio_queued(l->stream);
        if (q >= 0 && (uint32_t)q < LE_LEAD && l->pos < l->frames) {
            uint32_t n = wav_read(l, l->pos, LE_CHUNK, pcm, raw), done = 0;
            if (!n) { l->pos = l->frames; continue; }
            while (done < n && l->playing && !l->quit) {
                int w = farfa_audio_write(l->stream, pcm + done * (l->channels >= 2 ? 2 : 1), n - done);
                if (w < 0) break;
                done += (uint32_t)w;
                if (done < n) fs_sleep_ms(20);
            }
            if (l->playing) l->pos += done;
        } else if (l->pos >= l->frames && q == 0) {
            l->playing = 0;                                   /* the end */
            l->pos = 0;
            l->dirty = 1;
        } else {
            fs_sleep_ms(20);
        }
        uint64_t now = app_now_ms();
        if (now - last_paint > 250) { last_paint = now; appwin_invalidate(l->h); }
    }
    kfree(pcm);
    kfree(raw);
    le_put(l);
}

/* the place (ms) and length (ms) for the bar and the keys */
static int is_playing(struct lecteur *l)
{
    return l->video ? l->mp.playing : l->playing;
}

static uint32_t place_ms(struct lecteur *l)
{
    if (l->video) return l->mp.at_ms;
    return l->rate ? (uint32_t)((uint64_t)heard(l) * 1000 / l->rate) : 0;
}

static uint32_t length_ms(struct lecteur *l)
{
    if (l->video) return l->mp.m.duration_ms;
    return l->rate ? (uint32_t)((uint64_t)l->frames * 1000 / l->rate) : 0;
}

static void seek_ms(struct lecteur *l, int64_t ms)
{
    if (l->err[0]) return;
    int64_t len = length_ms(l);
    if (ms < 0) ms = 0;
    if (ms > len) ms = len;
    if (l->video) {
        mplayer_seek(&l->mp, ms);
        appwin_invalidate(l->h);
        return;
    }
    int was = l->playing;
    l->playing = 0;
    if (l->stream >= 0) farfa_audio_flush(l->stream);
    l->pos = (uint32_t)((uint64_t)ms * l->rate / 1000);
    if (l->pos > l->frames) l->pos = l->frames;
    l->playing = was;
    appwin_invalidate(l->h);
}

static void toggle(struct lecteur *l)
{
    if (l->err[0]) return;
    if (l->video) {
        mplayer_toggle(&l->mp);
        appwin_invalidate(l->h);
        return;
    }
    if (l->stream < 0) return;
    if (l->playing) {
        uint32_t at = heard(l);
        l->playing = 0;
        farfa_audio_flush(l->stream);
        l->pos = at;
    } else {
        if (l->pos >= l->frames) l->pos = 0;
        l->playing = 1;
    }
    appwin_invalidate(l->h);
}

static void stop(struct lecteur *l)
{
    if (l->video) { l->mp.playing = 0; seek_ms(l, 0); return; }
    l->playing = 0;
    if (l->stream >= 0) farfa_audio_flush(l->stream);
    l->pos = 0;
    appwin_invalidate(l->h);
}

/* ------------------------------------------------------------ the window */

static void clock_text(char *o, uint32_t cap, uint32_t s)
{
    if (s >= 3600) snprintf(o, cap, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
    else snprintf(o, cap, "%u:%02u", s / 60, s % 60);
}

/* the controls' top: under the header (sound) or the picture (video) */
static int32_t ctrl_y(struct lecteur *l, int32_t H)
{
    return l->video && l->mp.m.has_video ? H - LE_CTRL : 92;
}

#define BAR_X 24

static void paint_controls(struct lecteur *l, app_canvas_t *c, int32_t W, int32_t top)
{
    int32_t bar_y = top + 28, btn_y = top + 56;
    uint32_t at = place_ms(l), len = length_ms(l);
    if (at > len) at = len;
    int32_t bw = W - 2 * BAR_X;
    int32_t fill = len ? (int32_t)((uint64_t)at * (uint64_t)bw / len) : 0;
    app_round(c, BAR_X, bar_y, bw, 6, 3, 0xFF3A3A3Au);
    app_round(c, BAR_X, bar_y, fill > 6 ? fill : 6, 6, 3, AW_ACCENT);
    app_round(c, BAR_X + fill - 7, bar_y - 4, 14, 14, 7, l->hover == 3 ? AW_TEXT : AW_ACCENT);
    char t1[16], t2[16];
    clock_text(t1, sizeof t1, at / 1000);
    clock_text(t2, sizeof t2, len / 1000);
    app_text(c, BAR_X, bar_y + 14, t1, 12, 0, AW_TEXT3);
    app_text(c, W - BAR_X - app_text_w(t2, 12, 0), bar_y + 14, t2, 12, 0, AW_TEXT3);

    int32_t cx = W / 2;
    app_round(c, cx - 26, btn_y, 52, 52, 26, l->hover == 1 ? 0xFF7FD7FFu : AW_ACCENT);
    if (is_playing(l)) {
        app_fill(c, cx - 9, btn_y + 16, 6, 20, 0xFF102030u);
        app_fill(c, cx + 3, btn_y + 16, 6, 20, 0xFF102030u);
    } else {
        for (int y = 0; y < 20; y++) {                          /* a triangle */
            int wv = y < 10 ? y : 20 - y;
            app_fill(c, cx - 6, btn_y + 16 + y, wv + 1, 1, 0xFF102030u);
        }
    }
    app_round(c, cx + 44, btn_y + 10, 32, 32, 16, l->hover == 2 ? 0xFF4A4A4Au : 0xFF3A3A3Au);
    app_fill(c, cx + 54, btn_y + 20, 12, 12, AW_TEXT);
    if ((l->video ? l->mp.stream : l->stream) < 0 && (!l->video || l->mp.m.has_audio))
        app_text(c, BAR_X, btn_y + 18, "Pas de carte son.", 12, 0, 0xFFFF8A8Au);
    else if (l->video && l->mp.m.note[0])
        app_text_fit(c, BAR_X, btn_y + 18, cx - 40 - BAR_X, l->mp.m.note, 12, 0, 0xFFFFC46Bu);
}

static void paint_video(struct lecteur *l, app_canvas_t *c, int32_t W, int32_t H)
{
    int32_t x, y, w, h;
    video_box(l, W, H, &x, &y, &w, &h);
    app_fill(c, 0, 0, W, H - LE_CTRL, 0xFF000000u);
    mplayer_blit(&l->mp, &c->s, x, y, w, h);
}

static void paint(int h, void *ctx)
{
    struct lecteur *l = ctx;
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    int W = (int)c.w, H = (int)c.h;
    app_fill(&c, 0, 0, W, H, AW_BG);
    if (l->video && l->mp.m.has_video) {
        paint_video(l, &c, W, H);
        paint_controls(l, &c, W, H - LE_CTRL);
        return;
    }
    app_round(&c, 24, 22, 56, 56, 10, AW_CARD);
    app_icon_farfa(&c, l->video ? FI_VIDEO : FI_AUDIO, 36, 34, 32);
    app_text_fit(&c, 96, 26, W - 120, l->name, 17, AF_BOLD, AW_TEXT);
    char info[96];
    if (l->err[0]) {
        app_text_wrap(&c, 96, 52, W - 120, l->err, 13, 0, 0xFFFF8A8Au, 18);
        return;
    }
    if (l->video)
        snprintf(info, sizeof info, "MP4, son AAC %u Hz, %s", l->mp.m.rate,
                 l->mp.m.channels == 1 ? "mono" : "st\xc3\xa9r\xc3\xa9o");
    else
        snprintf(info, sizeof info, "WAV, %u Hz, %u bits, %s", l->rate, l->bits,
                 l->channels == 1 ? "mono" : "st\xc3\xa9r\xc3\xa9o");
    app_text(&c, 96, 54, info, 13, 0, AW_TEXT3);
    paint_controls(l, &c, W, ctrl_y(l, H));
}

static int hit(struct lecteur *l, int h, int32_t x, int32_t y)
{
    int W = (int)wm_get_client_width(h), H = (int)wm_get_client_height(h), cx = W / 2;
    int32_t top = ctrl_y(l, H), bar_y = top + 28, btn_y = top + 56;
    if ((x - cx) * (x - cx) + (y - btn_y - 26) * (y - btn_y - 26) <= 26 * 26) return 1;
    if (x >= cx + 44 && x < cx + 76 && y >= btn_y + 10 && y < btn_y + 42) return 2;
    if (x >= BAR_X - 6 && x < W - BAR_X + 6 && y >= bar_y - 10 && y < bar_y + 16) return 3;
    if (l->video && l->mp.m.has_video && y < top) return 4;                     /* the picture */
    return 0;
}

static void mouse(int h, void *ctx, int32_t x, int32_t y, uint8_t b)
{
    struct lecteur *l = ctx;
    int hv = hit(l, h, x, y), press = (b & 1) && !(l->prev_buttons & 1);
    l->prev_buttons = b;
    if (hv == 4) hv = 0;
    if (hv != l->hover) { l->hover = hv; appwin_invalidate(h); }
    if (!press) return;
    int real = hit(l, h, x, y);
    if (real == 1 || real == 4) toggle(l);
    else if (real == 2) stop(l);
    else if (real == 3) {
        int32_t bw = (int32_t)wm_get_client_width(h) - 2 * BAR_X, rx = x - BAR_X;
        if (rx < 0) rx = 0;
        if (rx > bw) rx = bw;
        seek_ms(l, (int64_t)rx * length_ms(l) / (bw ? bw : 1));
    }
}

static int key(int h, void *ctx, const appkey_t *k)
{
    struct lecteur *l = ctx;
    if (k->code == AK_CHAR && k->ch == ' ') { toggle(l); return 1; }
    if (k->code == AK_LEFT) { seek_ms(l, (int64_t)place_ms(l) - 5000); return 1; }
    if (k->code == AK_RIGHT) { seek_ms(l, (int64_t)place_ms(l) + 5000); return 1; }
    if (k->code == AK_HOME) { seek_ms(l, 0); return 1; }
    if (k->code == AK_ESC) { wm_destroy_window(h); return 1; }
    return 0;
}

static void destroyed(int h, void *ctx)
{
    struct lecteur *l = ctx;
    (void)h;
    l->quit = 1;
    l->playing = 0;
    l->mp.quit = 1;
    if (l->stream >= 0) farfa_audio_close(l->stream);
    l->stream = -1;
    le_put(l);
}

static const appwin_ops_t ops = { .paint = paint, .mouse = mouse, .key = key, .destroyed = destroyed };

static int ends_with(const char *s, const char *ext)
{
    size_t n = strlen(s), e = strlen(ext);
    if (n < e) return 0;
    for (size_t i = 0; i < e; i++) {
        char a = s[n - e + i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (a != ext[i]) return 0;
    }
    return 1;
}

static void lecteur_open(const char *path)
{
    struct lecteur *l = kmalloc_zeroed(sizeof *l);
    if (!l) return;
    l->stream = -1;
    if (path) strlcpy(l->path, path, sizeof l->path);
    const char *b = l->path;
    for (const char *q = l->path; *q; q++) if (*q == '\\' || *q == '/') b = q + 1;
    strlcpy(l->name, *b ? b : "Lecteur", sizeof l->name);
    int ww = LE_W, wh = LE_H;
    if (!path) {
        snprintf(l->err, sizeof l->err, "Ouvrez un fichier WAV ou MP4 depuis l'Explorateur (double-clic).");
    } else if (ends_with(l->path, ".mp4") || ends_with(l->path, ".m4v") || ends_with(l->path, ".m4a") ||
               ends_with(l->path, ".mov")) {
        if (mp4_open(l) == 0) {
            l->mp.size = mp_size;
            l->mp.repaint = mp_repaint;
            l->mp.user = l;
            if (l->mp.m.has_audio) l->mp.stream = farfa_audio_open(l->mp.m.rate, l->mp.m.channels);
            l->mp.playing = 1;
            l->mp.seek_ms = 0;
            if (l->mp.m.has_video) {
                uint32_t vw = l->mp.m.width, vh = l->mp.m.height;
                if (vw > LE_VMAX_W) { vh = vh * LE_VMAX_W / vw; vw = LE_VMAX_W; }
                if (vh > LE_VMAX_H) { vw = vw * LE_VMAX_H / vh; vh = LE_VMAX_H; }
                ww = (int)(vw < LE_W ? LE_W : vw);
                wh = (int)vh + LE_CTRL;
            }
        }
    } else if (wav_open(l) == 0) {
        l->stream = farfa_audio_open(l->rate, l->channels >= 2 ? 2 : 1);
        l->playing = l->stream >= 0;
    }
    char title[128];
    snprintf(title, sizeof title, "%s - Lecteur", l->name);
    int h = wm_create_window(title, 300, 160, (uint32_t)ww, (uint32_t)wh, WM_DEFAULT_FLAGS);
    if (h < 0) {
        if (l->stream >= 0) farfa_audio_close(l->stream);
        l->refs = 1;
        le_put(l);
        return;
    }
    l->h = h;
    l->refs = 2;
    if (appwin_attach(h, &ops, l)) { wm_destroy_window(h); return; }
    wm_raise_window(h);
    wm_focus_window(h);
    if (l->err[0] || farfa_thread(play_main, l, 0) != 0) le_put(l);
}

int farfa_app_main(int argc, char **argv)
{
    lecteur_open(argc > 1 && argv[1][0] ? argv[1] : NULL);
    return 0;
}
