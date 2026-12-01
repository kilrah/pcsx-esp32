/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "p4_deflate.h"
#include "p4_screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_rom_crc.h"

void p4_screen_send(const uint8_t *pixels, unsigned width, unsigned height, bool deflate)
{
    unsigned bytes = width * height * 2;
    /* Without memory for it the picture goes out as is. */
    uint8_t *packed = deflate ? heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM) : NULL;
    size_t z = packed ? p4_deflate(pixels, bytes, packed) : 0;
    char extra[24] = "";

    if (z)
        snprintf(extra, sizeof(extra), " deflate=%zu", z);
    p4_console_printf("SCREENSHOT_BEGIN %u %u RGB565LE %u %08lx%s\n",
            width, height, bytes, (unsigned long)esp_rom_crc32_le(0, pixels, bytes), extra);
    p4_console_base64("SS", z ? packed : pixels, z ? z : bytes);
    p4_console_printf("SCREENSHOT_END\n");
    free(packed);
}

bool p4_screen_send_rows(void (*row)(void *context, unsigned y, uint8_t *out), void *context,
        unsigned width, unsigned height)
{
    size_t bytes = (size_t)width * 2;
    uint8_t *buffer = malloc(bytes);
    uint32_t crc = 0;
    /* p4_console_base64 takes 57 bytes a line: lines run across rows */
    uint8_t line[57];
    size_t used = 0;

    if (!buffer)
        return false;
    for (unsigned y = 0; y < height; y++)
    {
        row(context, y, buffer);
        crc = esp_rom_crc32_le(crc, buffer, bytes);
    }
    p4_console_printf("SCREENSHOT_BEGIN %u %u RGB565LE %u %08lx\n",
            width, height, (unsigned)(bytes * height), (unsigned long)crc);
    for (unsigned y = 0; y < height; y++)
    {
        const uint8_t *p = buffer;

        row(context, y, buffer);
        for (size_t left = bytes; left;)
        {
            size_t n = sizeof(line) - used < left ? sizeof(line) - used : left;
            memcpy(line + used, p, n);
            used += n;
            p += n;
            left -= n;
            if (used == sizeof(line))
            {
                p4_console_base64("SS", line, used);
                used = 0;
            }
        }
    }
    if (used)
        p4_console_base64("SS", line, used);
    p4_console_printf("SCREENSHOT_END\n");
    free(buffer);
    return true;
}
