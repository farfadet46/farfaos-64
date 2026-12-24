/* media.c -- see media.h. The MP4 (ISO base media) boxes FarfaOS reads:
 * moov > trak > mdia > (mdhd, hdlr, minf > stbl > stsd stts ctts stsc stsz
 * stco co64 stss). The moov box is read whole into memory, the samples one
 * at a time from wherever they are in the file. */
#include "media.h"
#include "libs/media_port/fmedia_glue.h"

#ifdef MEDIA_HOST_TEST
#include <string.h>
#include <stdlib.h>
#define m_alloc(n) malloc(n)
#define m_free(p)  free(p)
#else
#include "libc/string.h"
void *kmalloc(size_t size);
void kfree(void *ptr);
#define m_alloc(n) kmalloc(n)
#define m_free(p)  kfree(p)
#endif

int lc_snprintf(char *b, size_t n, const char *fmt, ...);
#ifdef MEDIA_HOST_TEST
#include <stdio.h>
#define lc_snprintf snprintf
#endif

#define MOOV_MAX (64u << 20)
#define SAMPLE_MAX (8u << 20)

struct media_track {
    char kind;                           /* 'v', 'a', or 0: not a track we play */
    uint32_t timescale;
    uint32_t n;                          /* samples */
    uint64_t *off;
    uint32_t *size;
    uint64_t *time;                      /* presentation time, in timescale */
    uint8_t *key;                        /* 1: sync sample; 0 = every sample is one */
    /* video */
    uint32_t width, height;
    uint32_t nal_len;                    /* bytes of each NAL's length (avcC) */
    uint32_t profile;                    /* H.264 profile_idc: 66 Baseline, 77 Main, 100 High */
    uint8_t *params;                     /* SPS and PPS with start codes */
    uint32_t params_len;
    /* sound */
    uint32_t codec;                      /* 'mp4a' ... */
    uint8_t asc[64];
    uint32_t asc_len;
    /* the tables, while reading */
    const uint8_t *stts, *ctts, *stsc, *stsz, *stco, *stss;
    uint32_t stts_n, ctts_n, stsc_n, stsz_n, stco_n, stss_n;
    uint32_t stsz_all;                   /* every sample this size, or 0 */
    int co64;
    int ctts_v1;
};

/* ------------------------------------------------------------ bytes */

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static void fail(struct media *m, const char *why)
{
    size_t n = strlen(why);
    if (n >= sizeof m->error) n = sizeof m->error - 1;
    memcpy(m->error, why, n);
    m->error[n] = 0;
}

/* A box at p (within end): its type, its body and the next box. 0 at the end or if broken. */
static int box(const uint8_t *p, const uint8_t *end, uint32_t *type, const uint8_t **body, const uint8_t **next)
{
    if (end - p < 8) return 0;
    uint64_t sz = be32(p);
    *type = be32(p + 4);
    const uint8_t *b = p + 8;
    if (sz == 1) {
        if (end - p < 16) return 0;
        sz = be64(p + 8);
        b = p + 16;
    } else if (sz == 0) {
        sz = (uint64_t)(end - p);
    }
    if (sz < (uint64_t)(b - p) || sz > (uint64_t)(end - p)) return 0;
    *body = b;
    *next = p + sz;
    return 1;
}

/* ------------------------------------------------------------ the boxes */

/* An MPEG-4 descriptor's length (1-4 bytes of 7 bits). */
static uint32_t desc_len(const uint8_t **p, const uint8_t *end)
{
    uint32_t n = 0;
    for (int i = 0; i < 4 && *p < end; i++) {
        uint8_t c = *(*p)++;
        n = n << 7 | (c & 0x7F);
        if (!(c & 0x80)) break;
    }
    return n;
}

