/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Random textured polygons through the renderer: flat lit (0x24 .. 0x2f)
   and Gouraud (0x34 .. 0x3f), all texture modes, dithered or not, random
   drawing areas and offsets, CLUTs in the drawn rows, texture windows,
   interlace masks 0, 1, 2, 3 and 7 forced. Prints a hash of the logical
   VRAM; builds with and without PCSX_UNAI_FAST_POLYS and with VRAM_STRIDE
   1024 and 1056 must print the same hash. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu.h"
#include "plugin_lib.h"

struct psx_gpu gpu;
const unsigned char cmd_lengths[256] = {
    [0x24] = 6, [0x25] = 6, [0x26] = 6, [0x27] = 6,
    [0x2c] = 8, [0x2d] = 8, [0x2e] = 8, [0x2f] = 8,
    [0x34] = 8, [0x35] = 8, [0x36] = 8, [0x37] = 8,
    [0x3c] = 11, [0x3d] = 11, [0x3e] = 11, [0x3f] = 11,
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

#define CASES 3000

#ifdef PCSX_VRAM_STRIDE
#define ROW PCSX_VRAM_STRIDE
#else
#define ROW 1024
#endif

static uint32_t seed = 1;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

static uint32_t xy(int x, int y)
{
    return (uint32_t)(y & 0xffff) << 16 | (uint32_t)(x & 0xffff);
}

int main(void)
{
    /* aligned as gpulib's VRAM: dithering picks the column from the address */
    static uint16_t mem[1024 * 1024] __attribute__((aligned(64)));
    struct rearmed_cbs cbs;
    uint32_t h = 2166136261u;

    gpu.vram = mem;
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < ROW; x++)
            mem[y * ROW + x] = x < 1024 ? (uint16_t)next() : 0x5aa5;
    renderer_init();
    /* the port rows take masks 0 and 1; the others stay in the core loop */
    static const int ilace[] = {0, 1, 2, 3, 7};
    for (int pass = 0; pass < 5; pass++) {
        memset(&cbs, 0, sizeof(cbs));
        cbs.dithering = 1;
        cbs.gpu_unai.lighting = 1;
        cbs.gpu_unai.blending = 1;
        cbs.gpu_unai.ilace_force = ilace[pass];
        renderer_set_config(&cbs);
        for (int n = 0; n < CASES; n++) {
            uint32_t list[24], ex[8] = {0};
            int len = 0, sum = 0, last = 0, cmd = 0;
            int x0 = (int)(next() % 1024), y0 = (int)(next() % 512);
            int x1 = x0 + (int)(next() % 1024), y1 = y0 + (int)(next() % 512);
            /* CLUT anywhere, often in the drawn area; mostly 4 bpp */
            uint32_t clut = (next() % 512) << 6 | (next() % 64);
            uint32_t tmode = next() & 3 ? 0 : next() % 3;
            uint32_t tpage = (next() % 16) | (next() & 1) << 4 |
                (next() >> 7 & 3) << 5 | tmode << 7;
            int gouraud = next() & 1, quad = next() & 1;
            /* raw texture, blending and the light 0x808080 now and then */
            uint32_t op = (gouraud ? 0x34 : 0x24) | (quad ? 8 : 0) |
                (next() % 8 ? 0 : 1) | (next() % 4 ? 0 : 2);
            int size = 4 + (int)(next() % 200);
            int bx = x0 - 20 + (int)(next() % 300), by = y0 - 20 + (int)(next() % 200);

            /* now and then the CLUT inside the polygon's rows and columns,
               half of the blended polygons */
            if (!(next() % 4) || ((op & 2) && (next() & 0x100)))
                clut = (uint32_t)((by + size / 3) & 511) << 6 | ((bx + size / 3) & 1023) >> 4;

            /* dither from a high bit: the low bits of next() follow the blending choice */
            list[len++] = 0xe1000000 | (next() >> 12 & 1) << 9 | tpage;
            list[len++] = 0xe2000000 | (next() & 3 ? 0 : next() & 0xfffff);
            list[len++] = 0xe3000000 | (y0 & 511) << 10 | (x0 & 1023);
            list[len++] = 0xe4000000 | (y1 > 511 ? 511 : y1) << 10 | (x1 > 1023 ? 1023 : x1);
            list[len++] = 0xe5000000 | ((next() % 64 - 32) & 0x7ff) |
                ((next() % 64 - 32) & 0x7ff) << 11;
            list[len++] = op << 24 | (next() & 3 ? next() & 0xffffff : 0x808080);
            for (int v = 0; v < (quad ? 4 : 3); v++) {
                int vx = bx + (int)(next() % size), vy = by + (int)(next() % size);
                uint32_t uv = next() & 0xffff;
                if (gouraud && v)
                    list[len++] = next() & 0xffffff;
                list[len++] = xy(vx, vy);
                list[len++] = (v == 0 ? clut << 16 : v == 1 ? tpage << 16 : 0) | uv;
            }
            renderer_do_cmd_list(list, len, ex, &sum, &last, &cmd);
        }
    }
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            h = (h ^ mem[y * ROW + x]) * 16777619u;
    printf("unai rows hash %08x\n", (unsigned)h);
    return 0;
}
