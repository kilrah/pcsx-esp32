/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* main/pcsx_frameskip.c: the core's frameskip options from the board's
   choice, off in measured ranges, the update flag (only for options that
   change) and the queue occupancy with its stretch discount. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_frameskip.h"

static const char *option(struct pcsx_frameskip *state, const char *key, int frames,
        uint32_t changes, bool quiet)
{
    return pcsx_frameskip_option(state, key, frames, 40, changes, quiet);
}

int main(void)
{
    struct pcsx_frameskip state = {0};

    /* The type, then the threshold and the interval, as the core reads them */
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 0, 5, false), "disabled"));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_threshold", 0, 5, false), "40"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", 0, 5, false));
    assert(!pcsx_frameskip_update(&state, 0, 5, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", -1, 5, false),
            "auto_threshold"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", -1, 5, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 3, 5, false),
            "fixed_interval"));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_interval", 3, 5, false), "3"));
    /* Other keys are left to the core's defaults. */
    assert(!option(&state, "pcsx_rearmed_bios", 3, 5, false));
    assert(!option(&state, "pcsx_rearmed_frameskip", 3, 5, false));

    /* A change is reported until the core reads the type again. */
    assert(pcsx_frameskip_update(&state, 3, 6, false) && pcsx_frameskip_update(&state, 3, 6, false));
    option(&state, "pcsx_rearmed_frameskip_type", 3, 6, false);
    assert(!pcsx_frameskip_update(&state, 3, 6, false));
    /* A measured range turns it off, and its end turns it on again. */
    assert(pcsx_frameskip_update(&state, 3, 6, true));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 3, 6, true), "disabled"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", 3, 6, true));
    assert(!pcsx_frameskip_update(&state, 3, 6, true));
    assert(pcsx_frameskip_update(&state, 3, 6, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 3, 6, false),
            "fixed_interval"));
    /* With frameskip off, a measured range changes nothing. */
    option(&state, "pcsx_rearmed_frameskip_type", 0, 7, false);
    assert(!pcsx_frameskip_update(&state, 0, 7, true) && !pcsx_frameskip_update(&state, 0, 7, false));
    assert(pcsx_frameskip_update(&state, -1, 7, false) && !pcsx_frameskip_update(&state, -1, 7, true));

    /* Occupancy: 100% at the queue target and above */
    assert(pcsx_frameskip_occupancy(0.0f, 1.0f) == 0
            && pcsx_frameskip_occupancy(-1.0f, 1.0f) == 0);
    assert(pcsx_frameskip_occupancy(0.5f, 1.0f) == 50
            && pcsx_frameskip_occupancy(0.999f, 1.0f) == 99);
    assert(pcsx_frameskip_occupancy(1.0f, 1.0f) == 100
            && pcsx_frameskip_occupancy(3.7f, 1.0f) == 100);
    /* Each 1% of stretch takes 5% off; from 20% on it reads as empty. */
    assert(pcsx_frameskip_occupancy(1.0f, 1.0625f) == 68);
    assert(pcsx_frameskip_occupancy(0.5f, 1.125f) == 18);
    assert(pcsx_frameskip_occupancy(2.0f, 1.0625f) == 100);
    assert(pcsx_frameskip_occupancy(1.0f, 1.2f) == 0 && pcsx_frameskip_occupancy(1.0f, 2.5f) == 0);
    /* Never more than the queue */
    assert(pcsx_frameskip_occupancy(0.5f, 0.5f) == 50);

    /* Skipped frames from the core's decision at each display start, as
       gpulib makes it: a flip 1-5 frames after the last one, with
       frameskip active, ends a skipped frame (gpulib adds to its count);
       a longer gap turns frameskip off. A run is one letter per frame:
       S skipped, D drawn, - no flip, = two flips in one frame, R a reset
       that puts the last flip 6 frames back (state load, new options). */
    static const struct
    {
        int set;
        const char *frames;
        unsigned skipped;
    } runs[] = {
        {-1, "DSSSSSSSSSD", 9}, /* 9 in a row: gpulib's 3-bit count wraps */
        {-1, "DSSSSSSSDD", 7},  /* 7, then a drawn frame */
        {-1, "DSSSSSSSSDSD", 9},
        {9, "DSDSDSDSDSDSDSDSD", 8},
        {-1, "DSS------SSD", 2}, /* a long gap turns it off */
        {-1, "DS=SDS==D", 6},
        {-1, "DSSRSSD", 2},
        {0, "DSSSD", 0},        /* off */
    };
    for (unsigned r = 0; r < sizeof(runs) / sizeof(runs[0]); r++)
    {
        uint32_t frame = 100, last = 99;
        bool active = false;
        struct { int cnt:3; } core = {0};
        unsigned total = 0, expected = 0;

        for (const char *f = runs[r].frames; *f; f++, frame++)
        {
            if (*f == 'R')
            {
                active = false;
                last = frame - 6;
                continue;
            }
            for (int flip = 0; flip < (*f == '-' ? 0 : *f == '=' ? 2 : 1); flip++)
            {
                uint32_t before = last;
                bool was = active;

                /* GP1(05): decide_frameskip() when set and in a later frame */
                if (runs[r].set && frame != last)
                {
                    if (frame - last > 5)
                    {
                        active = false;
                        core.cnt = 0;
                    }
                    else
                    {
                        if (active)
                        {
                            core.cnt++;
                            expected++;
                        }
                        else
                            core.cnt = 0;
                        active = *f == 'S' || (*f == '=' && flip == 0);
                    }
                }
                last = frame;
                total += pcsx_frameskip_skip_ended(runs[r].set, was, before, last);
            }
        }
        assert(total == expected && total == runs[r].skipped);
    }
    /* Single decisions: within 5 frames, later frame, active, set */
    assert(pcsx_frameskip_skip_ended(-1, true, 7, 8) && pcsx_frameskip_skip_ended(3, true, 7, 12));
    assert(!pcsx_frameskip_skip_ended(-1, true, 7, 13) && !pcsx_frameskip_skip_ended(-1, true, 7, 7));
    assert(!pcsx_frameskip_skip_ended(-1, false, 7, 8) && !pcsx_frameskip_skip_ended(0, true, 7, 8));
    /* Frame counter wrap */
    assert(pcsx_frameskip_skip_ended(-1, true, 0xffffffffu, 1));
    /* Without sound: 100 on time, 0 from one period late */
    assert(pcsx_frameskip_late_occupancy(-3000.0, 16683.0) == 100
            && pcsx_frameskip_late_occupancy(0.0, 16683.0) == 100);
    assert(pcsx_frameskip_late_occupancy(16683.0 / 2, 16683.0) == 50);
    assert(pcsx_frameskip_late_occupancy(16683.0 / 4, 16683.0) == 75);
    assert(pcsx_frameskip_late_occupancy(16683.0, 16683.0) == 0
            && pcsx_frameskip_late_occupancy(1e6, 16683.0) == 0);
    printf("PASS\n");
    return 0;
}
