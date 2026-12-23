/* make-live-image.c -- compress an IXFS volume for the live ISO.
 *
 * Usage: make-live-image IN.ixfs OUT.live
 * Format: include/boot/live_image.h. Built on the host with the vendored
 * LZ4 (src/libs/lz4/lz4.c); see scripts/make-iso.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/boot/live_image.h"
#include "../src/libs/lz4/lz4.h"
#include "../src/libs/lz4/lz4hc.h"

static int all_zero(const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: make-live-image IN.ixfs OUT.live\n"); return 2; }
    FILE *in = fopen(argv[1], "rb");
    if (!in) { perror(argv[1]); return 1; }
    fseek(in, 0, SEEK_END);
    long long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    if (size <= 0 || size % 512 || (unsigned long long)size > LIVE_IMAGE_MAX) {
        fprintf(stderr, "make-live-image: %s: bad size %lld\n", argv[1], size);
        return 1;
    }
    FILE *out = fopen(argv[2], "wb");
    if (!out) { perror(argv[2]); return 1; }
    struct live_image_header h = { LIVE_IMAGE_MAGIC, LIVE_IMAGE_VERSION, (unsigned long long)size,
                                   LIVE_IMAGE_CHUNK,
                                   (unsigned int)((size + LIVE_IMAGE_CHUNK - 1) / LIVE_IMAGE_CHUNK) };
    fwrite(&h, sizeof h, 1, out);
    unsigned char *buf = malloc(LIVE_IMAGE_CHUNK);
    int cap = LZ4_compressBound(LIVE_IMAGE_CHUNK);
    char *cbuf = malloc((size_t)cap);
    if (!buf || !cbuf) return 1;
    for (unsigned int c = 0; c < h.nchunks; c++) {
        size_t n = fread(buf, 1, LIVE_IMAGE_CHUNK, in);
        unsigned int clen = 0;
        if (!all_zero(buf, n)) {
            int r = LZ4_compress_HC((const char *)buf, cbuf, (int)n, cap, 9);
            if (r <= 0) { fprintf(stderr, "make-live-image: compression failed\n"); return 1; }
            clen = (unsigned int)r;
        }
        fwrite(&clen, 4, 1, out);
        if (clen) fwrite(cbuf, 1, clen, out);
    }
    if (fclose(out)) { perror(argv[2]); return 1; }
    fclose(in);
    return 0;
}
