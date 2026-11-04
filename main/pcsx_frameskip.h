/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_FRAMESKIP_H
#define PCSX_FRAMESKIP_H

#include <stdbool.h>
#include <stdint.h>

/* The core's frameskip options from the board's choice: 0 off, -1 auto
   (skip while the speaker queue, less its stretch, is below the threshold),
   1-9 frames skipped after each drawn one. Measured ranges run without it. */
struct pcsx_frameskip
{
    char text[12];
    /* What the core last read: the board's change count and the frames
       in effect */
    uint32_t changes;
    int frames;
};

/* The value of a frameskip option, or NULL for other keys and for the
   interval outside fixed frameskip. */
const char *pcsx_frameskip_option(struct pcsx_frameskip *state, const char *key, int frames,
        unsigned threshold, uint32_t changes, bool quiet);
/* True when the choice, or the frames in effect, changed since the core
   last read the options. A measured range with frameskip off changes
   nothing: the core then does not reconfigure the GPU. */
bool pcsx_frameskip_update(const struct pcsx_frameskip *state, int frames, uint32_t changes,
        bool quiet);
/* Queue level for Auto: reduced by 5% of its original value for each 1%
   of stretch, then clamped to 0..100. Stretch below 1 does not raise it. */
unsigned pcsx_frameskip_occupancy(float fill, float stretch);
/* Queue level for Auto without sound, from how late the frame starts:
   100 on time, falling to 0 at one frame period late. */
unsigned pcsx_frameskip_late_occupancy(double late_us, double period_us);

/* True when a GPU status write ended a frame frameskip skipped: the core
   decided at a display start in a later frame, at most 5 frames after the
   last one, with frameskip set and active. last and now are the core's
   last flip frame before and after the write. */
bool pcsx_frameskip_skip_ended(int set, bool active, uint32_t last, uint32_t now);

/* Flip requests to the GPU thread for Auto: their sequence, the time each
   was made and the image interval of the game. Requests of an older epoch
   are not judged. Used by the frontend task only. */
#define PCSX_FRAMESKIP_REQUESTS 4
struct pcsx_frameskip_gpu
{
    uint32_t requested, epoch;
    struct pcsx_frameskip_request
    {
        uint32_t seq, epoch;
        int64_t us;
    } request[PCSX_FRAMESKIP_REQUESTS];
    /* vblanks between the game's display starts: the longer of the last
       two gaps, 0 until known */
    unsigned vblanks, gap;
    /* the last display start began a frame the core skips */
    bool skipping;
    /* whether the last level used the GPU signals */
    bool signals;
    /* requests judged invalid: count mismatch, negative or stale age */
    uint32_t invalid;
    /* CPU0's waits for the GPU thread in the last frame, and the epoch
       the frame started in */
    uint32_t wait_us, wait_epoch;
};

/* Marks the samples taken so far as invalid; requests keep their count.
   Clears skipping. */
void pcsx_frameskip_gpu_reset(struct pcsx_frameskip_gpu *gpu);
void pcsx_frameskip_gpu_request(struct pcsx_frameskip_gpu *gpu, int64_t now_us);
/* A GPU status write moved the core's last flip frame from last to now;
   before and after are gpulib's frameskip active around it. A new display
   start sets skipping from after. Gaps of 1-5 vblanks set the image
   interval. Returns pcsx_frameskip_skip_ended(set, before, last, now). */
bool pcsx_frameskip_gpu_display(struct pcsx_frameskip_gpu *gpu, int set, bool before,
        bool after, uint32_t last, uint32_t now);
/* Pressure from the age of the oldest request not yet retired: 100 with
   none, no known interval or no valid sample, falling to 0 at two image
   intervals. With 2-5 vblanks the age counts from one frame later. A low
   threshold skips later: at 10-20 a 2-vblank game first waits for the GPU. */
unsigned pcsx_frameskip_gpu_occupancy(struct pcsx_frameskip_gpu *gpu, uint32_t retired,
        int64_t now_us, double period_us);
/* The wait of a frame that started in the given epoch */
void pcsx_frameskip_gpu_wait(struct pcsx_frameskip_gpu *gpu, uint32_t wait_us, uint32_t epoch);
/* Pressure from the last frame's wait, whatever requests are pending: 100
   without waits or for a frame not wholly in this epoch, 0 at one frame
   period. */
unsigned pcsx_frameskip_wait_occupancy(const struct pcsx_frameskip_gpu *gpu, double period_us);
/* Auto's level before a frame from the frontend's level. Without the GPU
   signals it is unchanged, so Auto works as with the core's own interval.
   With them: 100 while a frame is being skipped (no two in a row), else
   the lowest of the three. A change of signals resets the samples. */
unsigned pcsx_frameskip_gpu_level(struct pcsx_frameskip_gpu *gpu, unsigned occupancy,
        bool signals, uint32_t retired, int64_t now_us, double period_us);

#endif
