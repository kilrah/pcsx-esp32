/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_pace.c: steps, and a closed loop against a scene model. A frame has
   slack microseconds that the hold can move (the wait at the flip without a
   hold) and fixed microseconds of other GPU waits (syncs) that it cannot. A
   hold h leaves max(slack - h, 0) + fixed of wait inside retro_run; past the
   slack the GPU thread waits h - slack for commands and the frame is that
   much longer. oversleep is added to every hold taken. */

#include <assert.h>
#include <stdio.h>

#include "pcsx_pace.c"

static const struct pcsx_pace_params P = {PCSX_PACE_MARGIN_US, PCSX_PACE_CAP_US};
#define M PCSX_PACE_MARGIN_US
#define CAP PCSX_PACE_CAP_US

struct loop
{
    struct pcsx_pace pace;
    uint64_t late_us, wait_us, held_us;
    unsigned frames, late;
};

static void frames(struct loop *l, unsigned n, uint32_t slack, uint32_t jitter, uint32_t fixed,
        uint32_t oversleep)
{
    for (unsigned i = 0; i < n; i++)
    {
        uint32_t s = slack + (jitter ? (l->frames * 2654435761u >> 16) % jitter : 0);
        uint32_t hold = l->pace.hold, held = hold ? hold + oversleep : 0;
        uint32_t wait = (s > held ? s - held : 0) + fixed, idle = held > s ? held - s : 0;

        if (idle)
        {
            l->late++;
            l->late_us += idle;
        }
        l->wait_us += wait;
        l->held_us += held;
        l->frames++;
        pcsx_pace_next(&l->pace, &P, hold, held, wait, idle, true);
    }
}

/* A reset and 2 frames of the slack without a hold: returns the hold */
static uint32_t prime(struct pcsx_pace *p, const struct pcsx_pace_params *params, uint32_t slack)
{
    pcsx_pace_reset(p);
    pcsx_pace_next(p, params, 0, 0, slack, 0, true);
    return pcsx_pace_next(p, params, 0, 0, slack, 0, true);
}

static struct loop run(uint32_t slack, uint32_t jitter, uint32_t fixed, uint32_t oversleep, unsigned n)
{
    struct loop l = {0};

    pcsx_pace_reset(&l.pace);
    frames(&l, n, slack, jitter, fixed, oversleep);
    return l;
}

