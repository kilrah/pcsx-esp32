/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_gpu_limit.h"

#define WINDOW 16
/* Longer gaps between calls, or a frame count that went back, restart. */
#define WINDOW_MAX (4 * WINDOW)
/* Per frame without prefetch: CPU0 waits this long when the GPU limits. */
#define ON_WAIT_US 1000
/* Per frame with prefetch: it goes off when CPU0 waits less than this and
   CPU1 idles enough for a GPU about 2 ms slower. */
#define KEEP_WAIT_US 250
#define FREE_IDLE_US 2000
/* Windows a state stays after a change */
#define HOLD 4

static void start_window(struct pcsx_gpu_limit *limit, uint32_t frame, uint32_t wait_us,
        uint32_t idle_us, uint32_t time_us)
{
    limit->frame = frame;
    limit->wait_us = wait_us;
    limit->idle_us = idle_us;
    limit->time_us = time_us;
}

int pcsx_gpu_limit_update(struct pcsx_gpu_limit *limit, bool on, uint32_t frame,
        uint32_t wait_us, uint32_t idle_us, uint32_t time_us)
{
    uint32_t frames = frame - limit->frame;

    if (!limit->started || on != limit->on)
    {
        /* After a reset the first window may decide; after a change the
           caller could not make, the hold counts from here. */
        limit->since = limit->started ? 0 : HOLD;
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
    limit->last_wait = wait;
    limit->last_idle = idle;
    limit->last_frame_us = (time_us - limit->time_us) / frames;
    start_window(limit, frame, wait_us, idle_us, time_us);

    if (limit->since < HOLD)
        limit->since++;
    bool change = limit->on ? wait < KEEP_WAIT_US && idle >= FREE_IDLE_US : wait >= ON_WAIT_US;
    if (change && limit->since >= HOLD)
    {
        limit->on = !limit->on;
        limit->since = 0;
    }
    return limit->on;
}

void pcsx_gpu_limit_reset(struct pcsx_gpu_limit *limit)
{
    limit->started = false;
}