/* esds: find DecoderSpecificInfo (the AudioSpecificConfig). */
static void read_esds(struct media_track *t, const uint8_t *p, const uint8_t *end)
{
    p += 4;                                             /* version, flags */
    while (p < end) {
        uint8_t tag = *p++;
        uint32_t len = desc_len(&p, end);
        if (len > (uint32_t)(end - p)) return;
        if (tag == 0x03) {                              /* ES_Descriptor: go inside */
            if (len < 3) return;
            uint8_t fl = p[2];
            p += 3;
            if (fl & 0x80) p += 2;                      /* dependsOn */
            if (fl & 0x40) { if (p >= end) return; p += 1 + *p; }   /* URL */
            if (fl & 0x20) p += 2;                      /* OCR */
            continue;
        }
        if (tag == 0x04) {                              /* DecoderConfig: go inside */
            if (len < 13) return;
            if (p[0] != 0x40 && p[0] != 0x66 && p[0] != 0x67 && p[0] != 0x68) t->codec = 0;  /* not AAC */
            p += 13;
            continue;
        }
        if (tag == 0x05) {                              /* DecoderSpecificInfo */
            uint32_t n = len < sizeof t->asc ? len : sizeof t->asc;
            memcpy(t->asc, p, n);
            t->asc_len = n;
            return;
        }
        p += len;
    }
}

/* avcC: the NAL length size, and SPS/PPS turned into a byte stream. */
static void read_avcc(struct media_track *t, const uint8_t *p, const uint8_t *end)
{
    if (end - p < 7) return;
    t->nal_len = (p[4] & 3) + 1u;
    t->profile = p[1];
    uint32_t total = 0;
    const uint8_t *q = p + 5;
    for (int set = 0; set < 2; set++) {                 /* SPS, then PPS */
        if (q >= end) break;
        uint32_t cnt = set == 0 ? (*q & 0x1F) : *q;
        q++;
        for (uint32_t i = 0; i < cnt && end - q >= 2; i++) {
            uint32_t len = be16(q);
            if (len > (uint32_t)(end - q - 2)) return;
            total += 4 + len;
            q += 2 + len;
        }
    }
    t->params = m_alloc(total ? total : 1);
    if (!t->params) return;
    uint8_t *o = t->params;
    q = p + 5;
    for (int set = 0; set < 2; set++) {
        if (q >= end) break;
        uint32_t cnt = set == 0 ? (*q & 0x1F) : *q;
        q++;
        for (uint32_t i = 0; i < cnt && end - q >= 2; i++) {
            uint32_t len = be16(q);
            o[0] = 0; o[1] = 0; o[2] = 0; o[3] = 1;
            memcpy(o + 4, q + 2, len);
            o += 4 + len;
            q += 2 + len;
        }
    }
    t->params_len = (uint32_t)(o - t->params);
}

static void read_stsd(struct media_track *t, const uint8_t *p, const uint8_t *end)
{
    if (end - p < 8) return;
    p += 8;                                             /* version, flags, count: the first entry is used */
    uint32_t type;
    const uint8_t *body, *next;
    if (!box(p, end, &type, &body, &next)) return;
    if (type == FOURCC('a', 'v', 'c', '1') || type == FOURCC('a', 'v', 'c', '3')) {
        if (next - body < 78) return;
        t->width = be16(body + 24);
        t->height = be16(body + 26);
        const uint8_t *c = body + 78, *cb, *cn;
        uint32_t ct;
        while (box(c, next, &ct, &cb, &cn)) {
            if (ct == FOURCC('a', 'v', 'c', 'C')) read_avcc(t, cb, cn);
            c = cn;
        }
        if (t->params) t->kind = 'v';
    } else if (type == FOURCC('m', 'p', '4', 'a')) {
        if (next - body < 28) return;
        t->codec = type;
        const uint8_t *c = body + 28, *cb, *cn;
        uint32_t ct;
        while (box(c, next, &ct, &cb, &cn)) {
            if (ct == FOURCC('e', 's', 'd', 's')) read_esds(t, cb, cn);
            c = cn;
        }
        if (t->codec && t->asc_len) t->kind = 'a';
    }
}

/* A table box: its entries and their count (after version, flags, count). */
static const uint8_t *table(const uint8_t *body, const uint8_t *end, uint32_t esz, uint32_t *n)
{
    if (end - body < 8) { *n = 0; return 0; }
    uint32_t cnt = be32(body + 4);
    if (esz && cnt > (uint32_t)((end - body - 8) / esz)) cnt = (uint32_t)((end - body - 8) / esz);
    *n = cnt;
    return body + 8;
}

