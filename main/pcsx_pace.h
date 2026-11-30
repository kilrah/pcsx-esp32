/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PACE_H
#define PCSX_PACE_H

#include <stdbool.h>
#include <stdint.h>

/* The hold of the emulator at the frame boundary while the GPU thread
   limits the frame rate: the emulator then waits before a frame instead of
   at the flip inside it, so that the wait left at the flip is a small
   margin. A frame's slack is its hold and CPU0's wait in the flip requests
   inside retro_run (the wait the hold can move: not the syncs). A frame
   with a hold in which the GPU thread waited for commands came late (that
   costs one for one): its hold less that wait is a ceiling, which rises
   slowly and goes after 16 frames in a row without a hold. The next
   hold follows the median slack of the last 3 frames, under the ceiling:
   a single spike or dip does not move it (with CPU0 nearly full most
   frames have no slack and a few a large one), and the two queued flips
   cover a frame that comes late to the flip, so a dip costs nothing as
   long as the GPU thread does not wait. */
struct pcsx_pace
{
    /* the hold for the next frame, and the ceiling learned from late
       frames: a hold of a frame in which the GPU thread waited for commands
       less that wait, rising by 1/32 of the margin (at least 1) a frame
       without such a wait (UINT32_MAX: none), microseconds */
    uint32_t hold, ceiling;
    /* the last hold was cut by the ceiling (for the log) */
    bool ceiled;
    /* frames in a row without a hold, up to PCSX_PACE_RELEASE */
    uint32_t unheld;
    /* the slacks of the last two frames, the last first, microseconds */
    uint32_t slack[2];
};

/* Margin left at the flip and the most hold; holds under PCSX_PACE_MIN_US
   are not slept */
struct pcsx_pace_params
{
    uint32_t margin_us, cap_us;
};
#define PCSX_PACE_MARGIN_US 700
#define PCSX_PACE_CAP_US 4500
#define PCSX_PACE_MIN_US 200
/* A GPU thread wait during the hold under this is not taken as late (a
   wake or a stray wait; the two queued flips cover such a dip) */
#define PCSX_PACE_LATE_MIN_US 150
/* Frames in a row without a hold that end the ceiling: only a frame with a
   hold can be late because of it */
#define PCSX_PACE_RELEASE 16

/* After a frame: hold is the hold asked for it, held the time it took (only
   up to hold counts: an oversleep is no slack), wait CPU0's wait in the
   flip requests inside retro_run, idle the time the GPU thread waited for
   commands during the hold and the frame (a hold too long shows in both:
   the first commands come late). Returns the hold for the next frame:
   the median slack of the last 3 frames less the margin, under the
   ceiling, cut further by twice the margin's shortfall when the frame
   waited less than half the margin, up to the cap, 0 under the least. With gate false (frameskip skipping, no
   GPU thread output) it holds nothing. Without a GPU limit the wait is 0
   and the GPU thread idles through a hold: the hold goes at once. */
uint32_t pcsx_pace_next(struct pcsx_pace *pace, const struct pcsx_pace_params *params,
        uint32_t hold, uint32_t held, uint32_t wait, uint32_t idle, bool gate);
/* A state load, a reset or a restart: no hold until 2 frames tell */
void pcsx_pace_reset(struct pcsx_pace *pace);

#endif
