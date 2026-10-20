/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* gpulib's do_vram_line() on lines from columns 0 .. 2047, also past 1023.
   Prints a hash of the logical VRAM (1024 columns of 1024 rows, as gpulib
   allocates twice the 512 rows) and of the read lines. Builds with
   PCSX_VRAM_STRIDE 1024 and 1056 must print the same hash; the pad columns
   of the padded build stay unchanged. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "cpy_mask.inc"

/* C model of the PIE copy (vram_copy48_test.c) */
void vram_copy48_esp_pie(void *dst, const void *src)
{
    memmove((void *)((uintptr_t)dst & ~(uintptr_t)15),
            (const void *)((uintptr_t)src & ~(uintptr_t)15), 48);
}

#define ROWS 1024
#define PAD_VALUE 0x5aa5
#define LINES 20000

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

int main(void)
{
    uint16_t *vram = aligned_alloc(64, VRAM_STRIDE * ROWS * 2);
    static uint16_t mem[1024 + 8] __attribute__((aligned(16)));
    uint32_t h = 2166136261u;

    if (!vram)
        return 1;
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < VRAM_STRIDE; x++)
            *VRAM_MEM_XY(vram, x, y) = x < 1024 ? next() : PAD_VALUE;
    for (int i = 0; i < LINES; i++)
    {
        /* columns near the right edge in half of the lines */
        int x = i & 1 ? 1024 - 32 + next() % 64 : next() % 2048, y = next() % 512;
        int l = i % 3 ? next() % 1025 : 24, is_read = next() % 4 == 0;
        uint32_t r6 = next() % 4 ? 0 : next() % 4;
        int m = next() % 2 * 8;

        for (int k = 0; k < l; k++)
            mem[m + k] = next();
        do_vram_line(vram, x, y, mem + m, l, is_read, r6);
        if (is_read)
            h = hash(h, mem + m, l);
    }
    for (int y = 0; y < ROWS; y++)
    {
        h = hash(h, VRAM_MEM_XY(vram, 0, y), 1024);
        for (int x = 1024; x < VRAM_STRIDE; x++)
            if (*VRAM_MEM_XY(vram, x, y) != PAD_VALUE)
            {
                printf("FAIL pad changed at x %d y %d\n", x, y);
                return 1;
            }
    }
    printf("vram_line %08x\n", h);
    return 0;
}
