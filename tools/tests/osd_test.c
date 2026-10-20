/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_osd.c: status text in the bars at UI scale 1 and
   2: text at its place at scale 1, and scale 2 is every pixel of scale 1
   as a 2x2 block. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "p4_osd.c"

void mock_log(const char *format, ...)
{
}

int64_t esp_timer_get_time(void)
{
    return 5000000;
}

uint32_t pcsx_profile_frame_count(void)
{
    return 300;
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
    printf("PASS\n");
    return 0;
}
