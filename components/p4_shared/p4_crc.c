/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_crc.h"

#include "esp_rom_crc.h"

uint32_t p4_rgb_crc(const uint16_t *pixels, unsigned width, unsigned y0, unsigned y1)
{
    uint8_t part[320 * 3];
    uint32_t crc = 0;

    /* Rows go through in parts of up to 320 pixels; the CRC runs on. */
    for (unsigned y = y0; y < y1; y++)
        for (unsigned x0 = 0; x0 < width; x0 += 320)
        {
            const uint16_t *p = pixels + y * width + x0;
            unsigned n = width - x0 < 320 ? width - x0 : 320;
            for (unsigned x = 0; x < n; x++)
            {
                unsigned r = p[x] >> 11, g = p[x] >> 5 & 63, b = p[x] & 31;
                part[3 * x] = r << 3 | r >> 2;
                part[3 * x + 1] = g << 2 | g >> 4;
                part[3 * x + 2] = b << 3 | b >> 2;
            }
            crc = esp_rom_crc32_le(crc, part, 3 * n);
        }
    return crc;
}
