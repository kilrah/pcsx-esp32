/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_LCD_H
#define P4_NANO_LCD_H

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

esp_err_t p4_nano_lcd_init(void);
/* Gives the core an RGB565 buffer that the PPA is not reading. */
bool p4_nano_lcd_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
/* Scales an RGB565 frame to the panel and queues it for sending. */
esp_err_t p4_nano_lcd_present(const void *pixels, unsigned width, unsigned height,
        size_t pitch);

/* Captures a completed panel frame and prints it as base64 RGB565. */
esp_err_t p4_nano_lcd_screenshot(void);

#endif
