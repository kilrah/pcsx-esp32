/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Flat-lit 8 bpp quads (0x2c) through the port rows: one whose middle rows
   overwrite its CLUT row (later pixels read the new color as the core
   loop does), then small and large ones with new lights. Prints a hash of
   VRAM and pixels below the CLUT row; builds with and without
   PCSX_UNAI_FAST_POLYS must print the same. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu.h"
#include "plugin_lib.h"

struct psx_gpu gpu;
const unsigned char cmd_lengths[256] = {
    [0x2c] = 8, [0x2d] = 8, [0x2e] = 8, [0x2f] = 8,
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

#ifdef PCSX_VRAM_STRIDE
#define ROW PCSX_VRAM_STRIDE
#else
#define ROW 1024
#endif

static uint32_t xy(int x, int y)
{
    return (uint32_t)(y & 0xffff) << 16 | (uint32_t)(x & 0xffff);
}


int main(void)
{
    static uint16_t mem[1024 * 1024] __attribute__((aligned(64)));
    struct rearmed_cbs cbs = {0};
    uint32_t hash = 2166136261u;
    gpu.vram = mem;
    renderer_init();
    cbs.dithering = 2;
    cbs.gpu_unai.lighting = 1;
    renderer_set_config(&cbs);
    for (unsigned big = 0; big <= 1; big++) {
        for (int i = 0; i < ROW * 512; i++)
            mem[i] = (i & 1) ? 0x7fff : 0x0421;
        mem[0] = 0x1111;
        mem[1] = 0x2200;
        mem[120 * ROW + 112 + 0x11] = 0xffff;
        mem[120 * ROW + 112 + 0x22] = 0x801f;
        uint32_t ex[8] = {0};
        int sum = 0, last = 0, cmd = 0;
        int s = big ? 60 : 4;
        uint32_t list[] = {
            0xe1000280, 0xe2000000, 0xe3000000, 0xe407ffff, 0xe5000000,
            0x2c404040,
            xy(100, 10), (120u << 6 | 7) << 16,
            xy(212, 62), (0x80u << 16) | 3,
            xy(100, 200), 0,
            xy(240, 240), 3,
            0x2c9070c0,
            xy(300, 300), (120u << 6 | 7) << 16,
            xy(300 + s, 300), (0x80u << 16) | 2,
            xy(300, 300 + s), 0x0200,
            xy(300 + s, 300 + s), 0x0202,
            0x2cffffff,
            xy(400, 300), (120u << 6 | 7) << 16,
            xy(400 + s, 302), (0x80u << 16) | 3,
            xy(401, 300 + s), 0x0100,
            xy(400 + s, 300 + s), 0x0103,
        };
        renderer_do_cmd_list(list, sizeof(list) / sizeof(*list), ex, &sum, &last, &cmd);
        hash = 2166136261u;
        for (int i = 0; i < 512 * ROW; i++)
            hash = (hash ^ mem[i]) * 16777619u;
        printf("big=%u hash=%08x CLUT=%04x lower=%04x\n", big, (unsigned)hash,
            mem[120 * ROW + 112 + 0x11], mem[220 * ROW + 205]);
    }
    return 0;
}
