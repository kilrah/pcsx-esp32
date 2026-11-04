/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Auto frameskip in the order the core runs it: retro_run's decision and
   its end, gpulib's decide_frameskip at display starts (frameskip_core.inc,
   taken from the core sources by test_menu.py), and the frontend's calls
   around them. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_frameskip.h"

#define noinline
#define FRAMESKIP_MAX_FLIP_DELAY 5
enum { FRAMESKIP_NONE, FRAMESKIP_AUTO, FRAMESKIP_AUTO_THRESHOLD, FRAMESKIP_FIXED_INTERVAL };
static struct
{
    int fskip_force, fskip_dirty;
} pl_rearmed_cbs;
static unsigned frameskip_type, frameskip_counter, frameskip_interval;
static unsigned frameskip_threshold, retro_audio_buff_occupancy;
static bool retro_audio_buff_active, retro_audio_buff_underrun;
struct psx_gpu
{
    struct
    {
        int active, cnt, frame_ready, set;
        int *dirty, *force, *advice;
    } frameskip;
};

#include "frameskip_core.inc"

/* Skipped images and pairs of skipped images in a row over 24 images at
   EVERY vblanks per image, starting at PHASE. LOW(run) gives the frontend's
   level before each run. */
struct result
{
    unsigned skips, pairs;
};

static struct result run(bool signals, unsigned every, unsigned phase, unsigned (*low)(unsigned))
{
    struct pcsx_frameskip_gpu front = {0};
    struct psx_gpu gpu = {0};
    int advice = 0;
    struct result r = {0};
    uint32_t last = 0;
    bool prev = false;

    memset(&pl_rearmed_cbs, 0, sizeof(pl_rearmed_cbs));
    gpu.frameskip.force = &pl_rearmed_cbs.fskip_force;
    gpu.frameskip.dirty = &pl_rearmed_cbs.fskip_dirty;
    gpu.frameskip.advice = &advice;
    gpu.frameskip.set = -1;
    frameskip_type = FRAMESKIP_AUTO_THRESHOLD;
    /* Auto: the core's default; the frontend gives no interval */
    frameskip_interval = 3;
    frameskip_counter = 0;
    frameskip_threshold = 50;
    retro_audio_buff_active = true;
    for (uint32_t frame = 1; frame <= 24 * every; frame++)
    {
        retro_audio_buff_occupancy = pcsx_frameskip_gpu_level(&front, low(frame), signals, 0,
                frame * 10000ll, 10000.0);
        before_execute();
        if ((frame + phase) % every == 0)
        {
            /* GPUwriteStatus(05) through the frontend's wrap */
            bool before = gpu.frameskip.active;
            decide_frameskip(&gpu, frame - last);
            bool after = gpu.frameskip.active;
            pcsx_frameskip_gpu_display(&front, gpu.frameskip.set, before, after, last, frame);
            last = frame;
            r.skips += after;
            r.pairs += prev && after;
            prev = after;
        }
        after_execute();
    }
    return r;
}

static unsigned always(unsigned frame)
{
    (void)frame;
    return 10;
}

static unsigned twice(unsigned frame)
{
    return frame % 8 == 3 || frame % 8 == 4 ? 10 : 100;
}

int main(void)
{
    for (unsigned every = 1; every <= 2; every++)
        for (unsigned phase = 0; phase < every; phase++)
        {
            /* With the GPU signals: every other image under constant
               pressure, one image for each two low decisions */
            struct result r = run(true, every, phase, always);
            assert(r.pairs == 0 && r.skips >= 11 && r.skips <= 12);
            r = run(true, every, phase, twice);
            assert(r.pairs == 0 && r.skips >= 2);
            /* Without them the core's interval 3 allows runs, as before */
            r = run(false, every, phase, always);
            assert(r.pairs > 0);
        }
    printf("PASS\n");
    return 0;
}
