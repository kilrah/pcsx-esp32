/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_GPU_LIMIT_H
#define PCSX_GPU_LIMIT_H

#include <stdbool.h>
#include <stdint.h>

/* Whether to prefetch VRAM for the GPU thread, judged once per window of
   frames: on when CPU0 waits for the GPU thread (the GPU limits the frame
   rate), off when it does not wait and CPU1 idles (CPU0 limits). */
struct pcsx_gpu_limit
{
    bool started, on;
    uint32_t frame, wait_us, idle_us, time_us;
    /* windows since the last change, up to the hold */
    uint32_t since;
    /* the wait, CPU1 idle time and frame time per frame of the last window */
    uint32_t last_wait, last_idle, last_frame_us;
};

/* Takes the state the caller has, the frame count, the wait and idle totals
   and the time (microseconds, they may wrap). Returns the state for the
   next window at the end of a window, else -1. After a reset, or when the
   state is not the one returned last (a change the caller could not make),
   a new window starts in the caller's state. Update and reset run in one
   task. */
int pcsx_gpu_limit_update(struct pcsx_gpu_limit *limit, bool on, uint32_t frame,
        uint32_t wait_us, uint32_t idle_us, uint32_t time_us);
void pcsx_gpu_limit_reset(struct pcsx_gpu_limit *limit);

#endif
