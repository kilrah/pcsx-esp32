/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* gpulib's do_vram_line() with the 48-byte hook against the plain line copy.
   The PIE copy is modelled in C with its address rule: the low four bits of
   both pointers are ignored. cpy_mask() is gpulib's (cpy_mask.inc). */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "cpy_mask.inc"

static unsigned fast;

void vram_copy48_esp_pie(void *dst, const void *src)
{
    uint8_t *d = (uint8_t *)((uintptr_t)dst & ~(uintptr_t)15);
    const uint8_t *s = (const uint8_t *)((uintptr_t)src & ~(uintptr_t)15);

    fast++;
    memmove(d, s, 48);
}

/* do_vram_line() before the hook */
static void reference(uint16_t *vram_, int x, int y, uint16_t *mem, int l, int is_read,
        uint32_t r6)
{
    uint16_t *vram = VRAM_MEM_XY(vram_, x, y);

    if (is_read)
        memcpy(mem, vram, l * 2);
    else if (r6)
        cpy_mask(vram, mem, l, r6);
    else
        memcpy(vram, mem, l * 2);
}

#define ROWS 4
#define VRAM_WORDS (ROWS * 1024)
#define MEM_WORDS 256
/* Guard words around the used areas */
#define GUARD 64

static uint32_t seed = 1;

static uint16_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

int main(void)
{
    static const int sizes[] = {0, 1, 8, 16, 23, 24, 25, 32, 48};
    uint16_t *vram[2], *mem[2];
    unsigned cases = 0, want = 0;

    for (int k = 0; k < 2; k++)
    {
        vram[k] = aligned_alloc(16, (VRAM_WORDS + 2 * GUARD) * 2);
        mem[k] = aligned_alloc(16, (MEM_WORDS + 2 * GUARD) * 2);
        if (!vram[k] || !mem[k])
            return 1;
    }
    /* Every even byte offset 0..14 of both pointers (x and the mem start),
       at three columns and rows */
    for (int b = 0; b < 3; b++)
    for (int x = 0; x < 8; x++)
        for (int m = 0; m < 8; m++)
            for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++)
                for (int is_read = 0; is_read < 2; is_read++)
                    for (uint32_t r6 = 0; r6 < 4; r6++)
                    {
                        int l = sizes[z], y = b, col = x + 8 * (1 + 40 * b);

                        for (int i = 0; i < VRAM_WORDS + 2 * GUARD; i++)
                            vram[0][i] = vram[1][i] = next();
                        for (int i = 0; i < MEM_WORDS + 2 * GUARD; i++)
                            mem[0][i] = mem[1][i] = next();
                        unsigned before = fast;
                        do_vram_line(vram[0] + GUARD, col, y, mem[0] + GUARD + m, l,
                                is_read, r6);
                        reference(vram[1] + GUARD, col, y, mem[1] + GUARD + m, l,
                                is_read, r6);
                        int expect = !is_read && !r6 && l == 24 && !(x & 7) && !(m & 7);
                        want += expect;
                        if (fast - before != (unsigned)expect)
                        {
                            printf("FAIL x %d m %d l %d read %d r6 %u: fast %u, expected %d\n",
                                    x, m, l, is_read, r6, fast - before, expect);
                            return 1;
                        }
                        if (memcmp(vram[0], vram[1], (VRAM_WORDS + 2 * GUARD) * 2)
                                || memcmp(mem[0], mem[1], (MEM_WORDS + 2 * GUARD) * 2))
                        {
                            printf("FAIL x %d m %d l %d read %d r6 %u: data differs\n",
                                    x, m, l, is_read, r6);
                            return 1;
                        }
                        cases++;
                    }
    printf("vram_copy48 ok: %u cases, %u fast\n", cases, fast);
    return !(fast == want && want == 3);
}
