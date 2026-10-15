/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_frames.h"

static int oldest(const struct p4_nano_frames *frames, enum p4_nano_frame_state state)
{
    int index = -1;

    for (int i = 0; i < P4_NANO_FRAMES; i++)
        if (frames->state[i] == state && (index < 0 ||
                (int)(frames->order[i] - frames->order[index]) < 0))
            index = i;
    return index;
}

int p4_nano_frames_acquire(struct p4_nano_frames *frames, bool drop, bool *dropped)
{
    int index = oldest(frames, P4_NANO_FRAME_FREE);

    *dropped = false;
    if (index < 0 && drop)
    {
        index = oldest(frames, P4_NANO_FRAME_READY);
        *dropped = index >= 0;
    }
    if (index >= 0)
        frames->state[index] = P4_NANO_FRAME_CONVERTING;
    return index;
}

void p4_nano_frames_ready(struct p4_nano_frames *frames, int index)
{
    frames->state[index] = P4_NANO_FRAME_READY;
    frames->order[index] = frames->next_order++;
}

int p4_nano_frames_take(struct p4_nano_frames *frames)
{
    int index = oldest(frames, P4_NANO_FRAME_READY);

    if (index >= 0)
        frames->state[index] = P4_NANO_FRAME_SCALING;
    return index;
}

void p4_nano_frames_untake(struct p4_nano_frames *frames, int index)
{
    frames->state[index] = P4_NANO_FRAME_READY;
}

void p4_nano_frames_release(struct p4_nano_frames *frames, int index)
{
    frames->state[index] = P4_NANO_FRAME_FREE;
}