static void read_stbl(struct media_track *t, const uint8_t *p, const uint8_t *end)
{
    uint32_t type;
    const uint8_t *b, *next;
    while (box(p, end, &type, &b, &next)) {
        switch (type) {
        case FOURCC('s', 't', 's', 'd'): read_stsd(t, b, next); break;
        case FOURCC('s', 't', 't', 's'): t->stts = table(b, next, 8, &t->stts_n); break;
        case FOURCC('c', 't', 't', 's'): t->ctts = table(b, next, 8, &t->ctts_n); t->ctts_v1 = b[0] == 1; break;
        case FOURCC('s', 't', 's', 'c'): t->stsc = table(b, next, 12, &t->stsc_n); break;
        case FOURCC('s', 't', 's', 's'): t->stss = table(b, next, 4, &t->stss_n); break;
        case FOURCC('s', 't', 'c', 'o'): t->stco = table(b, next, 4, &t->stco_n); t->co64 = 0; break;
        case FOURCC('c', 'o', '6', '4'): t->stco = table(b, next, 8, &t->stco_n); t->co64 = 1; break;
        case FOURCC('s', 't', 's', 'z'):
            if (next - b >= 12) {
                t->stsz_all = be32(b + 4);
                t->stsz_n = be32(b + 8);
                t->stsz = b + 12;
                uint32_t room = (uint32_t)((next - b - 12) / 4);
                if (!t->stsz_all && t->stsz_n > room) t->stsz_n = room;
            }
            break;
        }
        p = next;
    }
}

/* Recurse through the containers down to the boxes a track needs. */
static void read_trak(struct media_track *t, const uint8_t *p, const uint8_t *end)
{
    uint32_t type;
    const uint8_t *b, *next;
    while (box(p, end, &type, &b, &next)) {
        if (type == FOURCC('m', 'd', 'i', 'a') || type == FOURCC('m', 'i', 'n', 'f')) {
            read_trak(t, b, next);
        } else if (type == FOURCC('m', 'd', 'h', 'd')) {
            if (next - b >= 24) t->timescale = b[0] == 1 ? be32(b + 20) : be32(b + 12);
        } else if (type == FOURCC('h', 'd', 'l', 'r')) {
            if (next - b >= 12) {
                uint32_t h = be32(b + 8);
                if (h != FOURCC('v', 'i', 'd', 'e') && h != FOURCC('s', 'o', 'u', 'n')) t->kind = 'x';
            }
        } else if (type == FOURCC('s', 't', 'b', 'l')) {
            if (t->kind != 'x') read_stbl(t, b, next);
        }
        p = next;
    }
}

/* The sample table: where every sample is, how big, and when. */
static int build(struct media_track *t)
{
    uint32_t n = t->stsz_n;
    if (!n || !t->stco || !t->stsc || !t->stts || !t->timescale) return -1;
    t->off = m_alloc((size_t)n * 8);
    t->size = m_alloc((size_t)n * 4);
    t->time = m_alloc((size_t)n * 8);
    if (!t->off || !t->size || !t->time) return -1;
    for (uint32_t i = 0; i < n; i++) t->size[i] = t->stsz_all ? t->stsz_all : be32(t->stsz + 4 * i);

    /* offsets: chunks, each with the samples stsc gives it */
    uint32_t s = 0;
    for (uint32_t e = 0; e < t->stsc_n && s < n; e++) {
        uint32_t first = be32(t->stsc + 12 * e), per = be32(t->stsc + 12 * e + 4);
        uint32_t last = e + 1 < t->stsc_n ? be32(t->stsc + 12 * (e + 1)) : t->stco_n + 1;
        for (uint32_t c = first; c < last && c <= t->stco_n && s < n; c++) {
            uint64_t off = t->co64 ? be64(t->stco + 8 * (c - 1)) : be32(t->stco + 4 * (c - 1));
            for (uint32_t k = 0; k < per && s < n; k++) {
                t->off[s] = off;
                off += t->size[s];
                s++;
            }
        }
    }
    if (s < n) n = s;
    t->n = n;

    /* times: decoding deltas, then the composition offsets */
    uint64_t dts = 0;
    s = 0;
    for (uint32_t e = 0; e < t->stts_n && s < n; e++) {
        uint32_t cnt = be32(t->stts + 8 * e), d = be32(t->stts + 8 * e + 4);
        for (uint32_t k = 0; k < cnt && s < n; k++, s++) { t->time[s] = dts; dts += d; }
    }
    for (; s < n; s++) t->time[s] = dts;
    s = 0;
    for (uint32_t e = 0; e < t->ctts_n && s < n; e++) {
        uint32_t cnt = be32(t->ctts + 8 * e);
        int64_t o = t->ctts_v1 ? (int64_t)(int32_t)be32(t->ctts + 8 * e + 4) : (int64_t)be32(t->ctts + 8 * e + 4);
        for (uint32_t k = 0; k < cnt && s < n; k++, s++)
            t->time[s] = o < 0 && (uint64_t)-o > t->time[s] ? 0 : (uint64_t)((int64_t)t->time[s] + o);
    }

    if (t->stss && t->stss_n) {
        t->key = m_alloc(n);
        if (!t->key) return -1;
        memset(t->key, 0, n);
        for (uint32_t i = 0; i < t->stss_n; i++) {
            uint32_t k = be32(t->stss + 4 * i);
            if (k >= 1 && k <= n) t->key[k - 1] = 1;
        }
    }
    return 0;
}

