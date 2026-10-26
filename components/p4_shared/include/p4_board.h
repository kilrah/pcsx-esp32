/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Functions each board provides to the shared code. */

#ifndef P4_BOARD_H
#define P4_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* True once the SD card is mounted. Commands that use the card wait for it. */
bool p4_sd_ready(void);

/* Bytes of a game folder name in p4_game_folders() */
#define P4_GAME_NAME 128

/* Without a folder, logs the saved game folder and the folders in
   /sdcard/roms. With one, saves it in /sdcard/game.txt for the next boot
   ("keep FOLDER": every boot) and restarts; "-" removes the file, which
   returns to CONFIG_PCSX_P4_GAME_DIR. */
void p4_game(const char *folder);
/* The folders of /sdcard/roms that hold a CUE file, in name order; returns
   how many, at most max. Longer names are left out. */
int p4_game_folders(char (*names)[P4_GAME_NAME], int max);
/* The CUE file of this boot, or "" */
const char *p4_game_path(void);
/* The size of this game's state file in a slot, or -1 without one */
long p4_state_size(unsigned slot);

/* Moves the DAC volume by steps of 3 dB, between -60 and 0 dB; 0 steps
   reads it. False without a speaker. The volume is saved 2 s after the
   last change. */
bool p4_audio_volume(int steps, int *db);
/* Mute: on 1 mutes the DAC, 0 unmutes, -1 only reads; state is the result.
   Sound, pacing and the volume go on. False without a speaker. Saved 2 s
   after the last change. */
bool p4_audio_mute(int on, bool *state);
/* Whether the speaker is on, and the stretch name. False without a speaker. */
bool p4_audio_state(bool *on, const char **stretch);

/* Menu mode: frames from the game are dropped, also converted ones that
   wait, so the GPU thread gets its buffers back. Menu pictures are RGB565
   at the UI size (p4_ui_width x p4_ui_height), scaled to the panel by the
   UI scale. Open copies the screen as sent into saved at the UI size;
   close shows saved again and ends the mode. */
esp_err_t p4_lcd_menu_open(uint16_t *saved);
esp_err_t p4_lcd_menu_present(const uint16_t *picture);
void p4_lcd_menu_close(const uint16_t *saved);

/* The 480-line modes the board shows, as bits 1 << enum pcsx_interlace */
unsigned p4_board_interlace_modes(void);

/* Prints console data unfiltered, without splitting log lines. */
int p4_console_printf(const char *format, ...)
        __attribute__((format(printf, 1, 2)));
/* Prints "TAG <base64>" lines with up to 57 input bytes each. */
void p4_console_base64(const char *tag, const uint8_t *data, size_t size);

#endif
