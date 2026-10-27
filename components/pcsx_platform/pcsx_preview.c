/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_preview.h"
#include "pcsx_png.h"

#include <string.h>

/* Whether crop row k is shown: VRAM row y0 + k */
static bool row_shown(const struct pcsx_preview_frame *f, int y0, int k)
{
    int parity = (y0 + k) & 1;

    if (f->ilace && f->ilace_mode == PCSX_INTERLACE_DISCARD)
        return !parity;
    if (f->ilace && f->ilace_mode == PCSX_INTERLACE_BOB)
        return parity == (f->field & 1);
    if (!f->ilace && f->downscale && f->h > 256)
        return !parity;
    return true;
}

int pcsx_preview_offset(int x, int y, int skip, bool bgr24, int row_bytes)
{
    return (y & 511) * row_bytes + ((x * 2 + skip * (bgr24 ? 3 : 2)) & 2047);
}

void pcsx_preview(const struct pcsx_preview_frame *f, const uint8_t *vram, int row_bytes,
        uint8_t *rgb)
{
    const int width = f->out_w, height = f->out_h;
    const int y0 = f->vram_offset / row_bytes, x_bytes = f->vram_offset % row_bytes;

    memset(rgb, 0, PCSX_PNG_RGB_BYTES);
    if (f->blank || !vram || width <= 0 || height <= 0)
        return;
    for (int oy = 0; oy < PCSX_PNG_HEIGHT; oy++)
    {
        int top = oy * height / PCSX_PNG_HEIGHT, bottom = (oy + 1) * height / PCSX_PNG_HEIGHT;

        if (bottom == top)
            bottom = top + 1;
        for (int ox = 0; ox < PCSX_PNG_WIDTH; ox++)
        {
            int left = ox * width / PCSX_PNG_WIDTH, right = (ox + 1) * width / PCSX_PNG_WIDTH;
            uint32_t sum[3] = {0}, count = 0;

            if (right == left)
                right = left + 1;
            for (int r = top; r < bottom; r++)
            {
                int k = r - f->y;
                bool inside = k >= 0 && k < f->h;

                if (inside && !row_shown(f, y0, k))
                    continue;
                count += right - left;
                if (!inside)
                    continue;
                const uint8_t *line = vram + ((y0 + k) & 511) * row_bytes;
                for (int c = left; c < right; c++)
                {
                    int j = c - f->x;
                    if (j < 0 || j >= f->w)
                        continue;
                    if (f->bgr24)
                    {
                        int at = x_bytes + j * 3;
                        sum[0] += line[at & 2047];
                        sum[1] += line[(at + 1) & 2047];
                        sum[2] += line[(at + 2) & 2047];
                        continue;
                    }
                    int at = (x_bytes + j * 2) & 2047;
                    unsigned p = line[at] | line[at + 1] << 8;
                    for (int i = 0; i < 3; i++)
                    {
                        unsigned v = p >> (5 * i) & 31;
                        sum[i] += v << 3 | v >> 2;
                    }
                }
            }
            uint8_t *out = rgb + (oy * PCSX_PNG_WIDTH + ox) * 3;
            for (int i = 0; count && i < 3; i++)
                out[i] = (sum[i] + count / 2) / count;
        }
    }
}
