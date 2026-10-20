/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_gpu_limit.h"

#define WINDOW 16
/* Longer gaps between calls, or a frame count that went back, restart. */
#define WINDOW_MAX (4 * WINDOW)
/* Per frame: CPU0 waits this long when the GPU limits. */
#define LIMIT_WAIT_US 1000
/* Per frame: little wait, and CPU1 idle enough for a GPU about 2 ms slower. */
#define FREE_WAIT_US 250
#define FREE_IDLE_US 2000
/* Windows between changes; a change within twice the hold, or a trial that
   keeps the old state, doubles it. */
#define HOLD_MIN 4
#define HOLD_MAX 64
/* A trial runs the asked state and the old one in TRIAL windows in the
   order asked, old, old, asked: a scene that changes steadily adds the same
   to both. Prefetch stays on only when the mean frame time of its windows
   is 2 % below that of the others and CPU0 waited TRIAL_WAIT_US per frame
   in the windows without it: it can only help when the GPU limits. */
#define TRIAL 4
#define TRIAL_WAIT_US 500

static void start_window(struct pcsx_gpu_limit *limit, uint32_t frame, uint32_t wait_us,
        uint32_t idle_us, uint32_t time_us)
{
    limit->frame = frame;
    limit->wait_us = wait_us;
    limit->idle_us = idle_us;
    limit->time_us = time_us;
}

/* One trial window ended in state on with this frame time and wait per
   frame */
static void trial_window(struct pcsx_gpu_limit *limit, uint32_t frame_us, uint32_t wait)
{
    if (limit->on)
        limit->sum_on += frame_us;
    else
    {
        limit->sum_off += frame_us;
        limit->wait_off += wait;
    }
    unsigned n = ++limit->trial_n;
    if (n < TRIAL)
    {
        limit->on = limit->was ^ !(__builtin_popcount(n) & 1);
        return;
    }
    /* each state had TRIAL / 2 windows */
    bool on = (uint64_t)limit->sum_on * 100 < (uint64_t)limit->sum_off * 98 &&
            limit->wait_off >= TRIAL / 2 * TRIAL_WAIT_US;
    limit->trial_on_us = limit->sum_on / (TRIAL / 2);
    limit->trial_off_us = limit->sum_off / (TRIAL / 2);
    limit->trying = false;
    limit->trial = on != limit->was;
    limit->on = on;
    if (on == limit->was)
        limit->hold = limit->hold * 2 > HOLD_MAX ? HOLD_MAX : limit->hold * 2;
}

int pcsx_gpu_limit_update(struct pcsx_gpu_limit *limit, bool on, uint32_t frame,
        uint32_t wait_us, uint32_t idle_us, uint32_t time_us)
{
    uint32_t frames = frame - limit->frame;

    if (!limit->started || on != limit->on)
    {
        /* A trial without all its windows in the asked states ends without a
           result; the hold counts from here. */
        if (limit->trying)
            limit->changed = limit->windows;
        limit->trying = false;
        limit->on = on;
        limit->started = true;
        start_window(limit, frame, wait_us, idle_us, time_us);
        return -1;
    }
    if (frames > WINDOW_MAX)
    {
        start_window(limit, frame, wait_us, idle_us, time_us);
        return -1;
    }
    if (frames < WINDOW)
        return -1;
    uint32_t wait = (wait_us - limit->wait_us) / frames;
    uint32_t idle = (idle_us - limit->idle_us) / frames;
    uint32_t frame_us = (time_us - limit->time_us) / frames;
    start_window(limit, frame, wait_us, idle_us, time_us);
    limit->last_wait = wait;
    limit->last_idle = idle;
    limit->last_frame_us = frame_us;
    limit->trial = -1;

    uint32_t since = ++limit->windows - limit->changed;
    if (limit->trying)
    {
        trial_window(limit, frame_us, wait);
        return limit->on;
    }
    bool want = limit->on ? wait < FREE_WAIT_US && idle >= FREE_IDLE_US : wait >= LIMIT_WAIT_US;
    if (want && since >= limit->hold)
    {
        limit->hold = since < 2 * limit->hold ? limit->hold * 2 : HOLD_MIN;
        if (limit->hold > HOLD_MAX)
            limit->hold = HOLD_MAX;
        limit->changed = limit->windows + TRIAL;
        limit->was = limit->on;
        limit->on = !limit->on;
        limit->trying = true;
        limit->trial_n = 0;
        limit->sum_on = limit->sum_off = limit->wait_off = 0;
    }
    return limit->on;
}

void pcsx_gpu_limit_reset(struct pcsx_gpu_limit *limit)
{
    limit->started = false;
}
