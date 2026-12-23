/* ============================================================================
 * installer.h -- install FarfaOS 64 from the live ISO onto a PC's disk
 *
 * Only on the live system (C: in RAM, fs/partition.h partition_live_root):
 * the installer (a Lua program on the live C:'s desktop, Lua table
 * "installeur") lists the disks, then builds the chosen one from memory, on
 * a thread of its own: the build's disk skeleton and kernel.exe (loaded by
 * the loader as module= payloads) and the live C:, from which the installer
 * deletes itself first. Nothing is read from the boot media, so it works
 * however the ISO was booted (CD, stick, Ventoy).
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
