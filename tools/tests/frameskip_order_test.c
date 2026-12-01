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
        uint32_t last_flip_frame;
    } frameskip;
    struct { uint32_t *frame_count; } state;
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

static struct psx_gpu gpu;
static struct pcsx_frameskip frameskip;
static struct pcsx_frameskip_gpu fskip_gpu;
static unsigned skipped_images;
enum { RETRO_REGION_NTSC, RETRO_REGION_PAL };
static unsigned region;

static unsigned retro_get_region(void)
{
    return region;
}

static void pcsx_profile_skipped_add(unsigned n)
{
    skipped_images += n;
}

void __real_GPUwriteStatus(uint32_t data)
{
    if ((data >> 24) != 0x05)
        return;
    uint32_t now = *gpu.state.frame_count, gap = now - gpu.frameskip.last_flip_frame;
    if (gpu.frameskip.set && gap)
        decide_frameskip(&gpu, gap);
    gpu.frameskip.last_flip_frame = now;
}

#include "frameskip_wrap.inc"

static void check_target(int rate, unsigned every, unsigned video_rate,
        unsigned images, unsigned expected)
{
    uint32_t frame = 0;
    int advice = 0;

    memset(&pl_rearmed_cbs, 0, sizeof(pl_rearmed_cbs));
    gpu = (struct psx_gpu){0};
    fskip_gpu = (struct pcsx_frameskip_gpu){0};
    frameskip = (struct pcsx_frameskip){.rate = rate};
    skipped_images = 0;
    region = video_rate == 50 ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
    gpu.state.frame_count = &frame;
    gpu.frameskip.force = &pl_rearmed_cbs.fskip_force;
    gpu.frameskip.dirty = &pl_rearmed_cbs.fskip_dirty;
    gpu.frameskip.advice = &advice;
    gpu.frameskip.set = -1;
    frameskip_type = FRAMESKIP_AUTO_THRESHOLD;
    frameskip_interval = 3;
    frameskip_counter = frameskip_threshold = retro_audio_buff_occupancy = 0;
    retro_audio_buff_active = true;
    for (frame = 1; frame <= 1 + images * every; frame++)
    {
        before_execute();
        if ((frame - 1) % every == 0)
        {
            __wrap_GPUwriteStatus(0x05000000);
            /* A second display write in the same vblank takes no credit. */
            unsigned credit = frameskip.credit;
            __wrap_GPUwriteStatus(0x05040000);
            __wrap_GPUwriteStatus(0x08000000);
            assert(frameskip.credit == credit);
        }
        after_execute();
    }
    assert(skipped_images == expected);
}

int main(void)
{
    check_target(30, 1, 60, 24, 12);
    check_target(45, 1, 60, 24, 6);
    check_target(24, 2, 60, 25, 5);
    check_target(45, 2, 60, 24, 0);
    check_target(30, 1, 50, 25, 10);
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
