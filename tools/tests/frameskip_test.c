/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* main/pcsx_frameskip.c: the core's frameskip options from the board's
   choice, target cadence, measured ranges, and Auto queue occupancy. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_frameskip.h"

static const char *option(struct pcsx_frameskip *state, const char *key, int rate,
        uint32_t changes, bool quiet)
{
    return pcsx_frameskip_option(state, key, rate, 40, changes, quiet);
}

static void target_pattern(int rate, unsigned gap, unsigned vrate, const char *pattern)
{
    struct pcsx_frameskip state = {.rate = rate};

    for (; *pattern; pattern++)
        assert(pcsx_frameskip_target(&state, gap, vrate) == (*pattern == 'S'));
}

static void test_targets(void)
{
    target_pattern(60, 1, 60, "DDDDDD");
    target_pattern(45, 1, 60, "DSDDDSDDDSDDD");
    target_pattern(30, 1, 60, "DSDSDSDSDS");
    target_pattern(24, 2, 60, "DSDDDDSDDDD");
    target_pattern(45, 2, 60, "DDDDDD");
    target_pattern(20, 1, 60, "DSSDSSDSS");
    target_pattern(30, 1, 50, "DSDSDDSDSDD");
    target_pattern(60, 1, 50, "DDDDDD");
    target_pattern(0, 1, 60, "DDDD");
    target_pattern(-1, 1, 60, "DDDD");

    struct pcsx_frameskip state = {.rate = 24};
    assert(!pcsx_frameskip_target(&state, 2, 60));
    assert(pcsx_frameskip_target(&state, 2, 60));     /* 48 credits */
    assert(!pcsx_frameskip_target(&state, 0, 60) && state.credit == 48);
    assert(!pcsx_frameskip_target(&state, 1, 60) && state.credit == 12);
    assert(pcsx_frameskip_target(&state, 1, 60) && state.credit == 36);
    assert(!pcsx_frameskip_target(&state, 5, 60) && state.credit == 60);
    assert(!pcsx_frameskip_target(&state, 6, 60) && state.credit == 0 && !state.skipped);
    assert(pcsx_frameskip_target(&state, 1, 60));
    assert(!pcsx_frameskip_target(&state, 1, 50) && state.credit == 0 && !state.skipped);

    /* An option or measurement boundary resets a target's phase. */
    option(&state, "pcsx_rearmed_frameskip_type", 30, 1, false);
    assert(!state.vrate && !pcsx_frameskip_target(&state, 1, 60));
    assert(pcsx_frameskip_target(&state, 1, 60));
    option(&state, "pcsx_rearmed_frameskip_type", 30, 1, true);
    assert(!pcsx_frameskip_target(&state, 1, 60));
}