int main(void)
{
    struct pcsx_pace p;

    /* Steps: the median slack of the last 3 frames less the margin; no hold
       until 2 frames tell */
    pcsx_pace_reset(&p);
    assert(pcsx_pace_next(&p, &P, 0, 0, 3000, 0, true) == 0);
    assert(pcsx_pace_next(&p, &P, 0, 0, 3000, 0, true) == 3000 - M);
    /* a single spike does not count */
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 4000, 0, true) == 3000 - M);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 700, 0, true) == 3000 - M);
    /* nor a single dip; a second one does */
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 400, 0, true) == 3000 - M);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 400, 0, true) == 2700 - M);
    /* two spikes in a row do */
    assert(prime(&p, &P, 3000) == 3000 - M);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 2700, 0, true) == 3000 - M);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 2700, 0, true) == 5000 - M);
    /* nearly late: cut by twice the shortfall */
    assert(prime(&p, &P, 3000) == 2300);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 100, 0, true) == 3000 - M - 2 * (M - 100));
    assert(prime(&p, &P, 3000) == 2300);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 200, 0, true) == 3000 - M - 2 * (M - 200));
    /* only the hold asked counts: an oversleep is no slack */
    pcsx_pace_reset(&p);
    pcsx_pace_next(&p, &P, 1000, 4000, 2000, 0, true);
    assert(pcsx_pace_next(&p, &P, 1000, 4000, 2000, 0, true) == 3000 - M);
    /* a late frame: its hold less the GPU thread's wait is the ceiling,
       which then rises by 1/32 of the margin a frame */
    assert(prime(&p, &P, 3900) == 3200);
    assert(pcsx_pace_next(&p, &P, 3000, 3000, 900, 500, true) == 2500 && p.ceiling == 2500 && p.ceiled);
    assert(pcsx_pace_next(&p, &P, 2500, 2500, 1500, 0, true) == 2500 + M / 32);
    assert(pcsx_pace_next(&p, &P, 2500, 2500, 1500, 300, true) == 2200 && p.ceiling == 2200 && p.ceiled);
    assert(prime(&p, &P, 3000) == 3000 - M && !p.ceiled);
    /* a small margin still rises, by 1 us a frame */
    struct pcsx_pace_params small = {31, CAP};
    pcsx_pace_reset(&p);
    pcsx_pace_next(&p, &small, 1000, 1000, 2000, PCSX_PACE_LATE_MIN_US, true);
    uint32_t c0 = p.ceiling;
    pcsx_pace_next(&p, &small, 0, 0, 2000, 0, true);
    assert(p.ceiling == c0 + 1);
    /* it goes when it rises past the cap */
    pcsx_pace_reset(&p);
    pcsx_pace_next(&p, &P, 3000, 3000, 900, 200, true);
    for (int i = 0; i < 200; i++)
        pcsx_pace_next(&p, &P, 0, 0, 3000, 0, true);
    assert(p.ceiling == UINT32_MAX);
    /* cap, least, gate */
    assert(prime(&p, &P, 20000) == CAP);
    assert(prime(&p, &P, M + PCSX_PACE_MIN_US - 1) == 0);
    assert(prime(&p, &P, M + PCSX_PACE_MIN_US) == PCSX_PACE_MIN_US);
    assert(pcsx_pace_next(&p, &P, 0, 0, 5000, 0, false) == 0 && !p.hold && p.ceiling == UINT32_MAX);
    /* the gate clears the slacks too */
    assert(pcsx_pace_next(&p, &P, 0, 0, 5000, 0, true) == 0);
    /* not GPU-bound: no wait and the GPU thread idles through the hold: it
       goes at once; without the idle it goes in three frames */
    prime(&p, &P, 3000);
    assert(pcsx_pace_next(&p, &P, 2300, 2300, 0, 2300, true) == 0);
    prime(&p, &P, 3000);
    uint32_t h1 = pcsx_pace_next(&p, &P, 2300, 2300, 0, 0, true);
    uint32_t h2 = pcsx_pace_next(&p, &P, h1, h1, 0, 0, true);
    assert(h1 < 2300 && h2 <= PCSX_PACE_MIN_US && pcsx_pace_next(&p, &P, h2, h2, 0, 0, true) == 0);
    /* the parameters */
    struct pcsx_pace_params m2 = {1200, 2500};
    assert(prime(&p, &m2, 3000) == 1800);
    pcsx_pace_next(&p, &m2, 0, 0, 9000, 0, true);
    assert(pcsx_pace_next(&p, &m2, 0, 0, 9000, 0, true) == 2500);

    /* Closed loop: GPU-bound, 3.3 ms of slack with 1 ms of jitter: the hold
       follows the frames; late frames rare and short */
    struct loop l = run(3300, 1000, 0, 0, 4096);
    double held = (double)l.held_us / l.frames, wait = (double)l.wait_us / l.frames;
    printf("GPU-bound 3.3 +0..1 ms: held %.0f us, wait left %.0f us, late %u of %u frames, %.1f us each\n",
            held, wait, l.late, l.frames, l.late ? (double)l.late_us / l.late : 0.0);
    assert(held > 3300 - 2 * M && l.late * 50 < l.frames);
    /* With only fixed waits, the hold stays near zero. */
    struct loop f = run(0, 0, 1000, 0, 512);
    printf("fixed 1 ms, no slack: hold %u us, late %u frames, %.1f us late per frame\n", f.pace.hold, f.late,
            (double)f.late_us / f.frames);
    fflush(stdout);
    assert(f.late_us < 100ull * f.frames && f.pace.hold < 1000);
    /* the same with 2 ms of movable slack: the hold takes it, not the fixed
       part; it may pass it by less than the late threshold (not learned) */
    struct loop g = run(2000, 0, 1000, 0, 512);
    printf("fixed 1 ms + 2 ms slack: hold %u us, late %u frames, %.0f us late per frame\n", g.pace.hold, g.late,
            (double)g.late_us / g.frames);
    fflush(stdout);
    assert(g.pace.hold < 2000 + PCSX_PACE_LATE_MIN_US && g.late_us < (uint64_t)PCSX_PACE_LATE_MIN_US * g.frames);
    /* Oversleep must not make the next hold grow. */
    struct loop o = run(3300, 0, 0, 2700, 512);
    printf("oversleep 2.7 ms: hold %u us, late %u frames, %.0f us late per frame\n", o.pace.hold, o.late,
            (double)o.late_us / o.frames);
    assert(o.pace.hold < 3300 && o.late_us < 1500ull * o.frames);
    /* Stray GPU idle the hold does not cause (100 us every 4th frame, 5 us
       every frame; the frontend passes the whole frame's): under the late
       threshold, the hold stays */
    for (int k = 0; k < 2; k++)
    {
        struct pcsx_pace q;
        pcsx_pace_reset(&q);
        for (unsigned f = 0; f < 4096; f++)
        {
            uint32_t s = 3500, held = q.hold, wait = s > held ? s - held : 0;
            uint32_t stray = k ? 5 : f % 4 == 3 ? 100 : 0;
            pcsx_pace_next(&q, &P, held, held, wait, (held > s ? held - s : 0) + stray, true);
        }
        assert(q.hold == 3500 - M);
    }
    /* The queue keeps the GPU busy during the hold. Idle after the hold
       still reduces the next hold when the first commands arrive late. */
    {
        struct pcsx_pace q;
        pcsx_pace_reset(&q);
        uint64_t idle_sum = 0;
        for (unsigned f = 0; f < 512; f++)
        {
            /* movable slack 1 ms; 1 ms of fixed wait in the flip call */
            uint32_t s = 1000, held = q.hold, wait = (s > held ? s - held : 0) + 1000;
            uint32_t idle = held > s ? held - s : 0;	/* falls after the hold */
            idle_sum += idle;
            pcsx_pace_next(&q, &P, held, held, wait, idle, true);
        }
        printf("first commands late, 1 ms movable + 1 ms fixed: hold %u us, %.0f us idle per frame\n", q.hold,
                (double)idle_sum / 512);
        assert(idle_sum < (uint64_t)PCSX_PACE_LATE_MIN_US * 512);
    }
    /* GPU idle without a hold does not teach a ceiling. */
    pcsx_pace_reset(&p);
    for (int i = 0; i < 50; i++)
        pcsx_pace_next(&p, &P, 0, 0, 0, 5000, true);
    assert(p.ceiling == UINT32_MAX);
    /* back to GPU-bound: the full hold after 2 frames */
    pcsx_pace_next(&p, &P, 0, 0, 3300, 0, true);
    assert(pcsx_pace_next(&p, &P, 0, 0, 3300, 0, true) == 3300 - M && !p.ceiled);
    /* a ceiling learned with a hold goes after 16 frames without one */
    pcsx_pace_reset(&p);
    pcsx_pace_next(&p, &P, 2000, 2000, 900, 500, true);
    assert(p.ceiling == 1500);
    for (int i = 0; i < PCSX_PACE_RELEASE - 1; i++)
        pcsx_pace_next(&p, &P, 0, 0, 0, 0, true);
    assert(p.ceiling != UINT32_MAX);
    pcsx_pace_next(&p, &P, 0, 0, 0, 0, true);
    assert(p.ceiling == UINT32_MAX);
    /* idle at the threshold counts */
    pcsx_pace_reset(&p);
    pcsx_pace_next(&p, &P, 3000, 3000, 900, PCSX_PACE_LATE_MIN_US - 1, true);
    assert(p.ceiling == UINT32_MAX);
    pcsx_pace_next(&p, &P, 3000, 3000, 900, PCSX_PACE_LATE_MIN_US, true);
    assert(p.ceiling == 3000 - PCSX_PACE_LATE_MIN_US);
    /* The GPU runs dry in the hold only when the hold passes a frame whose
       slack dips (every 4th frame 300 us less): the ceiling settles under
       the dip instead of drifting to 0 */
    {
        struct pcsx_pace q;
        pcsx_pace_reset(&q);
        unsigned late = 0;
        for (unsigned f = 0; f < 4096; f++)
        {
            uint32_t s = f % 4 == 3 ? 3200 : 3500, held = q.hold, wait = s > held ? s - held : 0;
            uint32_t during = held > s ? held - s : 0;
            late += during > 0;
            pcsx_pace_next(&q, &P, held, held, wait, during, true);
        }
        printf("dips of 300 us / 4 frames: hold %u us, ceiling %u, late %u of 4096\n", q.hold, q.ceiling, late);
        assert(q.hold >= 2500 && late < 4096 / 4);
    }
    /* An isolated slack spike does not start a hold. */
    {
        struct pcsx_pace q;
        pcsx_pace_reset(&q);
        uint64_t held_sum = 0, late_sum = 0;
        for (unsigned f = 0; f < 4096; f++)
        {
            uint32_t s = f % 8 == 7 ? 4000 : 0, held = q.hold, wait = s > held ? s - held : 0;
            uint32_t late = held > s ? held - s : 0;
            held_sum += held;
            late_sum += late;
            pcsx_pace_next(&q, &P, held, held, wait, late, true);
        }
        printf("no slack, 4 ms spike / 8 frames: hold %.0f us, late %.0f us per frame\n", (double)held_sum / 4096,
                (double)late_sum / 4096);
        assert(held_sum < 100ull * 4096);
    }
    /* A heavier stretch (0.5 ms of slack): the hold drops at once */
    struct loop h = l;
    frames(&h, 1, 500, 0, 0, 0);
    frames(&h, 1, 500, 0, 0, 0);
    /* the late frame's ceiling holds it near the slack until the median
       has 2 such frames */
    assert(h.pace.hold <= 500 + M / 32);
    frames(&h, 1, 500, 0, 0, 0);
    assert(h.pace.hold == 0);
    /* Not GPU-bound any more: hold 0 within 2 frames */
    struct loop n = l;
    frames(&n, 2, 0, 0, 0, 0);
    assert(n.pace.hold == 0);
    /* Back to GPU-bound: the hold comes back as the ceiling the late frames
       left rises (about 2 s of frames at most) */
    frames(&n, 8, 3300, 0, 0, 0);
    frames(&n, 150, 3300, 0, 0, 0);
    assert(n.pace.hold == 3300 - M);
    /* Big slack: held at the cap */
    struct loop c = run(9000, 0, 0, 0, 200);
    assert(c.pace.hold == CAP && !c.late);
    printf("PASS pace\n");
    return 0;
}
