/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "p4_deflate.h"
#include "p4_screen.h"

#include <stdio.h>
#include <stdlib.h>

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
