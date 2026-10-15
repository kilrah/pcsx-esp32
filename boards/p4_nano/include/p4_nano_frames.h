/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_FRAMES_H
#define P4_NANO_FRAMES_H

#include <stdbool.h>

/* Source buffers between conversion and the PPA. The caller locks. */
#define P4_NANO_FRAMES 2

enum p4_nano_frame_state
{
    P4_NANO_FRAME_FREE,
    P4_NANO_FRAME_CONVERTING,
    P4_NANO_FRAME_READY,
    P4_NANO_FRAME_SCALING
};

struct p4_nano_frames
{
    enum p4_nano_frame_state state[P4_NANO_FRAMES];
    unsigned order[P4_NANO_FRAMES], next_order;
};

/* Returns a free buffer, else, if dropping, the oldest ready one, which is
   then dropped; -1 if none. */
int p4_nano_frames_acquire(struct p4_nano_frames *frames, bool drop, bool *dropped);
void p4_nano_frames_ready(struct p4_nano_frames *frames, int index);
/* Returns the oldest ready buffer for scaling, or -1. */
int p4_nano_frames_take(struct p4_nano_frames *frames);
/* Gives a taken buffer back before scaling starts. */
void p4_nano_frames_untake(struct p4_nano_frames *frames, int index);
/* Frees a converting or scaling buffer. */
void p4_nano_frames_release(struct p4_nano_frames *frames, int index);

#endif
