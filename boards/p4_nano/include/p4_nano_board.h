/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_BOARD_H
#define P4_NANO_BOARD_H

/* Without a folder, logs the saved game folder and the folders in
   /sdcard/roms. With one, saves it in /sdcard/game.txt for the next boot
   ("keep FOLDER": every boot) and restarts; "-" removes the file, which
   returns to CONFIG_PCSX_P4_GAME_DIR. */
void p4_nano_game(const char *folder);
/* Logs the build version, ELF SHA256 prefix and app partition, and the game
   of this boot with the source of its folder. */
void p4_nano_info(void);

#endif
