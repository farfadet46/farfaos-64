/* live_image.h -- the C: volume of the live ISO, compressed (FarfaOS 64)
 *
 * scripts/make-iso.sh writes it (tools/make-live-image.c), the loader reads
 * it into memory as an initrd= payload, and the kernel unpacks it into RAM
 * and mounts it as C: (src/kernel/fs/partition.c). Little-endian:
 *
 *   struct live_image_header
 *   then, for each chunk of LIVE_IMAGE_CHUNK bytes of the volume:
 *     uint32_t clen      0 = the chunk is all zero bytes (nothing follows)
 *     clen bytes         the chunk, LZ4 block format
 *
 * Shared by the host tool and the kernel: plain types only.
 */
#pragma once

#define LIVE_IMAGE_MAGIC   0x5649464cu      /* "LFIV" */
#define LIVE_IMAGE_VERSION 1u
#define LIVE_IMAGE_CHUNK   (1u << 20)        /* 1 MiB of the volume per chunk */
#define LIVE_IMAGE_MAX     (1024ull << 20)   /* a volume larger than 1 GiB is refused */

struct live_image_header {
    unsigned int       magic;               /* LIVE_IMAGE_MAGIC */
    unsigned int       version;             /* LIVE_IMAGE_VERSION */
    unsigned long long size;                /* volume bytes (a multiple of 512) */
    unsigned int       chunk;               /* LIVE_IMAGE_CHUNK */
    unsigned int       nchunks;             /* size / chunk, rounded up */
};
