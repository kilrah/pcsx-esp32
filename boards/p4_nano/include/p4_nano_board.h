/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_BOARD_H
#define P4_NANO_BOARD_H

#include <stdbool.h>

/* Bytes of a game folder name in p4_nano_game_folders() */
#define P4_NANO_GAME_NAME 128

/* Without a folder, logs the saved game folder and the folders in
   /sdcard/roms. With one, saves it in /sdcard/game.txt for the next boot
   ("keep FOLDER": every boot) and restarts; "-" removes the file, which
   returns to CONFIG_PCSX_P4_GAME_DIR. */
void p4_nano_game(const char *folder);
/* The folders of /sdcard/roms that hold a CUE file, in name order; returns
   how many, at most max. Longer names are left out. */
int p4_nano_game_folders(char (*names)[P4_NANO_GAME_NAME], int max);
/* The CUE file of this boot, or "" */
const char *p4_nano_game_path(void);
/* The size of this game's state file in a slot, or -1 without one */
long p4_nano_state_size(unsigned slot);
/* Logs the build version, ELF SHA256 prefix and app partition, and the game
   of this boot with the source of its folder. */
void p4_nano_info(void);
/* True once the SD card is mounted. Commands that use the card wait for it. */
bool p4_nano_sd_ready(void);
/* "sd": logs the card state. "sd retry": asks the waiting main task to mount
   the card again. */
void p4_nano_sd_command(const char *args);

#endif
