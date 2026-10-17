/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_BOARD_H
#define PCSX_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t pcsx_board_init(void);
esp_err_t pcsx_board_connect(char *game_path, size_t capacity);
/* Slot zero path, or ESP_ERR_NOT_SUPPORTED without writable state storage. */
esp_err_t pcsx_board_state_path(const char *game_path, char *path, size_t capacity);
/* Supplies the RGB565 buffer the core renders the next frame into. False
   leaves the core on its own buffer. */
bool pcsx_board_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch);
esp_err_t pcsx_board_video(const void *pixels, unsigned width, unsigned height, size_t pitch);
/* Output of RGB565 frames converted on the GPU thread. Acquire returns a
   buffer index, or -1 without this output; submit queues the buffer. frame
   is the frame count when the frame was requested. */
bool pcsx_board_frame_output(void);
int pcsx_board_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch);
void pcsx_board_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame);
/* Board task on the core of the GPU thread, or NULL; for run time stats. */
void *pcsx_board_frame_task(void);
int pcsx_board_input(void);
esp_err_t pcsx_board_profile(const char *json, size_t size);
/* Waits until earlier console output is sent. */
void pcsx_board_drain_output(void);
/* Writes color to columns x .. x + w - 1 of the rows y .. y + h - 1 that are
   multiples of step (1 or 2) in the 1024 x 512 vram, with other hardware.
   False leaves the fill to the CPU. */
bool pcsx_board_vram_fill(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step);
/* PS1 RAM and VRAM of the loaded game, for hardware prefetch. */
void pcsx_board_prefetch(const void *ram, size_t ram_size, const void *vram, size_t vram_size);

#endif
