/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_gpu_limit.c against scene models: per frame CPU0 and GPU work in
   microseconds, with VRAM prefetch making the GPU faster and CPU0 slower.
   CPU0 waits when the GPU work is longer, CPU1 idles when it is shorter,
   and the frame takes the longer of the two. A change takes effect lag
   frames later (frames already queued for the GPU thread). */

#include <assert.h>
#include <stdio.h>

#include "pcsx_gpu_limit.c"

struct scene
{
    const char *name;
    uint32_t cpu0, gpu, gpu_gain, cpu0_cost;
    /* extra GPU work per frame in each window of a 16-window period */
    uint16_t extra[16];
    /* CPU0 work varies by up to this per window */
    uint16_t noise;
    /* extra CPU0 work per frame in each window of the period */
    uint16_t cpu0_extra[16];
};

struct run
{
    struct pcsx_gpu_limit limit;
    uint32_t frame, wait, idle, time, changed, lag;
    bool on, was;
    unsigned on_frames, frames;
    uint64_t frame_us;
};

static uint32_t frame_time(const struct scene *s, uint32_t frame, bool on, uint32_t *wait,
        uint32_t *idle)
{
    uint32_t w = frame / WINDOW;
    uint32_t noise = s->noise ? (w * 2654435761u >> 16) % (2 * s->noise) : 0;
    uint32_t cpu0 = s->cpu0 + (on ? s->cpu0_cost : 0) + noise + s->cpu0_extra[w % 16];
    uint32_t gpu = s->gpu - (on ? s->gpu_gain : 0) + s->extra[w % 16];

    *wait = gpu > cpu0 ? gpu - cpu0 : 0;
    *idle = cpu0 > gpu ? cpu0 - gpu : 0;
    return cpu0 + *wait;
}

/* step is 1, or 2 for output at half the frame rate */
static void run_frames(struct run *r, const struct scene *s, unsigned frames, unsigned step)
{
    for (unsigned i = 0; i < frames; i++)
    {
        bool on = r->frame - r->changed < r->lag ? r->was : r->on;
        uint32_t wait, idle, t = frame_time(s, r->frame, on, &wait, &idle);
        r->frame++;
        r->wait += wait;
        r->idle += idle;
        r->time += t;
        r->frame_us += t;
        r->frames++;
        r->on_frames += r->on;
        if (r->frame % step)
            continue;
        int next = pcsx_gpu_limit_update(&r->limit, r->on, r->frame, r->wait, r->idle, r->time);
        if (next >= 0 && next != r->on)
        {
            r->was = on;
            r->on = next;
            r->changed = r->frame;
        }
    }
}

/* Mean frame time with prefetch always on or always off */
static double fixed(const struct scene *s, unsigned frames, bool on)
{
    uint64_t sum = 0;
    uint32_t wait, idle;

    for (uint32_t f = 0; f < frames; f++)
        sum += frame_time(s, f, on, &wait, &idle);
    return (double)sum / frames;
}

/* The rule against the better fixed choice: share of frames with prefetch
   and the frame time lost */
static void steady(const struct scene *s, unsigned frames, unsigned step, unsigned lag,
        double on_min, double on_max, double loss_max)
{
    struct run r = {.lag = lag};
    double off = fixed(s, frames, false), on = fixed(s, frames, true);
    double best = off < on ? off : on;

    run_frames(&r, s, frames, step);
    double mean = (double)r.frame_us / r.frames, share = (double)r.on_frames / r.frames;
    printf("%s, lag %u: on %.1f %% of %u frames, frame %.0f us (off %.0f, on %.0f, "
            "loss %.2f %%)\n", s->name, lag, 100 * share, frames, mean, off, on,
            100 * (mean - best) / best);
    assert(share >= on_min && share <= on_max);
    assert(mean <= best * (1 + loss_max));
}

