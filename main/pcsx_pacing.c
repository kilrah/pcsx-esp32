/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_pacing.h"

/* Largest frame rate change for the speaker queue (d in Arntzen's
   "Dynamic Rate Control for Retro Game Emulators") */
#define RATE_CONTROL 0.005
/* About 200 ms: covers the late frames of a scene change. */
#define CATCH_UP_FRAMES 12
/* Queue surplus against its target that ends a catch-up: about one frame
   of sound over a 100 ms target */
#define CATCH_UP_SURPLUS 0.2f

void pcsx_pacing_init(struct pcsx_pacing *pacing, double fps, int64_t now_us)
{
    pacing->period_us = 1000000.0 / fps;
    pacing->next_us = now_us;
}

void pcsx_pacing_restart(struct pcsx_pacing *pacing, int64_t now_us)
{
    pacing->next_us = now_us;
}

int64_t pcsx_pacing_next(struct pcsx_pacing *pacing, int64_t now_us, float balance, float fill)
{
    /* Dynamic rate control: up to 0.5% faster while the queue is below its
       target, slower while above. */
    pacing->next_us += pacing->period_us * (1.0 + RATE_CONTROL * balance);
    double wait = pacing->next_us - now_us;

    /* Late frames are made up by running the next ones back to back, so
       sound keeps up; past the limit the lost time is dropped. With the
       queue clearly above its target or at twice it, there is nothing to
       make up. */
    if (wait <= -pacing->period_us * CATCH_UP_FRAMES
            || (wait <= 0 && (balance > CATCH_UP_SURPLUS || fill >= 2.0f)))
    {
        pacing->next_us = now_us;
        return 0;
    }
    return wait > 0 ? (int64_t)wait : 0;
}

double pcsx_pacing_late(const struct pcsx_pacing *pacing, int64_t now_us)
{
    return now_us - pacing->next_us;
}