int main(void)
{
    test_targets();
    struct pcsx_frameskip state = {0};

    /* The type, then the threshold and the interval, as the core reads them */
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 0, 5, false), "disabled"));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_threshold", 0, 5, false), "40"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", 0, 5, false));
    assert(!pcsx_frameskip_update(&state, 0, 5, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", -1, 5, false),
            "auto_threshold"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", -1, 5, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 30, 5, false),
            "auto_threshold"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", 30, 5, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_threshold", 30, 5, false), "0"));
    /* Other keys are left to the core's defaults. */
    assert(!option(&state, "pcsx_rearmed_bios", 30, 5, false));
    assert(!option(&state, "pcsx_rearmed_frameskip", 30, 5, false));

    /* A change is reported until the core reads the type again. */
    assert(pcsx_frameskip_update(&state, 30, 6, false) && pcsx_frameskip_update(&state, 30, 6, false));
    option(&state, "pcsx_rearmed_frameskip_type", 30, 6, false);
    assert(!pcsx_frameskip_update(&state, 30, 6, false));
    /* A measured range turns it off, and its end turns it on again. */
    assert(pcsx_frameskip_update(&state, 30, 6, true));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 30, 6, true), "disabled"));
    assert(!option(&state, "pcsx_rearmed_frameskip_interval", 30, 6, true));
    assert(!pcsx_frameskip_update(&state, 30, 6, true));
    assert(pcsx_frameskip_update(&state, 30, 6, false));
    assert(!strcmp(option(&state, "pcsx_rearmed_frameskip_type", 30, 6, false),
            "auto_threshold"));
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

    /* GPU pressure: the age of the oldest flip request not yet retired,
       against two image intervals (P = 10 ms here) */
    struct pcsx_frameskip_gpu g = {0};
    const double P = 10000.0;
    assert(pcsx_frameskip_gpu_occupancy(&g, 0, 0, P) == 100);
    pcsx_frameskip_gpu_request(&g, 0);
    /* No image interval yet */
    assert(pcsx_frameskip_gpu_occupancy(&g, 0, 5000, P) == 100);
    /* Display starts: the longer of the last two gaps of 1-5 vblanks; no
       gap, or a longer one (the core's reset puts the last flip 6 back), is
       not an interval. A change keeps the samples. */
    uint32_t epoch = g.epoch;
    pcsx_frameskip_gpu_display(&g, -1, false, false, 7, 8);
    assert(g.vblanks == 1 && g.epoch == epoch);
    assert(pcsx_frameskip_gpu_occupancy(&g, 0, 5000, P) == 75);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 9, 9);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 3, 9);
    assert(g.vblanks == 1);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 9, 12);
    assert(g.vblanks == 3);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 12, 14);
    assert(g.vblanks == 3);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 14, 16);
    assert(g.vblanks == 2);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 16, 21);
    assert(g.vblanks == 5);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 21, 22);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 0xffffffffu, 0);
    assert(g.vblanks == 1 && g.epoch == epoch);
    /* Whether the last display start began a skipped frame; a write with
       no new display start keeps it, a reset clears it. Frameskip off: no. */
    pcsx_frameskip_gpu_display(&g, -1, false, true, 0, 1);
    assert(g.skipping && g.vblanks == 1);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 1, 1);
    assert(g.skipping);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 1, 9);
    assert(!g.skipping && g.vblanks == 1);
    assert(!pcsx_frameskip_gpu_display(&g, 0, false, true, 9, 10) && !g.skipping);
    assert(!pcsx_frameskip_gpu_display(&g, -1, false, true, 10, 11) && g.skipping);
    /* The next display start ends that skip. */
    assert(pcsx_frameskip_gpu_display(&g, -1, true, true, 11, 12) && g.skipping);
    pcsx_frameskip_gpu_reset(&g);
    assert(!g.skipping);
    epoch = g.epoch;

    /* Requests at 100 and 110 ms; the first retires at 115 ms. */
    pcsx_frameskip_gpu_request(&g, 100000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 1, 100000, P) == 100);
    assert(pcsx_frameskip_gpu_occupancy(&g, 1, 105000, P) == 75);
    assert(pcsx_frameskip_gpu_occupancy(&g, 1, 110000, P) == 50);
    pcsx_frameskip_gpu_request(&g, 110000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 1, 110100, P) == 49);
    assert(pcsx_frameskip_gpu_occupancy(&g, 2, 115000, P) == 75);
    assert(pcsx_frameskip_gpu_occupancy(&g, 3, 115000, P) == 100);
    /* 0 from two intervals on; past 1 s the request is taken as lost. */
    pcsx_frameskip_gpu_request(&g, 200000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 3, 220000, P) == 0);
    assert(pcsx_frameskip_gpu_occupancy(&g, 3, 1200000, P) == 0 && g.invalid == 0);
    assert(pcsx_frameskip_gpu_occupancy(&g, 3, 1200001, P) == 100 && g.invalid == 1);
    /* A request timed after now */
    assert(pcsx_frameskip_gpu_occupancy(&g, 3, 199999, P) == 100 && g.invalid == 2);
    /* More than two pending: a count mismatch */
    pcsx_frameskip_gpu_request(&g, 210000);
    pcsx_frameskip_gpu_request(&g, 211000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 3, 212000, P) == 100 && g.invalid == 3);
    assert(pcsx_frameskip_gpu_occupancy(&g, 4, 212000, P) == 90);
    /* A reset leaves the pending requests unjudged until they retire. */
    pcsx_frameskip_gpu_reset(&g);
    assert(pcsx_frameskip_gpu_occupancy(&g, 4, 230000, P) == 100);
    assert(pcsx_frameskip_gpu_occupancy(&g, 5, 230000, P) == 100);
    pcsx_frameskip_gpu_request(&g, 230000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 6, 240000, P) == 50);
    /* Slot reused by a later request: the tag does not match. */
    g.request[7 % PCSX_FRAMESKIP_REQUESTS].seq = 11;
    assert(pcsx_frameskip_gpu_occupancy(&g, 6, 240000, P) == 100 && g.invalid == 4);
    g.request[7 % PCSX_FRAMESKIP_REQUESTS].seq = 7;
    /* A 2-vblank game: the age counts from one frame later, against two
       intervals of 20 ms. */
    pcsx_frameskip_gpu_display(&g, -1, false, false, 20, 22);
    pcsx_frameskip_gpu_display(&g, -1, false, false, 22, 24);
    assert(g.vblanks == 2);
    pcsx_frameskip_gpu_request(&g, 300000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 7, 305000, P) == 100);
    assert(pcsx_frameskip_gpu_occupancy(&g, 7, 310000, P) == 100);
    assert(pcsx_frameskip_gpu_occupancy(&g, 7, 320000, P) == 75);
    /* One interval and a little over: no skip at threshold 50 */
    assert(pcsx_frameskip_gpu_occupancy(&g, 7, 324000, P) > 50);
    assert(pcsx_frameskip_gpu_occupancy(&g, 7, 330000, P) == 50);
    assert(pcsx_frameskip_gpu_occupancy(&g, 7, 350000, P) == 0 && g.invalid == 4);
    /* 64-bit times: no wrap at 32 bits */
    pcsx_frameskip_gpu_request(&g, 0x100000000ll + 5000);
    assert(pcsx_frameskip_gpu_occupancy(&g, 8, 0x100000000ll + 35000, P) == 50);

    /* CPU0 waits in the last frame: 0 at one frame period, whatever the
       image interval or pending requests */
    assert(pcsx_frameskip_wait_occupancy(&g, P) == 100);
    pcsx_frameskip_gpu_wait(&g, 5000, g.epoch);
    assert(pcsx_frameskip_wait_occupancy(&g, P) == 50);
    pcsx_frameskip_gpu_wait(&g, 20000, g.epoch);
    assert(pcsx_frameskip_wait_occupancy(&g, P) == 0);
    /* Command buffer pressure: nothing pending, a wait over half a frame */
    struct pcsx_frameskip_gpu q = {0};
    pcsx_frameskip_gpu_wait(&q, 6000, q.epoch);
    assert(pcsx_frameskip_gpu_occupancy(&q, 0, 0, P) == 100 && pcsx_frameskip_wait_occupancy(&q, P) < 50);
    pcsx_frameskip_gpu_wait(&q, 3600, q.epoch);
    /* 3.6 ms of 10: no skip at threshold 50 */
    assert(pcsx_frameskip_wait_occupancy(&q, P) >= 50);
    /* A wait from a frame that began before a reset */
    uint32_t before = q.epoch;
    pcsx_frameskip_gpu_reset(&q);
    pcsx_frameskip_gpu_wait(&q, 6000, before);
    assert(pcsx_frameskip_wait_occupancy(&q, P) == 100);
    pcsx_frameskip_gpu_wait(&q, 6000, q.epoch);
    assert(pcsx_frameskip_wait_occupancy(&q, P) < 50);
    /* A cadence change keeps it. */
    pcsx_frameskip_gpu_display(&q, -1, false, false, 1, 3);
    assert(pcsx_frameskip_wait_occupancy(&q, P) < 50);

    /* Catch-up (ms, P = 10): requests at 0 and 10, judged at 10.1; both
       retire before the next request. The oldest age sets the level. */
    struct pcsx_frameskip_gpu c = {0};
    pcsx_frameskip_gpu_display(&c, -1, false, false, 0, 1);
    pcsx_frameskip_gpu_request(&c, 0);
    pcsx_frameskip_gpu_request(&c, 10000);
    assert(pcsx_frameskip_gpu_occupancy(&c, 0, 10100, P) == 49);

    /* Overload: each image takes 11 ms against 10 ms frames. The level
       falls a little each frame until the threshold 50 skips one, which
       makes no request; the GPU then catches up. */
    struct pcsx_frameskip_gpu o = {0};
    pcsx_frameskip_gpu_display(&o, -1, false, false, 0, 1);
    int64_t now = 0, free_at = 0, done[64];
    uint32_t retired = 0, skips = 0, first_skip = 0;
    bool last_skip = false;
    for (uint32_t frame = 1; frame < 60; frame++, now += 10000)
    {
        while (retired < o.requested && done[(retired + 1) % 64] <= now)
            retired++;
        /* Interval 1: no two skips in a row */
        bool skip = pcsx_frameskip_gpu_occupancy(&o, retired, now, P) < 50 && !last_skip;
        last_skip = skip;
        if (skip)
        {
            skips++;
            if (!first_skip)
                first_skip = frame;
            continue;
        }
        /* Drawing starts with the frame; the request comes 8 ms in. */
        pcsx_frameskip_gpu_request(&o, now + 8000);
        free_at = (free_at > now ? free_at : now) + 11000;
        done[o.requested % 64] = free_at > now + 8000 ? free_at : now + 8000;
    }
    /* 59 frames of 10 ms draw at most 53 images of 11 ms: about 6 skips */
    assert(first_skip > 5 && skips >= 4 && skips <= 7);

    /* The core with Auto (libretro.c retro_run, interval 3) and gpulib's
       decision at display starts: low levels for two decisions in a row skip
       one frame, at 1 and 2 vblanks per image (both phases). */
    for (unsigned every = 1; every <= 2; every++)
        for (unsigned phase = 0; phase < every; phase++)
        {
            struct pcsx_frameskip_gpu k = {0};
            bool force = false, active = false;
            unsigned counter = 0, frameskip_skips = 0;
            uint32_t last = 0;
            for (uint32_t frame = 1; frame <= 12; frame++)
            {
                unsigned level = frame == 4 || frame == 5 ? 10 : 100;
                if (!force && counter < 3)
                    force = pcsx_frameskip_gpu_level(&k, level, true, 0, 0, P) < 50;
                if ((frame + phase) % every)
                    continue;
                /* A display start: active takes the force (pl_frame_limit is a stub). */
                bool before = active;
                active = force;
                if (pcsx_frameskip_gpu_display(&k, -1, before, active, last, frame))
                    frameskip_skips++;
                last = frame;
                counter = counter >= 3 || !force ? 0 : counter + 1;
                force = false;
            }
            assert(frameskip_skips == 1);
        }

    /* Auto's level: the frontend's level without the GPU signals, whatever
       their state; with them the lowest of the three, 100 after a skip. */
    struct pcsx_frameskip_gpu l = {0};
    pcsx_frameskip_gpu_display(&l, -1, false, false, 0, 1);
    pcsx_frameskip_gpu_request(&l, 0);
    pcsx_frameskip_gpu_wait(&l, 2000, l.epoch);
    assert(pcsx_frameskip_gpu_level(&l, 90, false, 0, 15000, P) == 90);
    assert(pcsx_frameskip_gpu_level(&l, 40, false, 0, 15000, P) == 40);
    pcsx_frameskip_gpu_display(&l, -1, false, true, 1, 2);
    assert(pcsx_frameskip_gpu_level(&l, 90, false, 0, 15000, P) == 90 && l.skipping);
    /* Turning them on resets the samples and the skip. */
    uint32_t off = l.epoch;
    assert(pcsx_frameskip_gpu_level(&l, 90, true, 0, 15000, P) == 90);
    assert(l.epoch == off + 1 && !l.skipping);
    pcsx_frameskip_gpu_request(&l, 20000);
    pcsx_frameskip_gpu_wait(&l, 2000, l.epoch);
    /* age 15 of 2 x 10 ms: 25; wait 2 of 10 ms: 80 */
    assert(pcsx_frameskip_gpu_level(&l, 90, true, 1, 35000, P) == 25);
    pcsx_frameskip_gpu_wait(&l, 5000, l.epoch);
    assert(pcsx_frameskip_gpu_level(&l, 90, true, 1, 25000, P) == 50);
    assert(pcsx_frameskip_gpu_level(&l, 5, true, 1, 25000, P) == 5);
    /* While a frame is skipped: 100, until a display start draws one */
    pcsx_frameskip_gpu_display(&l, -1, false, true, 2, 3);
    assert(pcsx_frameskip_gpu_level(&l, 5, true, 1, 35000, P) == 100);
    pcsx_frameskip_gpu_display(&l, -1, false, false, 3, 3);
    assert(pcsx_frameskip_gpu_level(&l, 5, true, 1, 35000, P) == 100);
    pcsx_frameskip_gpu_display(&l, -1, false, false, 3, 4);
    assert(pcsx_frameskip_gpu_level(&l, 5, true, 1, 35000, P) == 5);
    /* Turning them off: the frontend's level again */
    pcsx_frameskip_gpu_display(&l, -1, false, true, 4, 5);
    assert(pcsx_frameskip_gpu_level(&l, 30, false, 1, 35000, P) == 30 && !l.skipping);
    printf("PASS\n");
    return 0;
}
