/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_LCD_H
#define P4_NANO_LCD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "p4_board.h"

esp_err_t p4_nano_lcd_init(void);
/* Gives the core an RGB565 buffer that the PPA is not reading. */
bool p4_nano_lcd_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
struct pcsx_panel;

/* The panel as pcsx_board_panel_info gives it. */
void p4_nano_lcd_panel(struct pcsx_panel *panel);
/* Scales an RGB565 frame to the panel and queues it for sending. */
esp_err_t p4_nano_lcd_present(const void *pixels, unsigned width, unsigned height,
        size_t pitch);

/* Converted frames from CPU1: acquire returns a source buffer index, or -1
   without output. A frame waiting for the PPA can be dropped for a new one. */
int p4_nano_lcd_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch);
/* Queues an acquired buffer for scaling; frame is the request frame, field
   as in pcsx_board_frame_submit(). */
void p4_nano_lcd_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field);
/* The task that sends panel buffers. */
void *p4_nano_lcd_task(void);

/* Captures a completed panel frame and prints it as base64 RGB565; with
   deflate, as a raw deflate stream when that is smaller. */
esp_err_t p4_nano_lcd_screenshot(bool deflate);
/* Captures like a screenshot and logs the CRC32 of the RGB565 picture and of
   the rows between the status bars as 8-bit RGB. */
esp_err_t p4_nano_lcd_screen_crc(void);

#endif
