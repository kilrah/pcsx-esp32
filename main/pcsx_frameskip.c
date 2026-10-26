/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_frameskip.h"

#include <stdio.h>
#include <string.h>

#define STRETCH_WEIGHT 5.0f

const char *pcsx_frameskip_option(struct pcsx_frameskip *state, const char *key, int frames,
        unsigned threshold, uint32_t changes, bool quiet)
{
    if (quiet)
        frames = 0;
    if (!strcmp(key, "pcsx_rearmed_frameskip_type"))
    {
        /* The core reads the other two right after the type. */
        state->changes = changes;
        state->frames = frames;
        return !frames ? "disabled" : frames < 0 ? "auto_threshold" : "fixed_interval";
    }
    if (!strcmp(key, "pcsx_rearmed_frameskip_threshold"))
        snprintf(state->text, sizeof(state->text), "%u", threshold);
    else if (!strcmp(key, "pcsx_rearmed_frameskip_interval") && frames > 0)
        snprintf(state->text, sizeof(state->text), "%d", frames);
    else
        return NULL;
    return state->text;
}

bool pcsx_frameskip_update(const struct pcsx_frameskip *state, int frames, uint32_t changes,
        bool quiet)
{
    return changes != state->changes || (quiet ? 0 : frames) != state->frames;
}

unsigned pcsx_frameskip_occupancy(float fill, float stretch)
{
    float scale = 1.0f - STRETCH_WEIGHT * (stretch - 1.0f);
    float level = fill * (scale < 1.0f ? scale : 1.0f);

    return level >= 1.0f ? 100 : level > 0.0f ? (unsigned)(level * 100.0f) : 0;
}

/* gpulib's FRAMESKIP_MAX_FLIP_DELAY: a longer gap turns frameskip off */
#define FLIP_DELAY_MAX 5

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
