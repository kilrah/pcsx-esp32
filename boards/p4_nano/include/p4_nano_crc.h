/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_CRC_H
#define P4_NANO_CRC_H

#include <stdint.h>

/* CRC32 of rows [y0, y1) of a little-endian RGB565 picture as 8-bit RGB,
   the row data that tools/p4-screenshot.py writes to PNG files. width is
   at most 320. */
uint32_t p4_nano_rgb_crc(const uint16_t *pixels, unsigned width, unsigned y0, unsigned y1);

#endif
