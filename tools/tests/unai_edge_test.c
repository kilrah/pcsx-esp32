/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Textured sprites and polygons whose texels or CLUT entries lie near and past
   column 1023, through the renderer and the port spans. Prints a hash of the
   logical VRAM; builds with VRAM_STRIDE 1024 and 1056 must print the same
   hash. Sources stay in rows 0 .. 290 and destinations in rows 300 .. 511;
   then sprites read texels they draw, in their row and past column 1023 of
   it, and CLUT entries they draw past column 1023. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "plugin_lib.h"

struct psx_gpu gpu;
const unsigned char cmd_lengths[256] = {
    [0x24] = 6, [0x25] = 6, [0x26] = 6, [0x27] = 6,
    [0x2c] = 8, [0x2d] = 8, [0x2e] = 8, [0x2f] = 8,
    [0x34] = 8, [0x35] = 8, [0x36] = 8, [0x37] = 8,
    [0x3c] = 11, [0x3d] = 11, [0x3e] = 11, [0x3f] = 11,
    [0x64] = 3, [0x65] = 3, [0x66] = 3, [0x67] = 3,
    [0x74] = 2, [0x75] = 2, [0x76] = 2, [0x77] = 2,
    [0x7c] = 2, [0x7d] = 2, [0x7e] = 2, [0x7f] = 2,
};

int prim_try_simplify_quad_t(void *simplified, const void *prim)
{
    return 0;
}

int prim_try_simplify_quad_gt(void *simplified, const void *prim)
{
    return 0;
}

int renderer_do_cmd_list(uint32_t *list, int list_len, uint32_t *ex_regs,
        int *cycles_sum_out, int *cycles_last, int *last_cmd);

#define ROWS 1024
#define CASES 3000

static uint32_t seed = 1;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