static void track_free(struct media_track *t)
{
    if (!t) return;
    if (t->off) m_free(t->off);
    if (t->size) m_free(t->size);
    if (t->time) m_free(t->time);
    if (t->key) m_free(t->key);
    if (t->params) m_free(t->params);
    m_free(t);
}

static uint32_t ms_of(const struct media_track *t, uint64_t v)
{
    return (uint32_t)(v * 1000 / t->timescale);
}

/* ------------------------------------------------------------ open */

int media_open(struct media *m, media_read_fn read, void *ctx, uint64_t size)
{
    memset(m, 0, sizeof *m);
    m->read = read;
    m->ctx = ctx;
    m->size = size;

    /* find moov among the top boxes */
    uint64_t off = 0, moov_off = 0, moov_len = 0;
    uint8_t h[16];
    int is_mp4 = 0;
    while (off + 8 <= size) {
        if (read(ctx, off, h, 16) < 8) break;
        uint64_t sz = be32(h);
        uint32_t type = be32(h + 4);
        uint32_t hl = 8;
        if (sz == 1) { sz = be64(h + 8); hl = 16; }
        else if (sz == 0) sz = size - off;
        if (sz < hl) break;
        if (type == FOURCC('f', 't', 'y', 'p')) is_mp4 = 1;
        if (type == FOURCC('m', 'o', 'o', 'v')) { moov_off = off + hl; moov_len = sz - hl; break; }
        off += sz;
    }
    if (!moov_len) {
        fail(m, is_mp4 ? "Fichier MP4 incomplet (pas de sommaire moov)." : "Ce n'est pas un fichier MP4.");
        return -1;
    }
    if (moov_len > MOOV_MAX) { fail(m, "Sommaire MP4 trop grand."); return -1; }
    uint8_t *moov = m_alloc((size_t)moov_len);
    if (!moov) { fail(m, "Pas assez de m\xc3\xa9moire."); return -1; }
    if (read(ctx, moov_off, moov, (uint32_t)moov_len) != (long)moov_len) {
        m_free(moov);
        fail(m, "Lecture du fichier impossible.");
        return -1;
    }

    const uint8_t *p = moov, *end = moov + moov_len, *b, *next;
    uint32_t type, mvhd_scale = 0;
    uint64_t mvhd_dur = 0;
    while (box(p, end, &type, &b, &next)) {
        if (type == FOURCC('m', 'v', 'h', 'd') && next - b >= 32) {
            if (b[0] == 1) { mvhd_scale = be32(b + 20); mvhd_dur = be64(b + 24); }
            else { mvhd_scale = be32(b + 12); mvhd_dur = be32(b + 16); }
        } else if (type == FOURCC('t', 'r', 'a', 'k')) {
            struct media_track *t = m_alloc(sizeof *t);
            if (t) {
                memset(t, 0, sizeof *t);
                read_trak(t, b, next);
                int keep = (t->kind == 'v' && !m->video) || (t->kind == 'a' && !m->audio);
                if (keep && build(t) == 0) {
                    if (t->kind == 'v') m->video = t; else m->audio = t;
                } else {
                    track_free(t);
                }
            }
        }
        p = next;
    }
    /* the tables pointed into moov: they are copied out, moov can go */
    for (int k = 0; k < 2; k++) {
        struct media_track *t = k ? m->audio : m->video;
        if (t) t->stts = t->ctts = t->stsc = t->stsz = t->stco = t->stss = 0;
    }
    m_free(moov);
    if (mvhd_scale) m->duration_ms = (uint32_t)(mvhd_dur * 1000 / mvhd_scale);

    if (m->video && m->video->profile != 66) {              /* h264bsd reads Baseline only */
        const char *name = m->video->profile == 77 ? "Main" : m->video->profile == 100 ? "High" : "avanc\xc3\xa9";
        lc_snprintf(m->note, sizeof m->note,
                    "Image non lue : vid\xc3\xa9o H.264 en profil %s (seul le Baseline est lu).", name);
        if (!m->audio) { memcpy(m->error, m->note, sizeof m->note); track_free(m->video); m->video = 0; return -1; }
        track_free(m->video);
        m->video = 0;
    }
    if (m->video) {
        m->h264 = fm_h264_new();
        if (!m->h264) { fail(m, "D\xc3\xa9" "codeur vid\xc3\xa9o indisponible."); media_close(m); return -1; }
        m->has_video = 1;
        m->width = m->video->width;
        m->height = m->video->height;
    }
    if (m->audio) {
        uint32_t rate = 0, ch = 0;
        m->aac = fm_aac_new(m->audio->asc, m->audio->asc_len, &rate, &ch);
        if (m->aac && rate && ch) {
            m->has_audio = 1;
            m->rate = rate;
            m->channels = ch > 2 ? 2 : ch;
        } else {
            if (m->aac) fm_aac_free(m->aac);
            m->aac = 0;
        }
    }
    if (!m->has_video && !m->has_audio) {
        fail(m, "Aucune piste lisible : FarfaOS lit la vid\xc3\xa9o H.264 et le son AAC.");
        media_close(m);
        return -1;
    }
    if (!m->duration_ms) {
        struct media_track *t = m->video ? m->video : m->audio;
        m->duration_ms = t->n ? ms_of(t, t->time[t->n - 1]) : 0;
    }
    return 0;
}

