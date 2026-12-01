/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_frameskip.h"

#include <stdio.h>
#include <string.h>

#define STRETCH_WEIGHT 5.0f

const char *pcsx_frameskip_option(struct pcsx_frameskip *state, const char *key, int rate,
        unsigned threshold, uint32_t changes, bool quiet)
{
    if (quiet)
        rate = 0;
    if (!strcmp(key, "pcsx_rearmed_frameskip_type"))
    {
        state->changes = changes;
        if (state->rate != rate)
            pcsx_frameskip_target_reset(state);
        state->rate = rate;
        return rate == 0 ? "disabled" : "auto_threshold";
    }
    if (!strcmp(key, "pcsx_rearmed_frameskip_threshold"))
    {
        /* Only our display-start hook can force a skip for a target. */
        if (rate > 0)
            return "0";
        snprintf(state->text, sizeof(state->text), "%u", threshold);
        return state->text;
    }
    return NULL;
}

bool pcsx_frameskip_update(const struct pcsx_frameskip *state, int rate, uint32_t changes,
        bool quiet)
{
    return changes != state->changes || (quiet ? 0 : rate) != state->rate;
}

unsigned pcsx_frameskip_occupancy(float fill, float stretch)
{
    float scale = 1.0f - STRETCH_WEIGHT * (stretch - 1.0f);
    float level = fill * (scale < 1.0f ? scale : 1.0f);

    return level >= 1.0f ? 100 : level > 0.0f ? (unsigned)(level * 100.0f) : 0;
}

/* gpulib's FRAMESKIP_MAX_FLIP_DELAY: a longer gap turns frameskip off */
#define FLIP_DELAY_MAX 5
#define TARGET_SKIP_MAX 3

void pcsx_frameskip_target_reset(struct pcsx_frameskip *state)
{
    state->credit = 0;
    state->vrate = 0;
    state->skipped = 0;
}

bool pcsx_frameskip_target(struct pcsx_frameskip *state, uint32_t gap, unsigned vrate)
{
    if (!gap || state->rate <= 0)
        return false;
    if (gap > FLIP_DELAY_MAX || vrate != state->vrate)
    {
        pcsx_frameskip_target_reset(state);
        state->vrate = vrate;
        return false;
    }

    /* Credit is in units of 1 / vrate of a drawn image. */
    unsigned credit = state->credit + state->rate * gap;
    if (credit < vrate && state->skipped < TARGET_SKIP_MAX)
    {
        state->credit = credit;
        state->skipped++;
        return true;
    }
    credit = credit >= vrate ? credit - vrate : 0;
    state->credit = credit > vrate ? vrate : credit;
    state->skipped = 0;
    return false;
}

bool pcsx_frameskip_skip_ended(int set, bool active, uint32_t last, uint32_t now)
{
    uint32_t delay = now - last;

    return set && active && delay && delay <= FLIP_DELAY_MAX;
}

unsigned pcsx_frameskip_late_occupancy(double late_us, double period_us)
{
    if (late_us <= 0.0)
        return 100;
    return late_us >= period_us ? 0 : (unsigned)(100.0 * (1.0 - late_us / period_us));
}

/* Longest image interval learned from display starts, in vblanks: the
   core's longest flip gap that still skips */
#define VBLANKS_MAX 5
/* Older requests are taken as lost. */
#define AGE_MAX_US 1000000.0

void pcsx_frameskip_gpu_reset(struct pcsx_frameskip_gpu *gpu)
{
    gpu->epoch++;
    gpu->skipping = false;
}

void pcsx_frameskip_gpu_request(struct pcsx_frameskip_gpu *gpu, int64_t now_us)
{
    uint32_t seq = ++gpu->requested;
    struct pcsx_frameskip_request *request = &gpu->request[seq % PCSX_FRAMESKIP_REQUESTS];

    request->seq = seq;
    request->epoch = gpu->epoch;
    request->us = now_us;
}

bool pcsx_frameskip_gpu_display(struct pcsx_frameskip_gpu *gpu, int set, bool before,
        bool after, uint32_t last, uint32_t now)
{
    uint32_t delay = now - last;

    /* The core skips the frame a display start begins while active. */
    if (delay)
        gpu->skipping = set && after;
    if (delay && delay <= VBLANKS_MAX)
    {
        gpu->vblanks = delay > gpu->gap ? delay : gpu->gap;
        gpu->gap = delay;
    }
    return pcsx_frameskip_skip_ended(set, before, last, now);
}

unsigned pcsx_frameskip_gpu_occupancy(struct pcsx_frameskip_gpu *gpu, uint32_t retired,
        int64_t now_us, double period_us)
{
    uint32_t pending = gpu->requested - retired, seq = retired + 1;

    if (!pending || !gpu->vblanks)
        return 100;
    /* The call making a third request returns only after it is queued. */
    if (pending > 2)
    {
        gpu->invalid++;
        return 100;
    }
    const struct pcsx_frameskip_request *request = &gpu->request[seq % PCSX_FRAMESKIP_REQUESTS];
    if (request->seq != seq)
    {
        gpu->invalid++;
        return 100;
    }
    if (request->epoch != gpu->epoch)
        return 100;
    double image_us = gpu->vblanks * period_us;
    double age = (double)(now_us - request->us);
    if (age < 0.0 || age > AGE_MAX_US)
    {
        gpu->invalid++;
        return 100;
    }
    /* Games of 2-5 vblanks get one more frame, so one image a little over
       its interval does not cause a skip. */
    if (gpu->vblanks > 1)
        age -= period_us;
    if (age <= 0.0)
        return 100;
    return age >= 2.0 * image_us ? 0 : (unsigned)(100.0 * (1.0 - age / (2.0 * image_us)));
}

void pcsx_frameskip_gpu_wait(struct pcsx_frameskip_gpu *gpu, uint32_t wait_us, uint32_t epoch)
{
    gpu->wait_us = wait_us;
    gpu->wait_epoch = epoch;
}

unsigned pcsx_frameskip_wait_occupancy(const struct pcsx_frameskip_gpu *gpu, double period_us)
{
    if (!gpu->wait_us || gpu->wait_epoch != gpu->epoch)
        return 100;
    return gpu->wait_us >= period_us ? 0 : (unsigned)(100.0 * (1.0 - gpu->wait_us / period_us));
}

unsigned pcsx_frameskip_gpu_level(struct pcsx_frameskip_gpu *gpu, unsigned occupancy,
        bool signals, uint32_t retired, int64_t now_us, double period_us)
{
    if (signals != gpu->signals)
        pcsx_frameskip_gpu_reset(gpu);
    gpu->signals = signals;
    if (!signals)
        return occupancy;
    /* No skip decision while a frame is being skipped: no two in a row */
    if (gpu->skipping)
        return 100;
    unsigned age = pcsx_frameskip_gpu_occupancy(gpu, retired, now_us, period_us);
    unsigned wait = pcsx_frameskip_wait_occupancy(gpu, period_us);
    if (age > wait)
        age = wait;
    return occupancy < age ? occupancy : age;
}
