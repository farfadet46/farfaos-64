/* fmedia_glue.h -- the two video decoders behind plain functions, so that
 * src/desktop/apps/media.c needs none of their headers (media_glue.c is
 * built with this port's small C library, the callers with FarfaOS's). */
#ifndef FARFA_FMEDIA_GLUE_H
#define FARFA_FMEDIA_GLUE_H

/* H.264 (h264bsd): a byte stream with start codes in, pictures out. */
void *fm_h264_new(void);
void fm_h264_free(void *d);
/* 1 a picture is ready, 2 headers read, 0 data used up, -1 error;
 * *used: bytes taken from data. */
int fm_h264_decode(void *d, unsigned char *data, unsigned int len, unsigned int *used);
/* the picture ready (planar 4:2:0, decoded size), or 0 */
const unsigned char *fm_h264_picture(void *d);
/* decoded size, and the part shown (cropping) */
void fm_h264_size(void *d, unsigned int *w, unsigned int *h,
                  unsigned int *cx, unsigned int *cy, unsigned int *cw, unsigned int *ch);
int fm_h264_profile(void *d);

/* AAC (FAAD2): AudioSpecificConfig in, 16-bit interleaved samples out. */
void *fm_aac_new(const unsigned char *asc, unsigned int len, unsigned int *rate, unsigned int *channels);
void fm_aac_free(void *d);
/* samples (all channels) in *count, or 0 on an error */
const short *fm_aac_decode(void *d, const unsigned char *frame, unsigned int len, unsigned int *count,
                           unsigned int *channels);

#endif
