/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_SCREEN_H
#define P4_SCREEN_H

#include <stdbool.h>
#include <stdint.h>

/* Prints a little-endian RGB565 picture between SCREENSHOT_BEGIN and
   SCREENSHOT_END as base64; with deflate, as a raw deflate stream when
   that is smaller. */
void p4_screen_send(const uint8_t *pixels, unsigned width, unsigned height, bool deflate);

#endif
