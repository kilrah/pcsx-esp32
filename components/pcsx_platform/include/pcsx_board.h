/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_BOARD_H
#define PCSX_BOARD_H

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

esp_err_t pcsx_board_init(void);
esp_err_t pcsx_board_connect(char *game_path, size_t capacity);
/* Supplies the RGB565 buffer the core renders the next frame into. False
   leaves the core on its own buffer. */
bool pcsx_board_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
esp_err_t pcsx_board_video(const void *pixels, unsigned width, unsigned height, size_t pitch);
int pcsx_board_input(void);
esp_err_t pcsx_board_profile(const char *json, size_t size);

#endif
