/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_osd.c: status text in the bars at UI scale 1 and
   2: text at its place at scale 1, and scale 2 is every pixel of scale 1
   as a 2x2 block. While no frame ends the text keeps its values, and an
   interval with a stop or state request is left out (also with a last
   frame ending after the last sample, a stop just after a sample, and a
   short menu). FPS is followed by the frames skipped per second in
   brackets, "(0)" included, also with frameskip off. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "p4_osd.c"

void mock_log(const char *format, ...)
{
}

static int64_t now_us = 5000000, frame_us;
static uint32_t frame_count = 300, interruptions, pending;

int64_t esp_timer_get_time(void)
{
    return now_us;
}

uint32_t pcsx_profile_progress(int64_t *last_us, uint32_t *count)
{
    *last_us = frame_us;
    *count = interruptions;
    return frame_count;
}

/* The frames frameskip skipped so far */
static uint32_t skipped_total, skip_every, skipped_reads;
/* With skip_race, a frame is skipped right after each read. */
static bool skip_race;

uint32_t pcsx_profile_skipped(void)
{
    uint32_t total = skipped_total;

    skipped_reads++;
    if (skip_race)
        skipped_total++;
    return total;
}

static bool has(int box, const char *text)
{
    return strstr(boxes[box].text, text) != NULL;
}

/* Runs for us microseconds at 60 frames and 60 sent frames a second, an
   update every 1/60 s; with stopped, no frames run. */
static uint32_t sent_count;
static void run(int64_t us, bool stopped)
{
    for (int64_t t = 0; t < us; t += 16667)
    {
        now_us += 16667;
        if (!stopped)
        {
            frame_count++;
            frame_us = now_us;
            interruptions += pending;
            pending = 0;
            if (skip_every && frame_count % skip_every == 0)
                skipped_total++;
            else
                sent_count++;
        }
        p4_osd_update(sent_count);
    }
}

/* About 60 FPS and 100% speed (updates fall up to 1/60 s past a second) */
static bool playing(void)
{
    return (has(BOX_TOP_RIGHT, "59.9") || has(BOX_TOP_RIGHT, "60.0")) && has(BOX_TOP_RIGHT, "100%");
}

static char text[OSD_CHARS + 1];

static void keep_text(void)
{
    strcpy(text, boxes[BOX_TOP_RIGHT].text);
}

static bool same_text(void)
{
    return !strcmp(text, boxes[BOX_TOP_RIGHT].text);
}

/* A stop ends: the frontend counts it, published with the next frame end
   (pcsx_profile_interrupted) */
static void resume(void)
{
    pending++;
}

static void check_pause(void)
{
    run(2100000, false);
    assert(playing());
    /* 3 s stopped: the text stays; after the stop, the next interval has
       the playing values. */
    keep_text();
    run(3000000, true);
    assert(same_text());
    resume();
    run(1100000, false);
    assert(playing());

    /* No frame and no sample for 248 ms after one: nothing new is shown. */
    run(46 * 16667, false);
    keep_text();
    now_us += 248000;
    p4_osd_update(sent_count);
    now_us += 248000;
    p4_osd_update(sent_count);
    assert(same_text());
    resume();
    run(1100000, false);
    assert(playing());

    /* The last frame ends after the last sample, then 260 ms stopped */
    run(46 * 16667, false);
    keep_text();
    now_us += 16667;
    frame_count++;
    frame_us = now_us;
    sent_count++;
    now_us += 260000;
    p4_osd_update(sent_count);
    assert(same_text());
    resume();
    run(1100000, false);
    assert(playing());

    /* An update between the resume and the first frame after it, then that
       frame: the stop stays out (the text is kept until a full interval) */
    run(2100000, false);
    keep_text();
    run(3000000, true);
    resume();
    p4_osd_update(sent_count);
    assert(same_text());
    run(16667, false);
    assert(same_text());
    run(1100000, false);
    assert(playing());

    /* A 200 ms menu with a frame not yet sampled when it opens */
    run(500000, false);
    now_us += 16667;
    frame_count++;
    frame_us = now_us;
    sent_count++;
    run(200000, true);
    resume();
    run(1100000, false);
    assert(playing());
}

uint32_t pcsx_profile_rate_millihz(void)
{
    return 59940;
}

uint32_t pcsx_profile_code_cache_usage(uint32_t *used, uint32_t *flushes)
{
    *used = 1200 * 1024;
    *flushes = 3;
    return 2 * 1024 * 1024;
}

#define W 320
#define ROWS P4_OSD_ROWS

static uint16_t one[2][ROWS * W];
static uint16_t two[2][ROWS * 2 * W * 2];

int main(void)
{
    p4_osd_init(W, 1);
    p4_osd_draw(one[0], one[1]);
    /* No new sample within a second: the same text at scale 2. */
    p4_osd_init(W * 2, 2);
    p4_osd_draw(two[0], two[1]);

    /* "CPU" starts the top bar: ink at (1, 1), its shadow one pixel lower
       right. */
    const uint8_t *c = p4_font_glyph('C');
    for (int row = 0; row < P4_FONT_HEIGHT; row++)
        for (int column = 0; column < P4_FONT_WIDTH; column++)
            if (c[row] >> column & 1)
                assert(one[0][(1 + row) * W + 1 + column] == COLOR_LABEL);
    for (int bar = 0; bar < 2; bar++)
    {
        int lit = 0;
        for (int i = 0; i < ROWS * W; i++)
            lit += one[bar][i] != 0;
        assert(lit > 100);
        for (int y = 0; y < ROWS * 2; y++)
            for (int x = 0; x < W * 2; x++)
                assert(two[bar][y * W * 2 + x] == one[bar][y / 2 * W + x / 2]);
    }
    check_pause();

    /* Nothing skipped (frameskip off or idle): "(0)" in the normal color */
    run(1100000, false);
    assert(playing() && has(BOX_TOP_RIGHT, "60.0 (0)") + has(BOX_TOP_RIGHT, "59.9 (0)") == 1);
    const struct box *b = &boxes[BOX_TOP_RIGHT];
    assert(b->color[strchr(b->text, '(') - b->text + 1] == COLOR_GOOD);
    /* Every second frame skipped: 30 sent and 30 skipped a second, the
       count in the warning color */
    skip_every = 2;
    run(2100000, false);
    assert(has(BOX_TOP_RIGHT, " (30)"));
    assert(has(BOX_TOP_RIGHT, "29.9") || has(BOX_TOP_RIGHT, "30.0"));
    assert(b->color[strchr(b->text, '(') - b->text + 1] == COLOR_WARN);
    /* One read per update: a skip between reads would fall in no interval. */
    skip_every = 0;
    skip_race = true;
    uint32_t reads = skipped_reads;
    run(2100000, false);
    assert(skipped_reads - reads == 126);
    assert(has(BOX_TOP_RIGHT, " (60)") || has(BOX_TOP_RIGHT, " (59)"));
    skip_race = false;
    printf("PASS\n");
    return 0;
}
