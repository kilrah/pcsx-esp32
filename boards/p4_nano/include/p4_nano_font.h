/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_FONT_H
#define P4_NANO_FONT_H

#include <stdint.h>

#define P4_NANO_FONT_WIDTH 7
#define P4_NANO_FONT_HEIGHT 13

/* Printable ASCII from ' ' to '~'; one byte per row, top first, with
   bit 0 the leftmost column. */
extern const uint8_t p4_nano_font[95][P4_NANO_FONT_HEIGHT];

/* The glyph of a character, or '?' for one outside printable ASCII. */
static inline const uint8_t *p4_nano_font_glyph(char c)
{
    return p4_nano_font[(c < ' ' || c > '~' ? '?' : c) - ' '];
}

#endif
