/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The renderer's fill hook (PCSX_UNAI_FAST_FILL) against its CPU loops, with
   VRAM rows VRAM_STRIDE halfwords apart. Tiles and clears at random places
   give the same VRAM with and without the hook, and every hook call stays in
   the 1024 x 512 VRAM. The hook writes as the board's PPA fill. The same with
   the bob field filter of both phases (step 2 keeps the even rows; odd fields
   address the next row by column), and tiles at the VRAM edges. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "unai_fill.h"

struct psx_gpu gpu;
const unsigned char cmd_lengths[256] = {[0x02] = 2, [0x60] = 2};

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

bool (*unai_fill)(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step);

#define VRAM_WORDS (VRAM_STRIDE * 512)
#define CASES 400

static unsigned calls, next_calls, failed;

static bool fill(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step)
{
    /* With step 2, column x + VRAM_STRIDE of row y is column x of row y + 1 */
    int next = step == 2 && x >= VRAM_STRIDE;

    calls++;
    next_calls += next;
    x -= next * VRAM_STRIDE;
    if (vram != gpu.vram || step < 1 || step > 2 || x < 0 || w <= 0 || x + w > 1024 ||
            y + next < 0 || h <= 0 || y + h + next > 512)
    {
        printf("FAIL fill x %d y %d w %d h %d step %d\n", x, y, w, h, step);
        failed++;
        return false;
    }
    for (int r = 0; r < h; r++)
        if ((y + r) % step == 0)
            for (int i = 0; i < w; i++)
                *VRAM_MEM_XY(vram, x + i, y + r + next) = color;
    return true;
}

static uint32_t seed = 1;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

static int field = -1;     /* -1 progressive, else the bob phase */

static void draw(uint16_t *vram, bool hook, const uint32_t *cmd)
{
    uint32_t list[6] = {0xe3000000, 0xe4000000 | 511 << 10 | 1023, 0xe5000000,
            cmd[0], cmd[1], cmd[2]};
    uint32_t ex_regs[8] = {0};
    int sum = 0, last = 0, last_cmd = 0;

    gpu.vram = vram;
    renderer_init();
    unai_fill = hook ? fill : NULL;
    if (field >= 0) {
        struct psx_gpu_screen screen;
        memset(&screen, 0, sizeof(screen));
        screen.src_y = field ^ 1;       /* d 0: phase = src_y ^ 1 */
        renderer_notify_screen_change(&screen);
        renderer_set_field(GPU_ILACE_BOB, 1, 0, 1);
    }
    renderer_do_cmd_list(list, 6, ex_regs, &sum, &last, &last_cmd);
}

/* Tiles at the VRAM edges, single rows of each parity and clipped tiles. Tile
   sizes are 10 and 9 bits: 1023 x 511 is the largest. */
static const uint16_t edges[][4] = {
    {0, 0, 1023, 511}, {1, 1, 1023, 511}, {1008, 0, 16, 511}, {0, 511, 64, 1}, {0, 510, 64, 2}, {5, 1, 7, 1},
    {5, 0, 7, 1}, {100, 0, 200, 3}, {0, 500, 64, 40}, {1000, 10, 100, 10}, {1023, 3, 1, 9},
};

static int compare(uint16_t *vram[2], const uint32_t *cmd, const char *what, unsigned c)
{
    draw(vram[0], true, cmd);
    draw(vram[1], false, cmd);
    if (failed || memcmp(vram[0], vram[1], VRAM_WORDS * 2))
    {
        printf("FAIL %s case %u: cmd %08x %08x %08x field %d\n", what, c,
                (unsigned)cmd[0], (unsigned)cmd[1], (unsigned)cmd[2], field);
        return 1;
    }
    return 0;
}

int main(void)
{
    uint16_t *vram[2];

    for (int k = 0; k < 2; k++)
        if (!(vram[k] = malloc(VRAM_WORDS * 2)))
            return 1;
    for (int i = 0; i < VRAM_WORDS; i++)
        vram[0][i] = vram[1][i] = next();
    for (int c = 0; c < 3 * CASES; c++)
    {
        field = c / CASES - 1;
        uint32_t x = next() % 1024, y = next() % 512, w = next() % 1024 + 1,
                h = next() % 512 + 1, color = next() & 0xffffff;
        /* clears near the right edge, where the width is clamped */
        if (c % 4 == 3)
            x = 1024 - 16 * (next() % 4 + 1);
        uint32_t cmd[3] = {(c & 1 ? 0x02000000 : 0x60000000) | color, y << 16 | x, h << 16 | w};

        if (compare(vram, cmd, c & 1 ? "clear" : "tile", c))
            return 1;
    }
    unsigned edge_cases = 0;
    for (field = -1; field <= 1; field++)
        for (unsigned e = 0; e < sizeof(edges) / sizeof(edges[0]); e++, edge_cases++)
        {
            const uint16_t *t = edges[e];
            uint32_t cmd[3] = {0x60000000 | (next() & 0xffffff), (uint32_t)t[1] << 16 | t[0],
                    (uint32_t)t[3] << 16 | t[2]};

            if (compare(vram, cmd, "edge tile", e))
                return 1;
        }
    printf("unai_fill ok: %d cases, %u edge cases, %u calls, %u odd field calls\n", 3 * CASES,
            edge_cases, calls, next_calls);
    return calls < CASES || !next_calls;
}
