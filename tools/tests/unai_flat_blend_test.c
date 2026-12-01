/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* White flat blended triangles (0x22) over white, starting at an odd x,
   in the four blending modes, with and without the mask bit set. Prints
   the first pixels and a hash of VRAM; builds with and without
   PCSX_UNAI_FAST_POLYS must print the same, with and without
   GPU_UNAI_USE_ACCURATE_BLENDING. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "gpu.h"
#include "plugin_lib.h"

struct psx_gpu gpu;
const unsigned char cmd_lengths[256] = {
    [0x22] = 3,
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
    gpu.vram = mem;
    renderer_init();
    cbs.gpu_unai.blending = 1;
    renderer_set_config(&cbs);
    for (unsigned mode = 0; mode < 4; mode++)
        for (unsigned mask = 0; mask <= 1; mask++) {
            for (int i = 0; i < ROW * 512; i++)
                mem[i] = 0xffff;
            uint32_t ex[8] = {0};
            int sum = 0, last = 0, cmd = 0;
            uint32_t list[] = {
                0xe1000000 | mode << 5, 0xe3000000, 0xe407ffff, 0xe5000000, 0xe6000000 | mask,
                0x22ffffff, xy(31, 15), xy(259, 15), xy(31, 128),
            };
            renderer_do_cmd_list(list, sizeof(list) / sizeof(*list), ex, &sum, &last, &cmd);
            uint32_t hash = 2166136261u;
            for (int i = 0; i < 512 * ROW; i++)
                hash = (hash ^ mem[i]) * 16777619u;
            printf("mode=%u mask=%u hash=%08x first=%04x second=%04x third=%04x\n", mode, mask,
                (unsigned)hash, mem[16 * ROW + 31], mem[16 * ROW + 32], mem[16 * ROW + 33]);
        }
    return 0;
}
