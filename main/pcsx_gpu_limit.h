/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_GPU_LIMIT_H
#define PCSX_GPU_LIMIT_H

#include <stdbool.h>
#include <stdint.h>

/* Whether to prefetch VRAM for the GPU thread, judged once per window of
   frames. The time CPU0 waits for the GPU thread and the idle time of CPU1
   suggest a change; a trial then alternates the two states window by
   window and keeps the one with the shorter frame time. */
struct pcsx_gpu_limit
{
    bool started, on, trying, was;
    uint32_t frame, wait_us, idle_us, time_us;
    uint32_t windows, changed, hold;
    /* trial: windows so far, the frame time sums with and without, and the
       wait sum without (per frame values) */
    unsigned trial_n;
    uint32_t sum_on, sum_off, wait_off;
    /* the wait, CPU1 idle time and frame time per frame of the last window */
    uint32_t last_wait, last_idle, last_frame_us;
    /* the last trial: mean frame times with and without prefetch, and 1 when
       it changed the state, 0 when it kept it, -1 for a window that ended
       none */
    uint32_t trial_on_us, trial_off_us;
    int8_t trial;
};

/* Takes the state the caller has, the frame count, the wait and idle totals
   and the time (microseconds, they may wrap). Returns the state for the
   next window at the end of a window, else -1. After a reset, or when the
   state is not the one returned last (a change the caller could not make),
   a new window starts in the caller's state and a trial ends without a
   result. Update and reset run in one task. */
int pcsx_gpu_limit_update(struct pcsx_gpu_limit *limit, bool on, uint32_t frame,
        uint32_t wait_us, uint32_t idle_us, uint32_t time_us);
void pcsx_gpu_limit_reset(struct pcsx_gpu_limit *limit);

#endif
