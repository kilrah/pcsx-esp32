/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* vout_flip() of the libretro frontend (vout_flip.inc, taken from libretro.c)
   on lines near and past the end of a VRAM row, 15-bit and 24-bit. Prints a
   hash of the output; builds with rows of 1024 and 1056 halfwords must print
   the same hash. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cspace.h"

typedef uint32_t u32;
typedef void (bgr_to_fb_func)(void *dst, const void *src, int dst_pixels);
enum { RETRO_PIXEL_FORMAT_RGB565, RETRO_PIXEL_FORMAT_XRGB8888 };
enum { PSE_PAD_TYPE_GUN = 1, PSE_PAD_TYPE_GUNCON };
struct CrosshairInfo { int pos_x, pos_y, thickness, size_x, size_y; };

#define min(a, b) ((b) < (a) ? (b) : (a))
#ifdef PCSX_VRAM_STRIDE
#define ROW (PCSX_VRAM_STRIDE * 2)
#else
#define ROW 2048
#endif

static struct { bgr_to_fb_func *cspace_blit; int flip_cnt; } pl_rearmed_cbs;
static void *vout_buf_ptr;
static int vout_width = 640, vout_height = 480, vout_pitch_b = 640 * 2;
static int vout_fb_dirty, psx_w = 1024, current_fmt, in_type[2], in_enable_crosshair[2];
static uint16_t out[640 * 480];
static uint8_t vram[ROW * 1024];

static void CrosshairDimensions(int port, struct CrosshairInfo *info) {}
static void addCrosshair(int port, int crosshair_color, unsigned short *buffer,
        int bufferStride, int pos_x, int pos_y, int thickness, int size_x, int size_y) {}

#include "vout_flip.inc"

static uint32_t hash(uint32_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

int main(void)
{
    static const int lines[] = {0, 10, 255, 511};
    static const int starts[] = {0, 1920, 1984, 2032, 2038, 2040, 2042, 2044, 2046};
    static const int widths[] = {4, 7, 256, 320, 368, 512, 640};
    uint32_t h = 2166136261u;
    unsigned cases = 0;

    /* logical rows 0 .. 1023 as gpulib allocates them; pad bytes 0x5a */
    memset(vram, 0x5a, sizeof(vram));
    for (int y = 0; y < 1024; y++)
        for (int x = 0; x < 2048; x++)
            vram[y * ROW + x] = (uint8_t)((y * 2048u + x) * 2654435761u >> 24);
    vout_buf_ptr = out;
    for (int bgr24 = 0; bgr24 < 2; bgr24++)
        for (unsigned l = 0; l < sizeof(lines) / sizeof(lines[0]); l++)
            for (unsigned s = 0; s < sizeof(starts) / sizeof(starts[0]); s++)
                for (unsigned k = 0; k < sizeof(widths) / sizeof(widths[0]); k++)
                    for (int rows = 1; rows <= 3; rows += 2)
                    {
                        pl_rearmed_cbs.cspace_blit = bgr24 ? bgr888_to_rgb565 : bgr555_to_rgb565;
                        memset(out, 0, sizeof(out));
                        vout_flip(vram, lines[l] * ROW + starts[s], bgr24, 0, 0, widths[k],
                                rows, 0);
                        h = hash(h, (const uint8_t *)out, rows * vout_pitch_b);
                        cases++;
                    }
    printf("vout_flip %u cases %08x\n", cases, h);
    return 0;
}
