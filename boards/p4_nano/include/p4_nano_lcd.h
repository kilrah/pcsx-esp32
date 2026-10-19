/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_LCD_H
#define P4_NANO_LCD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t p4_nano_lcd_init(void);
/* Gives the core an RGB565 buffer that the PPA is not reading. */
bool p4_nano_lcd_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
/* Scales an RGB565 frame to the panel and queues it for sending. */
esp_err_t p4_nano_lcd_present(const void *pixels, unsigned width, unsigned height,
        size_t pitch);

/* Converted frames from CPU1: acquire returns a source buffer index, or -1
   without output. A frame waiting for the PPA can be dropped for a new one. */
int p4_nano_lcd_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch);
/* Queues an acquired buffer for scaling; frame is the request frame. */
void p4_nano_lcd_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame);
/* The task that sends panel buffers. */
void *p4_nano_lcd_task(void);

/* Menu mode: frames from the game are dropped, also converted ones that
   wait, so the GPU thread gets its buffers back. Menu pictures (320 x 240
   RGB565) go to the panel between the status bars. Open copies the screen
   as sent into saved; close shows saved again and ends the mode. */
esp_err_t p4_nano_lcd_menu_open(uint16_t *saved);
esp_err_t p4_nano_lcd_menu_present(const uint16_t *picture);
void p4_nano_lcd_menu_close(const uint16_t *saved);

/* Captures a completed panel frame and prints it as base64 RGB565; with
   deflate, as a raw deflate stream when that is smaller. */
esp_err_t p4_nano_lcd_screenshot(bool deflate);
/* Captures like a screenshot and logs the CRC32 of the RGB565 picture and of
   the rows between the status bars as 8-bit RGB. */
esp_err_t p4_nano_lcd_screen_crc(void);

#endif
