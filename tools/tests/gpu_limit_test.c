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
    /* Board scenes (vg-a, vgr-b): frame values of main without prefetch
       and the change with it. MD demo waits 0.45 ms per frame on average,
       in bursts: windows without prefetch that did not ask waited 69 us on
       average and 741 at most (vgr-b). */
    const struct scene md_title = {"MD title", 7730, 11880, 1580, 1180, {0}, 0, {0}};
    /* three windows in 16 with a long wait (vg-a) */
    const struct scene md_demo_a = {"MD demo a", 12160, 10810, 1000, 900,
        {3803, 3803, 3803}, 0, {0}};
    /* a rise and fall over five windows, CPU0 noise (vgr-b) */
    const struct scene md_demo_b = {"MD demo b", 12160, 10810, 1000, 900,
        {1700, 2050, 3600, 5000, 2000}, 300, {0}};
    /* single windows with a long wait, spread */
    const struct scene md_demo_c = {"MD demo c", 12160, 10810, 1000, 900,
        {6000, 0, 0, 0, 0, 0, 0, 0, 1350, 0, 0, 0, 4500}, 300, {0}};
    /* a heavier stretch for CPU0 that ends with a long GPU wait: frames get
       shorter after the asking window whatever the state (vgr-b: the r2
       trials kept prefetch each time, on in 27 of 64 windows) */
    const struct scene md_demo_d = {"MD demo d", 12160, 10810, 1000, 900,
        {0, 0, 0, 0, 4000}, 200, {1200, 1200, 1200, 1200}};
    /* CPU0 work that rises over the trial windows after the asking window:
       the order asked, old, old, asked adds the same to both states */
    const struct scene md_demo_e = {"MD demo e", 12160, 10810, 1000, 900,
        {0, 0, 0, 0, 4000}, 0, {0, 0, 0, 0, 0, 0, 1500, 3000, 4500}};
    const struct scene t3 = {"T3", 30380, 26310, 1500, 1000, {0}, 0, {0}};
    const struct scene gt2 = {"GT2", 35950, 16110, 1500, 1000, {0}, 0, {0}};
    /* The GPU limits only without prefetch, which costs CPU0 nothing. */
    const struct scene flip = {"flip", 10000, 11200, 4500, 0, {0}, 0, {0}};
    /* MD demo as vg3-a (no prefetch: CPU0 12570, GPU 10690; prefetch about
       1400 more for CPU0 and 1000 less for the GPU): a GPU burst asks, and
       CPU0 work in the two windows without prefetch makes the trial favor
       it although CPU0 limits there (vg3-a: kept on in 45 of 64 windows
       with 139 us of wait per frame without it). */
    const struct scene md_demo_f = {"MD demo f", 12570, 10690, 1000, 1400,
        {0, 0, 0, 0, 4000}, 0, {0, 0, 0, 0, 0, 0, 2000, 2000}};

    for (unsigned lag = 2; lag <= 8; lag += 6)
    {
        steady(&md_title, 8192, 1, lag, 0.98, 1, 0.005);
        steady(&md_title, 8192, 2, lag, 0.98, 1, 0.005);
        steady(&md_demo_a, 65536, 1, lag, 0, 0.06, 0.002);
        steady(&md_demo_b, 65536, 1, lag, 0, 0.06, 0.002);
        steady(&md_demo_c, 65536, 1, lag, 0, 0.06, 0.002);
        steady(&md_demo_d, 65536, 1, lag, 0, 0.06, 0.002);
        steady(&md_demo_e, 65536, 1, lag, 0, 0.06, 0.002);
        steady(&t3, 8192, 1, lag, 0, 0, 0);
        steady(&gt2, 8192, 2, lag, 0, 0, 0);
        steady(&flip, 65536, 1, lag, 0.95, 1, 0.01);
        steady(&md_demo_f, 65536, 1, lag, 0, 0.06, 0.004);
    }

    /* MD demo after MD title (a state load keeps the state): off, and it
       stays off */
    struct run d = {.lag = 2};
    run_frames(&d, &md_title, 1024, 1);
    assert(d.on);
    pcsx_gpu_limit_reset(&d.limit);
    run_frames(&d, &md_demo_b, 1024, 1);
    assert(!d.on);
    unsigned on_frames = d.on_frames;
    run_frames(&d, &md_demo_b, 16384, 1);
    assert(d.on_frames - on_frames < 16384 / 25);

    /* A trial that keeps the old state doubles the hold up to HOLD_MAX; a
       change after a long stable time starts from the short hold. */
    struct run f = {.lag = 2};
    run_frames(&f, &md_demo_a, 65536, 1);
    assert(f.limit.hold == HOLD_MAX);
    struct run g = {.lag = 2};
    run_frames(&g, &md_title, 4 * HOLD_MAX * WINDOW, 1);
    pcsx_gpu_limit_reset(&g.limit);
    run_frames(&g, &t3, 4 * HOLD_MAX * WINDOW, 1);
    assert(!g.on && g.limit.hold == HOLD_MIN);

    /* The trial order: asked, old, old, asked */
    struct pcsx_gpu_limit l = {0};
    static const int order[TRIAL] = {1, 0, 0, 1};
    uint32_t w = 0xffffff00u, t = 0xfffff000u, frame = 100;
    assert(pcsx_gpu_limit_update(&l, l.on, frame, w, 0, t) < 0);
    w += WINDOW * LIMIT_WAIT_US;
    frame += WINDOW;
    t += WINDOW * 12000;
    assert(pcsx_gpu_limit_update(&l, l.on, frame, w, 0, t) == 1 && l.trying);
    for (int i = 0; i < TRIAL; i++)
    {
        assert(l.on == order[i]);
        /* 3 % faster with prefetch, and CPU0 waits without it: kept */
        frame += WINDOW;
        w += l.on ? 0 : WINDOW * TRIAL_WAIT_US;
        t += WINDOW * (l.on ? 11640 : 12000);
        int on = pcsx_gpu_limit_update(&l, l.on, frame, w, 0, t);
        assert(i < TRIAL - 1 ? on == order[i + 1] : on == 1 && !l.trying && l.trial == 1);
    }
    /* 3 % faster with prefetch, but CPU0 did not wait without it: off */
    struct pcsx_gpu_limit q = {0};
    uint32_t qw = 0, qt = 0, qf = 0;
    pcsx_gpu_limit_update(&q, q.on, qf, qw, 0, qt);
    qf += WINDOW;
    qw += WINDOW * LIMIT_WAIT_US;
    qt += WINDOW * 12000;
    assert(pcsx_gpu_limit_update(&q, q.on, qf, qw, 0, qt) == 1 && q.trying);
    for (int i = 0; i < TRIAL; i++)
    {
        qf += WINDOW;
        qw += q.on ? 0 : WINDOW * (TRIAL_WAIT_US - 1);
        qt += WINDOW * (q.on ? 11640 : 12000);
        pcsx_gpu_limit_update(&q, q.on, qf, qw, 0, qt);
    }
    assert(!q.on && !q.trying && q.trial == 0);
    /* Totals that wrap, a frame count that goes back or jumps, and a reset
       during a trial: the next update starts in the caller's state */
    assert(pcsx_gpu_limit_update(&l, l.on, 50, w, 0, t) < 0 && l.frame == 50);
    assert(pcsx_gpu_limit_update(&l, l.on, 50 + WINDOW_MAX + 1, w, 0, t) < 0);
    assert(l.frame == 50 + WINDOW_MAX + 1 && l.on);
    struct pcsx_gpu_limit m = {0};
    pcsx_gpu_limit_update(&m, false, 0, 0, 0, 0);
    assert(pcsx_gpu_limit_update(&m, false, WINDOW, WINDOW * LIMIT_WAIT_US, 0,
            WINDOW * 10000) == 1);
    pcsx_gpu_limit_reset(&m);
    assert(pcsx_gpu_limit_update(&m, true, 2 * WINDOW, 0, 0, 0) < 0 && m.on && !m.trying);
    assert(m.frame == 2 * WINDOW);
    /* A change the caller could not make ends the trial without a result;
       the hold counts from there. */
    struct pcsx_gpu_limit n = {0};
    pcsx_gpu_limit_update(&n, false, 0, 0, 0, 0);
    assert(pcsx_gpu_limit_update(&n, false, WINDOW, WINDOW * LIMIT_WAIT_US, 0,
            WINDOW * 10000) == 1);
    assert(pcsx_gpu_limit_update(&n, false, 2 * WINDOW, 2 * WINDOW * LIMIT_WAIT_US, 0,
            2 * WINDOW * 10000) < 0);
    assert(!n.on && !n.trying && n.changed == n.windows && n.frame == 2 * WINDOW);
    /* Just below the limit does not count. */
    struct pcsx_gpu_limit k = {0};
    pcsx_gpu_limit_update(&k, false, 0, 0, 0, 0);
    for (uint32_t i = 1; i <= 8; i++)
        assert(pcsx_gpu_limit_update(&k, false, i * WINDOW, i * (WINDOW * LIMIT_WAIT_US - 1),
                0, i * WINDOW * 10000) == 0);
    printf("PASS gpu limit\n");
    return 0;
}
