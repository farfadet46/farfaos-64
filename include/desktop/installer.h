/* ============================================================================
 * installer.h -- install FarfaOS 64 from the live ISO onto a PC's disk
 *
 * Only on the live system (C: in RAM, fs/partition.h partition_live_root):
 * the installer (a Lua program on the live C:'s desktop, Lua table
 * "installeur") lists the disks, then copies the system disk carried by the
 * ISO (INSTALL.IMG, include/boot/live_image.h) onto the chosen one, on a
 * thread of its own. The installed disk is the build's system disk as it was
 * made: the installer is not on it.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

struct inst_disk {
    char     name[16];        /* the block device ("sata0", "nvme0", ...) */
    char     kind[40];        /* "Disque SATA", "SSD NVMe", ... */
    uint64_t bytes;
    int      fits;            /* large enough for the system */
};

enum { INST_IDLE = 0, INST_RUNNING, INST_DONE, INST_FAILED };

/* 1 when the installer can run: a live boot whose ISO carries INSTALL.IMG. */
int inst_available(void);
/* Bytes the system needs on a disk (0 when not available). */
uint64_t inst_needed(void);
/* The disks it may write: whole disks, writable, 512-byte sectors, not the
 * boot media. Returns the count (at most max). */
int inst_list_disks(struct inst_disk *out, int max);
/* Start writing the system to the disk named. 0, or -1 with a message. */
int inst_start(const char *disk, char *err, uint32_t errcap);
/* Where it is: INST_*, bytes written of total, the message of a failure. */
int inst_status(uint64_t *done, uint64_t *total, char *err, uint32_t errcap);
