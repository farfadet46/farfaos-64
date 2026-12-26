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
#define LIVE_IMAGE_MAX     (4096ull << 20)   /* a volume larger than 4 GiB is refused */

struct live_image_header {
    unsigned int       magic;               /* LIVE_IMAGE_MAGIC */
    unsigned int       version;             /* LIVE_IMAGE_VERSION */
    unsigned long long size;                /* volume bytes (a multiple of 512) */
    unsigned int       chunk;               /* LIVE_IMAGE_CHUNK */
    unsigned int       nchunks;             /* size / chunk, rounded up */
};

/* ---- The installer's disk skeleton (live ISO: \boot\install.skl) ----------
 *
 * The build's system disk with its two IXFS slots and the two copies of
 * kernel.exe zeroed, in the chunk format above, then this trailer. The live
 * installer (src/desktop/installer.c) writes it, writes kernel.exe (loaded
 * by the loader as a module= payload) at fill_off[], and copies the live C:
 * into both slots. tools/farfaos/make_skeleton.py writes it. */
#define INSTALL_SKEL_MAGIC   0x4c454b53u      /* "SKEL" */
#define INSTALL_SKEL_VERSION 1u
#define INSTALL_SKEL_FILLS   4u

struct install_skel_trailer {
    unsigned int       magic;               /* INSTALL_SKEL_MAGIC */
    unsigned int       version;             /* INSTALL_SKEL_VERSION */
    unsigned long long disk_size;           /* = the image's size */
    unsigned long long slot_off[2], slot_size[2];   /* IXFS slot A, B (bytes) */
    unsigned long long kernel_size;         /* kernel.exe, bytes */
    unsigned long long kernel_fnv;          /* its FNV-1a 64 */
    unsigned int       nfills, pad;
    unsigned long long fill_off[INSTALL_SKEL_FILLS];   /* where kernel.exe goes */
};
