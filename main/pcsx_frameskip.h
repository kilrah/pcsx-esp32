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

#endif
