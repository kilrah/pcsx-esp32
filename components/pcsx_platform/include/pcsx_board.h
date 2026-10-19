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
/* Speaker output; without a speaker, false or 0 and sound is dropped.
   Write queues interleaved stereo frames from the frontend task and
   returns the frames taken. Balance is the queue level against its target
   (-1 empty, 0 on target, at most +1), averaged while playing; fill is the
   level now as a multiple of the target. Stretch is how much longer the
   sound plays now than its written length, 1 for none and without a
   speaker. Flush drops queued sound; play restarts muted once the target
   is queued again. */
bool pcsx_board_audio(void);
size_t pcsx_board_audio_write(const int16_t *stereo, size_t frames);
float pcsx_board_audio_balance(void);
float pcsx_board_audio_fill(void);
float pcsx_board_audio_stretch(void);
void pcsx_board_audio_flush(void);
/* Queued sound; queue shortages, I2S send queue overflows, stretched
   blocks and their time since boot; the longest stretched block since the
   last call; the stretch ratio now (1000 for none). */
struct pcsx_board_audio_stats
{
    unsigned queued_ms, underruns, overflows;
    unsigned stretch_blocks, stretch_us, stretch_max_us, ratio_milli;
};
bool pcsx_board_audio_stats(struct pcsx_board_audio_stats *stats);
/* The speaker task, or NULL; for run time stats. */
void *pcsx_board_audio_task(void);
/* Board upkeep between frames on the frontend task, such as saving
   changed settings. */
void pcsx_board_frame_end(void);
/* The frameskip chosen on the board: 0 off, PCSX_BOARD_FRAMESKIP_AUTO (skip
   while the speaker queue is below threshold percent of its target), or 1-9
   frames skipped after each drawn one. changes, if given, moves with each
   change. */
#define PCSX_BOARD_FRAMESKIP_AUTO (-1)
int pcsx_board_frameskip(unsigned *threshold, uint32_t *changes);

#endif
