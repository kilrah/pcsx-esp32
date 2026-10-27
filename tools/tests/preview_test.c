/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_png.h"
#include "pcsx_preview.h"

/* Padded rows, as with CONFIG_PCSX_VRAM_PAD, and plain ones */
static const int row_sizes[] = {2112, 2048};
static uint8_t vram[2112 * 512], rgb[PCSX_PNG_RGB_BYTES];
static int row_bytes;

static void put16(int row, int x, unsigned p)
{
    uint8_t *at = vram + row * row_bytes + x * 2;
    at[0] = p;
    at[1] = p >> 8;
}

static unsigned bgr555(unsigned r, unsigned g, unsigned b)
{
    return r | g << 5 | b << 10;
}

static unsigned expand(unsigned v)
{
    return v << 3 | v >> 2;
}

static const uint8_t *pixel(int x, int y)
{
    return rgb + (y * PCSX_PNG_WIDTH + x) * 3;
}

static void is(int x, int y, unsigned r, unsigned g, unsigned b)
{
    const uint8_t *p = pixel(x, y);
    if (p[0] != r || p[1] != g || p[2] != b)
    {
        printf("pixel %d,%d: %u %u %u, not %u %u %u\n", x, y, p[0], p[1], p[2], r, g, b);
        assert(0);
    }
}

/* A 1:1 display of 160 x 120 */
static struct pcsx_preview_frame one_to_one(int vram_x, int vram_y)
{
    return (struct pcsx_preview_frame){.vram_offset = vram_y * row_bytes + vram_x * 2,
            .w = 160, .h = 120, .out_w = 160, .out_h = 120};
}

static void flat(void)
{
    /* 320 x 240, all one colour: each output pixel is that colour. */
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            put16(y, x, bgr555(31, 16, 1));
    struct pcsx_preview_frame f = {.w = 320, .h = 240, .out_w = 320, .out_h = 240};
    pcsx_preview(&f, vram, row_bytes, rgb);
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        for (int x = 0; x < PCSX_PNG_WIDTH; x++)
            is(x, y, 255, expand(16), expand(1));

    /* Borders outside the crop are black and count in the average. */
    f = (struct pcsx_preview_frame){.x = 16, .y = 8, .w = 287, .h = 224, .out_w = 320,
            .out_h = 240};
    pcsx_preview(&f, vram, row_bytes, rgb);
    is(7, 10, 0, 0, 0);
    is(8, 10, 255, expand(16), expand(1));
    is(10, 3, 0, 0, 0);
    is(10, 4, 255, expand(16), expand(1));
    /* Display rows 232..233 and columns 302..303 are half outside. */
    is(10, 116, 0, 0, 0);
    is(10, 115, 255, expand(16), expand(1));
    is(151, 10, 128, 66, 4);

    /* Blanked: black */
    f.blank = true;
    pcsx_preview(&f, vram, row_bytes, rgb);
    is(80, 60, 0, 0, 0);
}

static void areas(void)
{
    /* 640 wide: four pixels per output pixel, averaged */
    for (int x = 0; x < 640; x++)
        put16(0, x, bgr555(x & 3 ? 0 : 31, 0, 0));
    struct pcsx_preview_frame f = {.w = 640, .h = 1, .out_w = 640, .out_h = 120};
    pcsx_preview(&f, vram, row_bytes, rgb);
    for (int x = 0; x < PCSX_PNG_WIDTH; x++)
        is(x, 0, 64, 0, 0);
    /* 256 wide: 1 or 2 columns per output pixel */
    for (int x = 0; x < 256; x++)
        put16(0, x, bgr555(x & 1 ? 31 : 0, 0, 0));
    f = (struct pcsx_preview_frame){.w = 256, .h = 1, .out_w = 256, .out_h = 120};
    pcsx_preview(&f, vram, row_bytes, rgb);
    is(0, 0, 0, 0, 0);
    is(1, 0, 128, 0, 0);
    is(2, 0, 255, 0, 0);
}

