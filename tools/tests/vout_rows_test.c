/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The conversion of pcsx_vout.c on lines near and past the end of a VRAM row:
   15-bit and 24-bit, widths up to 640 with and without the 320-wide
   downscale, other hardware (rows that stay in their row) or the CPU. Prints
   a hash of the output; builds with rows of 1024 and 1056 halfwords must
   print the same hash. */

#define main vout_test_main
#include "vout_test.c"
#undef main

static uint8_t rows_vram[PCSX_VRAM_ROW * 2 * 1024];

static uint32_t hash(uint32_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

int main(void)
{
    static const int lines[] = {0, 10, 255, 511};
    static const int starts[] = {0, 1920, 1984, 2032, 2034, 2036, 2038, 2040, 2042, 2044, 2046};
    static const int widths[] = {4, 7, 256, 320, 368, 512, 640};
    const int row = PCSX_VRAM_ROW * 2;
    uint32_t h = 2166136261u;
    unsigned cases = 0;

    /* logical rows 0 .. 1023 as gpulib allocates them; pad bytes 0x5a */
    memset(rows_vram, 0x5a, sizeof(rows_vram));
    for (int y = 0; y < 1024; y++)
        for (int x = 0; x < 2048; x++)
            rows_vram[y * row + x] = (uint8_t)((y * 2048u + x) * 2654435761u >> 24);
    pl_rearmed_cbs.gpu_frame_count = &frame_count;
    pl_rearmed_cbs.pl_vout_set_mode = set_mode;
    pcsx_vout_init();
    /* other hardware for 15-bit rows that stay in their row, or the CPU */
    for (int hw = 0; hw < 2; hw++)
        for (int bgr24 = 0; bgr24 < 2; bgr24++)
            for (unsigned l = 0; l < sizeof(lines) / sizeof(lines[0]); l++)
                for (unsigned s = 0; s < sizeof(starts) / sizeof(starts[0]); s++)
                    for (unsigned k = 0; k < sizeof(widths) / sizeof(widths[0]); k++)
                        for (int out_w = 320; out_w <= 640; out_w += 320)
                            for (int rows = 1; rows <= 3; rows += 2)
                            {
                                hw_ok = hw;
                                memset(buffers[0], 0, sizeof(buffers[0]));
                                flip_frame(0, rows_vram, lines[l] * row + starts[s], bgr24, 0, 0,
                                        widths[k], rows, out_w, 240);
                                h = hash(h, (const uint8_t *)buffers[0], rows * submitted.pitch);
                                cases++;
                            }
    printf("vout rows %u cases %08x\n", cases, h);
    return 0;
}