void media_close(struct media *m)
{
    if (m->h264) fm_h264_free(m->h264);
    if (m->aac) fm_aac_free(m->aac);
    track_free(m->video);
    track_free(m->audio);
    if (m->nal) m_free(m->nal);
    if (m->abuf) m_free(m->abuf);
    if (m->vbuf) m_free(m->vbuf);
    memset(m, 0, sizeof *m);
}

/* ------------------------------------------------------------ playing */

static int grow(uint8_t **buf, uint32_t *cap, uint32_t need)
{
    if (need <= *cap) return 0;
    uint32_t c = need + (need >> 2) + 4096;
    uint8_t *n = m_alloc(c);
    if (!n) return -1;
    if (*buf) m_free(*buf);
    *buf = n;
    *cap = c;
    return 0;
}

void media_seek(struct media *m, uint32_t ms)
{
    struct media_track *v = m->video, *a = m->audio;
    if (v) {
        uint64_t want = (uint64_t)ms * v->timescale / 1000;
        uint32_t i = 0;
        for (uint32_t k = 0; k < v->n; k++) {
            if (v->time[k] > want) break;
            if (!v->key || v->key[k]) i = k;
        }
        m->vnext = i;
        if (m->h264) { fm_h264_free(m->h264); m->h264 = fm_h264_new(); }
    }
    if (a) {
        uint64_t want = (uint64_t)ms * a->timescale / 1000;
        uint32_t i = 0;
        while (i < a->n && a->time[i] < want) i++;
        m->anext = i;
    }
}