int main(void)
{
    /* Board scenes on padded VRAM rows (pfd-a, prefetch pinned off then on;
       frame values in microseconds). MD title: the GPU limits throughout. */
    const struct scene md_title = {"MD title", 7730, 11880, 1580, 1180, {0}, 0, {0}};
    /* MD demo: CPU0 waits per frame without prefetch p25 1.4 ms, p50 2.2 ms,
       with it p25 0.5 ms, p50 1.1 ms; the frame is 0.3 ms shorter with
       prefetch. */
    const struct scene md_demo = {"MD demo", 9350, 9000, 390, 520,
        {2300, 3800, 1300, 2700, 3300, 2000, 4500, 1700, 2400, 3000, 1450, 4300, 2200, 3400,
         1800, 2500}, 0, {0}};
    /* T3 fight: CPU0 and the GPU close; in fight stretches of several
       windows the GPU takes about 2 ms longer (wait p50 265 us, p75 1741 us
       without prefetch). Prefetch: GPU 0.74 ms shorter, CPU0 0.62 ms
       longer. */
    const struct scene t3 = {"T3 fight", 20700, 20000, 740, 620,
        {2300, 2300, 2300, 2300, 2300, 2300, 2300, 2300}, 200, {0}};
    /* GT2: CPU0 limits; CPU0 never waits. */
    const struct scene gt2 = {"GT2", 22900, 17500, 780, 220, {0}, 0, {0}};
    /* The GPU limits only without prefetch, which costs CPU0 nothing. The
       gain stays below FREE_IDLE_US (board scenes: up to 0.8 ms). */
    const struct scene flip = {"flip", 10000, 11200, 1500, 0, {0}, 0, {0}};
    /* CPU0 limits with short GPU bursts (MD demo before the padding, vg-a):
       a burst turns prefetch on for the hold. */
    const struct scene bursts = {"bursts", 12160, 10810, 1000, 900,
        {3803, 3803, 3803}, 0, {0}};

    for (unsigned lag = 2; lag <= 8; lag += 6)
    {
        steady(&md_title, 8192, 1, lag, 0.98, 1, 0.005);
        steady(&md_title, 8192, 2, lag, 0.98, 1, 0.005);
        steady(&md_demo, 65536, 1, lag, 0.6, 1, 0.01);
        steady(&t3, 65536, 1, lag, 0.2, 0.6, 0.005);
        steady(&gt2, 8192, 2, lag, 0, 0, 0);
        steady(&flip, 65536, 1, lag, 0.95, 1, 0.01);
        steady(&bursts, 65536, 1, lag, 0.15, 0.5, 0.02);
    }

    /* A change stays HOLD windows; a reset lets the first window decide. */
    struct pcsx_gpu_limit l = {0};
    uint32_t w = 0xffffff00u, t = 0xfffff000u, frame = 100;
    assert(pcsx_gpu_limit_update(&l, l.on, frame, w, 0, t) < 0);
    w += WINDOW * ON_WAIT_US;
    frame += WINDOW;
    t += WINDOW * 12000;
    assert(pcsx_gpu_limit_update(&l, l.on, frame, w, 0, t) == 1);
    for (int i = 1; i < HOLD; i++)
    {
        frame += WINDOW;
        t += WINDOW * 12000;
        assert(pcsx_gpu_limit_update(&l, l.on, frame, w, 0, t) == 1);
    }
    frame += WINDOW;
    t += WINDOW * 12000;
    assert(pcsx_gpu_limit_update(&l, l.on, frame, w, WINDOW * FREE_IDLE_US, t) == 0);
    /* With prefetch it stays on while CPU0 waits KEEP_WAIT_US per frame, or
       CPU1 idles less than FREE_IDLE_US. */
    struct pcsx_gpu_limit k = {0};
    pcsx_gpu_limit_update(&k, true, 0, 0, 0, 0);
    for (uint32_t i = 1; i <= 8; i++)
        assert(pcsx_gpu_limit_update(&k, true, i * WINDOW, i * WINDOW * KEEP_WAIT_US,
                i * WINDOW * FREE_IDLE_US, i * WINDOW * 10000) == 1);
    uint32_t idle = 8 * WINDOW * FREE_IDLE_US;
    for (uint32_t i = 9; i <= 16; i++)
    {
        idle += WINDOW * FREE_IDLE_US - 1;
        assert(pcsx_gpu_limit_update(&k, true, i * WINDOW, 8 * WINDOW * KEEP_WAIT_US, idle,
                i * WINDOW * 10000) == 1);
    }
    idle += WINDOW * FREE_IDLE_US;
    assert(pcsx_gpu_limit_update(&k, true, 17 * WINDOW, 8 * WINDOW * KEEP_WAIT_US, idle,
            17 * WINDOW * 10000) == 0);
    /* Without prefetch, just below ON_WAIT_US does not count. */
    struct pcsx_gpu_limit b = {0};
    pcsx_gpu_limit_update(&b, false, 0, 0, 0, 0);
    for (uint32_t i = 1; i <= 8; i++)
        assert(pcsx_gpu_limit_update(&b, false, i * WINDOW, i * (WINDOW * ON_WAIT_US - 1),
                0, i * WINDOW * 10000) == 0);
    /* Totals that wrap, a frame count that goes back or jumps, and a reset:
       the next update starts in the caller's state */
    assert(pcsx_gpu_limit_update(&l, l.on, 50, w, 0, t) < 0 && l.frame == 50);
    assert(pcsx_gpu_limit_update(&l, l.on, 50 + WINDOW_MAX + 1, w, 0, t) < 0);
    assert(l.frame == 50 + WINDOW_MAX + 1 && !l.on);
    struct pcsx_gpu_limit m = {0};
    pcsx_gpu_limit_update(&m, false, 0, 0, 0, 0);
    assert(pcsx_gpu_limit_update(&m, false, WINDOW, WINDOW * ON_WAIT_US, 0,
            WINDOW * 10000) == 1);
    pcsx_gpu_limit_reset(&m);
    assert(pcsx_gpu_limit_update(&m, true, 2 * WINDOW, 0, 0, 0) < 0 && m.on);
    assert(m.frame == 2 * WINDOW && m.since == HOLD);
    assert(pcsx_gpu_limit_update(&m, true, 3 * WINDOW, 0, WINDOW * FREE_IDLE_US,
            WINDOW * 10000) == 0);
    /* A change the caller could not make: the hold counts from there. */
    struct pcsx_gpu_limit n = {0};
    pcsx_gpu_limit_update(&n, false, 0, 0, 0, 0);
    assert(pcsx_gpu_limit_update(&n, false, WINDOW, WINDOW * ON_WAIT_US, 0,
            WINDOW * 10000) == 1);
    assert(pcsx_gpu_limit_update(&n, false, 2 * WINDOW, 2 * WINDOW * ON_WAIT_US, 0,
            2 * WINDOW * 10000) < 0);
    assert(!n.on && n.since == 0 && n.frame == 2 * WINDOW);
    for (uint32_t i = 3; i < 3 + HOLD - 1; i++)
        assert(pcsx_gpu_limit_update(&n, false, i * WINDOW, i * WINDOW * ON_WAIT_US, 0,
                i * WINDOW * 10000) == 0);
    assert(pcsx_gpu_limit_update(&n, false, (2 + HOLD) * WINDOW,
            (2 + HOLD) * WINDOW * ON_WAIT_US, 0, (2 + HOLD) * WINDOW * 10000) == 1);
    printf("PASS gpu limit\n");
    return 0;
}
