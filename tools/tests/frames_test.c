/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "p4_nano_frames.c"

int main(void)
{
    struct p4_nano_frames frames = {0};
    bool dropped;

    /* Two converted frames wait in order; the PPA takes the older. */
    int a = p4_nano_frames_acquire(&frames, true, &dropped);
    assert(a >= 0 && !dropped);
    p4_nano_frames_ready(&frames, a);
    int b = p4_nano_frames_acquire(&frames, true, &dropped);
    assert(b >= 0 && b != a && !dropped);
    p4_nano_frames_ready(&frames, b);
    assert(p4_nano_frames_take(&frames) == a);

    /* With one scaling and one ready, a new frame replaces the ready one. */
    assert(p4_nano_frames_acquire(&frames, false, &dropped) == -1 && !dropped);
    assert(p4_nano_frames_acquire(&frames, true, &dropped) == b && dropped);
    p4_nano_frames_ready(&frames, b);

    /* A take that cannot start goes back; a finished scale frees its buffer. */
    p4_nano_frames_release(&frames, a);
    assert(p4_nano_frames_take(&frames) == b);
    p4_nano_frames_untake(&frames, b);
    assert(p4_nano_frames_take(&frames) == b);
    assert(p4_nano_frames_take(&frames) == -1);
    p4_nano_frames_release(&frames, b);
    assert(p4_nano_frames_acquire(&frames, false, &dropped) >= 0 && !dropped);

    /* The order counter can wrap. */
    frames = (struct p4_nano_frames){.next_order = UINT32_MAX};
    a = p4_nano_frames_acquire(&frames, true, &dropped);
    p4_nano_frames_ready(&frames, a);
    b = p4_nano_frames_acquire(&frames, true, &dropped);
    p4_nano_frames_ready(&frames, b);
    assert(p4_nano_frames_take(&frames) == a);
    puts("frames OK");
    return 0;
}