int media_next_picture(struct media *m, struct media_picture *pic)
{
    struct media_track *v = m->video;
    if (!v || !m->h264) return 0;
    while (m->vnext < v->n) {
        uint32_t i = m->vnext++;
        uint32_t sz = v->size[i];
        if (!sz || sz > SAMPLE_MAX) continue;
        /* the sample, its NALs given start codes; the parameter sets first after a start */
        uint32_t pre = i == 0 || (v->key && v->key[i]) ? v->params_len : 0;
        if (grow(&m->nal, &m->nal_cap, pre + sz * 2 + 64) || grow(&m->vbuf, &m->vbuf_cap, sz)) return 0;
        if (m->read(m->ctx, v->off[i], m->vbuf, sz) != (long)sz) return 0;
        uint8_t *o = m->nal;
        if (pre) { memcpy(o, v->params, pre); o += pre; }
        uint32_t p = 0;
        while (p + v->nal_len <= sz) {
            uint32_t len = 0;
            for (uint32_t k = 0; k < v->nal_len; k++) len = len << 8 | m->vbuf[p + k];
            p += v->nal_len;
            if (len > sz - p) break;
            o[0] = 0; o[1] = 0; o[2] = 0; o[3] = 1;
            memcpy(o + 4, m->vbuf + p, len);
            o += 4 + len;
            p += len;
        }
        uint32_t total = (uint32_t)(o - m->nal), at = 0, idle = 0;
        int got = 0;
        while (at < total && idle < 4) {
            uint32_t used = 0;
            int r = fm_h264_decode(m->h264, m->nal + at, total - at, &used);
            if (r == 1) got = 1;
            if (r < 0 && !used) break;
            if (!used) {                                /* headers or a picture done: the same NAL again */
                idle++;
                continue;
            }
            idle = 0;
            at += used;
        }
        if (!got) continue;
        const uint8_t *yuv = fm_h264_picture(m->h264);
        if (!yuv) continue;
        uint32_t w, h, cx, cy, cw, ch;
        fm_h264_size(m->h264, &w, &h, &cx, &cy, &cw, &ch);
        m->width = cw;
        m->height = ch;
        pic->y_stride = w;
        pic->c_stride = w / 2;
        pic->y = yuv + (size_t)cy * w + cx;
        pic->cb = yuv + (size_t)w * h + (size_t)(cy / 2) * (w / 2) + cx / 2;
        pic->cr = yuv + (size_t)w * h + (size_t)(w / 2) * (h / 2) + (size_t)(cy / 2) * (w / 2) + cx / 2;
        pic->time_ms = ms_of(v, v->time[i]);
        return 1;
    }
    return 0;
}

int media_next_sound(struct media *m, const int16_t **pcm, uint32_t *frames, uint32_t *time_ms)
{
    struct media_track *a = m->audio;
    if (!a || !m->aac) return 0;
    while (m->anext < a->n) {
        uint32_t i = m->anext++;
        uint32_t sz = a->size[i];
        if (!sz || sz > SAMPLE_MAX) continue;
        if (grow(&m->abuf, &m->abuf_cap, sz)) return 0;
        if (m->read(m->ctx, a->off[i], m->abuf, sz) != (long)sz) return 0;
        unsigned int count = 0, ch = 0;
        const short *s = fm_aac_decode(m->aac, m->abuf, sz, &count, &ch);
        if (!s || !count || !ch) continue;
        if (ch > 2) {                                   /* keep the first two */
            uint32_t f = count / ch;
            int16_t *d = (int16_t *)s;
            for (uint32_t k = 0; k < f; k++) { d[2 * k] = s[k * ch]; d[2 * k + 1] = s[k * ch + 1]; }
            count = f * 2;
            ch = 2;
        }
        if (ch != m->channels) continue;
        *pcm = s;
        *frames = count / ch;
        *time_ms = ms_of(a, a->time[i]);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ pictures */

static uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

void media_picture_to_rgb(const struct media *m, const struct media_picture *pic,
                          uint32_t *dst, uint32_t dst_stride, uint32_t dw, uint32_t dh)
{
    uint32_t sw = m->width, sh = m->height;
    if (!sw || !sh || !dw || !dh) return;
    uint32_t xs = (sw << 16) / dw, ys = (sh << 16) / dh;
    for (uint32_t y = 0; y < dh; y++) {
        uint32_t sy = (y * ys) >> 16;
        const uint8_t *yl = pic->y + (size_t)sy * pic->y_stride;
        const uint8_t *ul = pic->cb + (size_t)(sy / 2) * pic->c_stride;
        const uint8_t *vl = pic->cr + (size_t)(sy / 2) * pic->c_stride;
        uint32_t *o = dst + (size_t)y * dst_stride;
        uint32_t sx = 0;
        for (uint32_t x = 0; x < dw; x++, sx += xs) {
            uint32_t px = sx >> 16;
            /* BT.601, limited range */
            int c = ((int)yl[px] - 16) * 298;
            int d = (int)ul[px / 2] - 128, e = (int)vl[px / 2] - 128;
            uint8_t r = clamp8((c + 409 * e + 128) >> 8);
            uint8_t g = clamp8((c - 100 * d - 208 * e + 128) >> 8);
            uint8_t b = clamp8((c + 516 * d + 128) >> 8);
            o[x] = 0xFF000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | b;
        }
    }
}
