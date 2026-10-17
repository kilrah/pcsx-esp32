/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_crc.h"

#include "esp_rom_crc.h"

uint32_t p4_nano_rgb_crc(const uint16_t *pixels, unsigned width, unsigned y0, unsigned y1)
{
    uint8_t row[320 * 3];
    uint32_t crc = 0;

    for (unsigned y = y0; y < y1; y++)
    {
        const uint16_t *p = pixels + y * width;
        for (unsigned x = 0; x < width; x++)
        {
            unsigned r = p[x] >> 11, g = p[x] >> 5 & 63, b = p[x] & 31;
            row[3 * x] = r << 3 | r >> 2;
            row[3 * x + 1] = g << 2 | g >> 4;
            row[3 * x + 2] = b << 3 | b >> 2;
        }
        crc = esp_rom_crc32_le(crc, row, 3 * width);
    }
    return crc;
}
