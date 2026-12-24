/* ============================================================================
 * hda.h -- Intel High Definition Audio: the sound of nearly every PC since
 * 2005, of QEMU (-device intel-hda -device hda-output) and of VirtualBox.
 *
 * Output only, 48 kHz, 16-bit stereo. The driver finds the controller, walks
 * its codecs for the analogue outputs (speakers, headphones, line out) and a
 * converter that reaches them, then plays a ring of DMA buffers in a loop;
 * a kernel thread keeps it filled from the mixer (kernel/audio.h).
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

/* Find and start the first controller with an analogue output: 0, or -1
 * (none, or it did not answer). Takes a few tens of milliseconds. */
int hda_init(void);

/* The device's name for Paramètres > Son ("Realtek ALC887", "QEMU"...), or
 * NULL when no controller plays. */
const char *hda_name(void);