static void wraps(void)
{
    /* Columns from VRAM x 1000 wrap to x 0; rows from 450 wrap to 0. */
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            put16(y, x, bgr555(x & 31, x >> 5 & 31, y & 31));
    struct pcsx_preview_frame f = one_to_one(1000, 450);
    pcsx_preview(&f, vram, row_bytes, rgb);
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        for (int x = 0; x < PCSX_PNG_WIDTH; x++)
        {
            int vx = (1000 + x) & 1023, vy = (450 + y) & 511;
            is(x, y, expand(vx & 31), expand(vx >> 5 & 31), expand(vy & 31));
        }

    /* 24-bit: three bytes per pixel, R first; a pixel may cross the wrap. */
    for (int y = 0; y < 512; y++)
        for (int i = 0; i < 2048; i++)
            vram[y * row_bytes + i] = (uint8_t)(i * 7 + y);
    f = one_to_one(1023, 500);
    f.bgr24 = true;
    pcsx_preview(&f, vram, row_bytes, rgb);
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        for (int x = 0; x < PCSX_PNG_WIDTH; x++)
        {
            int at = 2046 + 3 * x, vy = (500 + y) & 511;
            is(x, y, (uint8_t)((at & 2047) * 7 + vy), (uint8_t)(((at + 1) & 2047) * 7 + vy),
                    (uint8_t)(((at + 2) & 2047) * 7 + vy));
        }
}

/* 480-line frames: even VRAM rows red, odd rows blue */
static void fields(void)
{
    static const struct
    {
        bool ilace, downscale;
        enum pcsx_interlace mode;
        int field;
        unsigned r, b;
    } cases[] = {
        {true, false, PCSX_INTERLACE_DISCARD, 1, 255, 0},
        {true, false, PCSX_INTERLACE_BOB, 0, 255, 0},
        {true, false, PCSX_INTERLACE_BOB, 1, 0, 255},
        {true, true, PCSX_INTERLACE_BOB, 3, 0, 255},
        {true, false, PCSX_INTERLACE_PROGRESSIVE, 1, 128, 128},
        {true, false, PCSX_INTERLACE_WEAVE, 0, 128, 128},
        {false, true, PCSX_INTERLACE_BOB, 1, 255, 0},
        {false, false, PCSX_INTERLACE_DISCARD, 1, 128, 128},
    };

    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            put16(y, x, y & 1 ? bgr555(0, 0, 31) : bgr555(31, 0, 0));
    /* The crop starts on an odd VRAM row and an odd display row. */
    for (int start = 0; start < 2; start++)
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        {
            struct pcsx_preview_frame f = {.vram_offset = (11 + start) * row_bytes, .y = 1,
                    .w = 640, .h = 478, .out_w = 640, .out_h = 480, .ilace = cases[i].ilace,
                    .downscale = cases[i].downscale, .ilace_mode = cases[i].mode,
                    .field = cases[i].field};
            pcsx_preview(&f, vram, row_bytes, rgb);
            for (int y = 1; y < PCSX_PNG_HEIGHT - 1; y++)
                is(80, y, cases[i].r, 0, cases[i].b);
        }
}

/* A crop cut on the left near the right edge: the skipped pixels wrap in
   the row, not into the next one. */
static void crop_offset(void)
{
    assert(pcsx_preview_offset(1000, 10, 64, false, row_bytes) == 10 * row_bytes + 80);
    assert(pcsx_preview_offset(1000, 10, 64, true, row_bytes) == 10 * row_bytes + 144);
    assert(pcsx_preview_offset(8, 515, 0, false, row_bytes) == 3 * row_bytes + 16);
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            put16(y, x, bgr555(x & 31, y & 31, x >> 5 & 31));
    struct pcsx_preview_frame f = {.vram_offset = pcsx_preview_offset(1000, 10, 64, false,
            row_bytes), .w = 160, .h = 120, .out_w = 160, .out_h = 120};
    pcsx_preview(&f, vram, row_bytes, rgb);
    is(0, 0, expand(40 & 31), expand(10), expand(40 >> 5));
    is(0, 1, expand(40 & 31), expand(11), expand(40 >> 5));
}

int main(void)
{
    for (unsigned i = 0; i < sizeof(row_sizes) / sizeof(row_sizes[0]); i++)
    {
        row_bytes = row_sizes[i];
        memset(vram, 0, sizeof(vram));
        flat();
        areas();
        wraps();
        fields();
        crop_offset();
    }
    puts("PASS");
    return 0;
}
