/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_pace.h"

static uint32_t median3(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t lo = a < b ? a : b, hi = a < b ? b : a;

    return c < lo ? lo : c > hi ? hi : c;
}

uint32_t pcsx_pace_next(struct pcsx_pace *pace, const struct pcsx_pace_params *params,
        uint32_t hold, uint32_t held, uint32_t wait, uint32_t idle, bool gate)
{
    if (!gate)
    {
        pcsx_pace_reset(pace);
        return 0;
    }
    uint32_t asked = held < hold ? held : hold;

    /* frames without a hold: the GPU thread's waits are not the hold's (a
       load, a light scene), and a long run of them ends the ceiling */
    pace->unheld = asked ? 0 : pace->unheld < PCSX_PACE_RELEASE ? pace->unheld + 1 : pace->unheld;
    if (pace->unheld >= PCSX_PACE_RELEASE)
        pace->ceiling = UINT32_MAX;
    /* late with a hold: this frame's hold less the GPU thread's wait would
       have been in time; else the ceiling rises (none past the cap) */
    if (asked && idle >= PCSX_PACE_LATE_MIN_US)
    {
        uint32_t fit = asked > idle ? asked - idle : 0;
        pace->ceiling = fit < pace->ceiling ? fit : pace->ceiling;
    }
    else if (pace->ceiling != UINT32_MAX)
    {
        /* at least 1 us a frame, for small margins too */
        pace->ceiling += params->margin_us / 32 ? params->margin_us / 32 : 1;
        if (pace->ceiling > params->cap_us)
            pace->ceiling = UINT32_MAX;
    }
    /* the slack of 2 of the last 3 frames: a single spike (CPU0 nearly
       full: most frames without slack) or a single dip does not count */
    uint64_t sum = (uint64_t)asked + wait;
    uint32_t last = sum < UINT32_MAX ? (uint32_t)sum : UINT32_MAX;
    uint32_t slack = median3(last, pace->slack[0], pace->slack[1]);
    pace->slack[1] = pace->slack[0];
    pace->slack[0] = last;
    uint32_t next = slack > params->margin_us ? slack - params->margin_us : 0;

    pace->ceiled = next > pace->ceiling;
    if (pace->ceiled)
        next = pace->ceiling;

    /* nearly late: back off more for the next frame */
    if (wait < params->margin_us / 2)
    {
        uint32_t cut = 2 * (params->margin_us - wait);
        next = next > cut ? next - cut : 0;
    }
    if (next > params->cap_us)
        next = params->cap_us;
    if (next < PCSX_PACE_MIN_US)
        next = 0;
    pace->hold = next;
    return next;
}

void pcsx_pace_reset(struct pcsx_pace *pace)
{
    pace->hold = pace->unheld = 0;
    pace->ceiling = UINT32_MAX;
    pace->ceiled = false;
    pace->slack[0] = pace->slack[1] = 0;
}
