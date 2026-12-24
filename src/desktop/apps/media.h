/* media.h -- MP4 videos for FarfaOS 64 programs: the file's boxes read with
 * FarfaOS's own demuxer, H.264 pictures decoded by h264bsd and AAC sound by
 * FAAD2 (src/libs). Used by the Lecteur and by the Navigateur's <video>.
 *
 * The file is read through a function of the caller's, so it can be a file
 * on a disk as well as a download in memory. */
#ifndef FARFA_MEDIA_H
#define FARFA_MEDIA_H

#ifdef MEDIA_HOST_TEST
#include <stdint.h>
#else
#include "kernel/types.h"
#endif

/* Read n bytes at off into buf: the number read (less at the end). */
typedef long (*media_read_fn)(void *ctx, uint64_t off, void *buf, uint32_t n);

struct media_track;                      /* media.c */

struct media {
    media_read_fn read;
    void *ctx;
    uint64_t size;
    uint32_t duration_ms;
    char error[96];                      /* why media_open failed, in French */
    char note[96];                       /* what is not played (the picture of a High profile video...) */

    /* video: 0 when the file has none */
    int has_video;
    uint32_t width, height;              /* the picture as shown (after cropping) */
    struct media_track *video;
    void *h264;                          /* storage_t of h264bsd */
    uint32_t vnext;                      /* next sample to decode */
    uint8_t *nal;                        /* a sample turned into a byte stream */
    uint32_t nal_cap;
    uint8_t *vbuf;                       /* the sample as read */
    uint32_t vbuf_cap;

    /* sound: 0 when the file has none (or it is not AAC) */
    int has_audio;
    uint32_t rate, channels;             /* what the decoder gives */
    struct media_track *audio;
    void *aac;                           /* NeAACDecHandle */
    uint32_t anext;
    uint8_t *abuf;
    uint32_t abuf_cap;
};

/* 0, or -1 with m->error set. */
int media_open(struct media *m, media_read_fn read, void *ctx, uint64_t size);
void media_close(struct media *m);

/* Go to ms: video from the key frame at or before it, sound from it. */
void media_seek(struct media *m, uint32_t ms);

/* The next picture: 1 and its planes (Y, then Cb and Cr at half size) with
 * the time it is shown at; 0 at the end. y_stride is the decoded width;
 * the planes start at the cropped corner. */
struct media_picture {
    const uint8_t *y, *cb, *cr;
    uint32_t y_stride, c_stride;
    uint32_t time_ms;
};
int media_next_picture(struct media *m, struct media_picture *pic);

/* The next piece of sound: 1, 16-bit samples interleaved (m->channels per
 * frame), *frames of them, and the time they start at; 0 at the end. The
 * samples stay valid until the next call. */
int media_next_sound(struct media *m, const int16_t **pcm, uint32_t *frames, uint32_t *time_ms);

/* The picture as 32-bit pixels 0xFFRRGGBB, scaled to dw x dh into dst
 * (dst_stride pixels a line). */
void media_picture_to_rgb(const struct media *m, const struct media_picture *pic,
                          uint32_t *dst, uint32_t dst_stride, uint32_t dw, uint32_t dh);

#endif
