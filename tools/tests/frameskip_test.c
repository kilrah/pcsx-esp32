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
    printf("PASS\n");
    return 0;
}
