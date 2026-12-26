/* chr_install.h -- puts Chromium under C:\Linux\chromium (chr_install.c) */
#pragma once

#include "kernel/types.h"

#define CHR_DIR  "C:\\Linux\\chromium"
#define CHR_EXE  CHR_DIR "\\chromium"
#define CHR_NEED (330u << 20)       /* free bytes the installation wants */

struct chr_install {
    volatile uint32_t done, total;  /* bytes of the package */
    volatile int      cancel;
    char              step[96];
    char              error[200];
};

int  chr_installed(void);
/* Free bytes on C:, 0 unknown. */
uint64_t chr_free_bytes(void);
/* Download, unpack and check; runs for minutes, in a thread. 0, or -1 with
 * error set. */
int  chr_install_run(struct chr_install *ci);
