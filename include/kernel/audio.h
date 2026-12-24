/* ============================================================================
 * audio.h -- the sound mixer.
 *
 * Up to AUDIO_STREAMS streams play at once, each from a ring of one second
 * at 48 kHz stereo: whatever its rate and channels, a stream is resampled
 * when written. The output driver (drivers/hda.h) pulls mixed frames with
 * audio_mix(); the general volume and mute (Paramètres > Son) apply there.
 * A stream belongs to a task: when the task ends, its stream goes.
 * ============================================================================ */
#pragma once

#include "kernel/types.h"

#define AUDIO_RATE     48000u
#define AUDIO_STREAMS  8

/* A stream for samples at `rate` Hz (8000-192000), 1 or 2 channels:
 * its number (>= 0), or -1. owner: the task's pid (0: the kernel's). */
int      audio_open(uint32_t rate, uint32_t channels, uint32_t owner_pid, uint64_t owner_born);
/* Up to `frames` frames of 16-bit samples (interleaved when stereo): how
 * many were taken (fewer when the ring is full: write the rest later). */
uint32_t audio_write(int s, const int16_t *pcm, uint32_t frames);
/* Frames still waiting to be heard (at 48 kHz). */
uint32_t audio_queued(int s);
/* Stop at once (pause): the queued frames are dropped. */
void     audio_flush(int s);
void     audio_close(int s);
/* Its channels (1 or 2; 0: no such stream). */
uint32_t audio_channels(int s);
/* The owner of stream s, to check a program's own stream. */
int      audio_owned_by(int s, uint32_t pid);

/* General volume 0-100 and mute (Paramètres > Son). */
void     audio_set_volume(uint32_t vol, int muted);
uint32_t audio_volume(void);
int      audio_muted(void);

/* The driver: mix `frames` stereo frames into out (silence when nothing
 * plays). From the driver's thread only. */
void     audio_mix(int16_t *out, uint32_t frames);
/* 1 once an output plays (hda_init succeeded). */
int      audio_present(void);
void     audio_set_present(int on);

/* Desktop start: find the sound hardware, in a thread of its own. */
void     audio_start(void);
