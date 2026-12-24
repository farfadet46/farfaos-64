/* media_glue.c -- see fmedia_glue.h. */
#include "../h264bsd/h264bsd_decoder.h"
#include "../faad2/include/neaacdec.h"
#include "fmedia_glue.h"

struct h264 {
    storage_t *s;
    const unsigned char *pic;
    unsigned int id;
};

void *fm_h264_new(void)
{
    struct h264 *d = malloc(sizeof *d);
    if (!d) return 0;
    d->s = h264bsdAlloc();
    d->pic = 0;
    d->id = 0;
    if (!d->s || h264bsdInit(d->s, 1) != 0) {          /* no reordering: baseline */
        if (d->s) h264bsdFree(d->s);
        free(d);
        return 0;
    }
    return d;
}

void fm_h264_free(void *p)
{
    struct h264 *d = p;
    if (!d) return;
    h264bsdShutdown(d->s);
    h264bsdFree(d->s);
    free(d);
}

int fm_h264_decode(void *p, unsigned char *data, unsigned int len, unsigned int *used)
{
    struct h264 *d = p;
    u32 rd = 0;
    d->pic = 0;
    u32 r = h264bsdDecode(d->s, data, len, d->id++, &rd);
    *used = rd;
    if (r == H264BSD_PIC_RDY) {
        u32 id, idr, err;
        d->pic = h264bsdNextOutputPicture(d->s, &id, &idr, &err);
        return d->pic ? 1 : 0;
    }
    if (r == H264BSD_HDRS_RDY) return 2;
    if (r == H264BSD_RDY) return 0;
    return -1;
}

const unsigned char *fm_h264_picture(void *p)
{
    return ((struct h264 *)p)->pic;
}

void fm_h264_size(void *p, unsigned int *w, unsigned int *h,
                  unsigned int *cx, unsigned int *cy, unsigned int *cw, unsigned int *ch)
{
    struct h264 *d = p;
    u32 crop = 0, l = 0, cwid = 0, t = 0, chei = 0;
    *w = h264bsdPicWidth(d->s) * 16;
    *h = h264bsdPicHeight(d->s) * 16;
    h264bsdCroppingParams(d->s, &crop, &l, &cwid, &t, &chei);
    if (crop && cwid && chei) { *cx = l; *cy = t; *cw = cwid; *ch = chei; }
    else { *cx = 0; *cy = 0; *cw = *w; *ch = *h; }
}

int fm_h264_profile(void *p)
{
    return (int)h264bsdProfile(((struct h264 *)p)->s);
}

void *fm_aac_new(const unsigned char *asc, unsigned int len, unsigned int *rate, unsigned int *channels)
{
    NeAACDecHandle h = NeAACDecOpen();
    if (!h) return 0;
    NeAACDecConfigurationPtr c = NeAACDecGetCurrentConfiguration(h);
    c->outputFormat = FAAD_FMT_16BIT;
    c->downMatrix = 1;                                      /* 5.1 -> stereo */
    NeAACDecSetConfiguration(h, c);
    unsigned long r = 0;
    unsigned char ch = 0;
    if (NeAACDecInit2(h, (unsigned char *)asc, len, &r, &ch) < 0) {
        NeAACDecClose(h);
        return 0;
    }
    *rate = (unsigned int)r;
    *channels = ch;
    return h;
}

void fm_aac_free(void *d)
{
    if (d) NeAACDecClose(d);
}

const short *fm_aac_decode(void *d, const unsigned char *frame, unsigned int len, unsigned int *count,
                           unsigned int *channels)
{
    NeAACDecFrameInfo info;
    memset(&info, 0, sizeof info);
    void *out = NeAACDecDecode(d, &info, (unsigned char *)frame, len);
    if (info.error || !out) { *count = 0; return 0; }
    *count = (unsigned int)info.samples;
    *channels = info.channels;
    return out;
}
