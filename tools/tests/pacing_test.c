/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* main/pcsx_pacing.c: waits at the game's rate, rate control by the speaker
   queue, late frames back to back for up to 12 frames, and the cases that
   drop lost time instead. */

#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "pcsx_pacing.h"

#define FPS 60.0
#define PERIOD (1000000.0 / FPS)

static int64_t now;

/* A frame that took run_us; returns the wait and lets it pass. */
static int64_t frame(struct pcsx_pacing *pacing, double run_us, float balance, float fill)
{
    now += (int64_t)run_us;
    int64_t wait = pcsx_pacing_next(pacing, now, balance, fill);
    assert(wait >= 0);
    now += wait;
    return wait;
}

int main(void)
{
    struct pcsx_pacing pacing;

    /* On time: each frame starts one period after the last. */
    now = 1000;
    pcsx_pacing_init(&pacing, FPS, now);
    int64_t start = now;
    for (int i = 0; i < 600; i++)
        frame(&pacing, 5000, 0, 1);
    assert(fabs((double)(now - start) - 600 * PERIOD) < 2);

    /* Rate control: 0.5% faster when empty, slower when above. */
    start = now;
    frame(&pacing, 0, -1, 0);
    assert(fabs((double)(now - start) - PERIOD * 0.995) < 1);
    start = now;
    frame(&pacing, 0, 1, 2);
    assert(fabs((double)(now - start) - PERIOD * 1.005) < 1);
    start = now;
    frame(&pacing, 0, 0.5f, 1.5f);
    assert(fabs((double)(now - start) - PERIOD * 1.0025) < 1);

    /* One frame 2.5 periods long: the next one runs back to back, then the
       game is on its old schedule again. */
    pcsx_pacing_restart(&pacing, now);
    start = now;
    assert(frame(&pacing, 2.5 * PERIOD, 0, 1) == 0);
    assert(frame(&pacing, 0, 0, 1) == 0);
    int64_t wait = frame(&pacing, 0, 0, 1);
    assert(wait > 0 && fabs((double)(now - start) - 3 * PERIOD) < 2);

    /* Slow game: each frame 1.5 periods; time is made up until 12 frames
       are lost, then the deadline restarts at now. */
    pcsx_pacing_restart(&pacing, now);
    int resets = 0;
    for (int i = 0; i < 100; i++)
    {
        double behind = (double)now - pacing.next_us;
        assert(frame(&pacing, 1.5 * PERIOD, 0, 0.5f) == 0);
        if (pacing.next_us == now)
            resets++;
        else
            assert(behind < 12 * PERIOD);
    }
    assert(resets >= 3 && resets <= 5);

    /* A late frame with the queue clearly above target or at twice it drops
       the lost time at once. */
    pcsx_pacing_restart(&pacing, now);
    assert(frame(&pacing, 2 * PERIOD, 0.21f, 1.2f) == 0 && pacing.next_us == now);
    assert(frame(&pacing, 0, 0, 1) > 0);
    pcsx_pacing_restart(&pacing, now);
    assert(frame(&pacing, 2 * PERIOD, 0, 2.0f) == 0 && pacing.next_us == now);
    pcsx_pacing_restart(&pacing, now);
    assert(frame(&pacing, 2 * PERIOD, 0.2f, 1.9f) == 0 && pacing.next_us < now);

    /* PAL rate */
    pcsx_pacing_init(&pacing, 50.0, now);
    start = now;
    frame(&pacing, 100, 0, 1);
    assert(fabs((double)(now - start) - 20000) < 1);
    /* Lateness: 0 at the deadline, the time past it after a long frame */
    pcsx_pacing_restart(&pacing, now);
    frame(&pacing, 0, 0, 1);
    assert(fabs(pcsx_pacing_late(&pacing, now)) < 1);
    now += (int64_t)(1.5 * pacing.period_us);
    pcsx_pacing_next(&pacing, now, 0, 1);
    assert(fabs(pcsx_pacing_late(&pacing, now) - 0.5 * pacing.period_us) < 2);
    printf("PASS\n");
    return 0;
}
