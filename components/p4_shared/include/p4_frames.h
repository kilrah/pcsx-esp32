/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_FRAMES_H
#define P4_FRAMES_H

#include <stdbool.h>

/* Source buffers between conversion and the PPA. The caller locks. */
#define P4_FRAMES 2

enum p4_frame_state
{
    P4_FRAME_FREE,
    P4_FRAME_CONVERTING,
    P4_FRAME_READY,
    P4_FRAME_SCALING
};

struct p4_frames
{
    enum p4_frame_state state[P4_FRAMES];
    unsigned order[P4_FRAMES], next_order;
};

/* Returns a free buffer, else, if dropping, the oldest ready one, which is
   then dropped; -1 if none. */
int p4_frames_acquire(struct p4_frames *frames, bool drop, bool *dropped);
void p4_frames_ready(struct p4_frames *frames, int index);
/* Returns the oldest ready buffer for scaling, or -1. */
int p4_frames_take(struct p4_frames *frames);
/* Gives a taken buffer back before scaling starts. */
void p4_frames_untake(struct p4_frames *frames, int index);
/* Frees a converting or scaling buffer. */
void p4_frames_release(struct p4_frames *frames, int index);

#endif