static uint32_t hash(uint32_t h, const uint16_t *p, int n)
{
    for (int i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static void run(uint32_t *list, int n)
{
    uint32_t ex_regs[8] = {0};
    int sum = 0, last = 0, last_cmd = 0;

    renderer_do_cmd_list(list, n, ex_regs, &sum, &last, &last_cmd);
}

/* u (low byte) and v: any, or u within 8 of the row end at texel edge */
static uint32_t texel(int near, int edge)
{
    uint32_t u = near && edge < 256 + 8 ? (uint32_t)(edge - 8 + (int)(next() % 16)) & 0xff
        : next() & 0xff;
    return (next() & 0xff) << 8 | u;
}

/* A destination vertex in columns 0 .. 1023 and rows 300 .. 511 */
static uint32_t xy(void)
{
    return (300 + next() % 212) << 16 | next() % 1024;
}

int main(void)
{
    uint32_t h = 2166136261u;

    gpu.vram = aligned_alloc(64, VRAM_STRIDE * ROWS * 2);
    if (!gpu.vram)
        return 1;
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < VRAM_STRIDE; x++)
            *VRAM_MEM_XY(gpu.vram, x, y) = x < 1024 ? next() : 0x5aa5;
    renderer_init();
    for (int c = 0; c < CASES; c++)
    {
        /* every quarter: options off; lighting and blending; with dithering;
           forced dithering */
        if (c % (CASES / 4) == 0) {
            struct rearmed_cbs cbs = {0};
            int k = c / (CASES / 4);
            cbs.gpu_unai.lighting = cbs.gpu_unai.blending = k > 0;
            cbs.dithering = k > 1 ? k - 1 : 0;
            renderer_set_config(&cbs);
        }
        /* pages at columns 768 .. 960, row 0; 4, 8 or 15 bpp */
        uint32_t tmode = next() % 3, tpage = (12 + next() % 4) | (next() % 4) << 5 | tmode << 7;
        /* CLUT at columns 768 .. 1008 of rows 256 .. 290 */
        uint32_t clut = (256 + next() % 35) << 6 | (48 + next() % 16);
        /* texture window: masks and offsets in 8-texel steps, or none */
        uint32_t window = next() % 2 ? next() & 0xfffff : 0;
        /* texel columns around the end of the row in half of the cases */
        int edge = (1024 - (int)(tpage & 15) * 64) << (2 - tmode), near = next() % 2;
        uint32_t kind = next() % 5, n = 0;
        /* mask bit set and check */
        uint32_t list[24] = {0xe1000000 | tpage, 0xe2000000 | window, 0xe3000000 | 300 << 10,
            0xe4000000 | 511 << 10 | 1023, 0xe5000000, 0xe6000000 | next() % 4};
        uint32_t color = next() & 0xffffff, raw = next() % 2, semi = next() % 2 << 1;

        n = 6;
        if (kind == 0) {
            list[n++] = (0x64 | semi | raw) << 24 | color;
            list[n++] = xy();
            list[n++] = clut << 16 | texel(near, edge);
            list[n++] = (1 + next() % 64) << 16 | (1 + next() % (near ? 16 : 256));
        } else if (kind == 1) {
            list[n++] = ((next() % 2 ? 0x74 : 0x7c) | semi | raw) << 24 | color;
            list[n++] = xy();
            list[n++] = clut << 16 | texel(near, edge);
        } else if (kind == 2 || kind == 3) {
            int quad = kind == 3;
            list[n++] = ((quad ? 0x2c : 0x24) | semi | raw) << 24 | color;
            for (int v = 0; v < 3 + quad; v++) {
                list[n++] = xy();
                list[n++] = (v == 0 ? clut : v == 1 ? tpage : 0) << 16 | texel(near, edge);
            }
        } else {
            int quad = next() % 2;
            list[n++] = ((quad ? 0x3c : 0x34) | semi) << 24 | color;
            for (int v = 0; v < 3 + quad; v++) {
                if (v)
                    list[n++] = next() & 0xffffff;
                list[n++] = xy();
                list[n++] = (v == 0 ? clut : v == 1 ? tpage : 0) << 16 | texel(near, edge);
            }
        }
        run(list, n);
    }
    /* a sprite over its own texels in a page at column 960 that stay in
       their row: it reads the pixels it has drawn */
    uint32_t feedback[] = {0xe1000000 | 15 | 2 << 7, 0xe2000000, 0xe3000000,
        0xe4000000 | 511 << 10 | 1023, 0xe5000000, 0x65808080, 0 << 16 | 961, 0, 1 << 16 | 4};
    run(feedback, sizeof(feedback) / sizeof(feedback[0]));
    /* a 16-bit page at column 960 of row 256, read past column 1023 by a
       sprite that draws over those texels */
    uint32_t own[] = {0xe1000000 | 15 | 1 << 4 | 2 << 7, 0xe2000000, 0xe3000000,
        0xe4000000 | 511 << 10 | 1023, 0xe5000000, 0x65808080, 260 << 16 | 1016, 60,
        16 << 16 | 16};
    run(own, sizeof(own) / sizeof(own[0]));
    /* an 8-bit sprite over its CLUT entries 16 .. 19, past column 1023 of
       row 10: texels 15 .. 18 at column 0 of row 0 */
    *VRAM_MEM_XY(gpu.vram, 0, 0) = 16 << 8 | 15;
    *VRAM_MEM_XY(gpu.vram, 1, 0) = 18 << 8 | 17;
    uint32_t clut_own[] = {0xe1000000 | 1 << 7, 0xe2000000, 0xe3000000,
        0xe4000000 | 511 << 10 | 1023, 0xe5000000, 0x65808080, 11 << 16,
        (10 << 6 | 63) << 16, 1 << 16 | 4};
    run(clut_own, sizeof(clut_own) / sizeof(clut_own[0]));
    for (int y = 0; y < 512; y++)
        h = hash(h, VRAM_MEM_XY(gpu.vram, 0, y), 1024);
    printf("unai_edge %08x\n", h);
    return 0;
}
