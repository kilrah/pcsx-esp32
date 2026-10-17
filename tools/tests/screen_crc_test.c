/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* screen_crc_test FILE: prints p4_nano_rgb_crc() of a 320x240 RGB565 picture
   for the game rows and for all rows. */

#include <stdio.h>

#include "p4_nano_crc.h"

int main(int argc, char **argv)
{
    static uint16_t pixels[320 * 240];
    FILE *file = argc == 2 ? fopen(argv[1], "rb") : NULL;

    if (!file || fread(pixels, 2, 320 * 240, file) != 320 * 240)
        return 2;
    fclose(file);
    printf("%08x %08x\n", (unsigned)p4_nano_rgb_crc(pixels, 320, 15, 225),
            (unsigned)p4_nano_rgb_crc(pixels, 320, 0, 240));
    return 0;
}
