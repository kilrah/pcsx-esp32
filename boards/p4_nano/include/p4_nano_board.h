/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_BOARD_H
#define P4_NANO_BOARD_H

#include "p4_board.h"

/* Logs the build version, ELF SHA256 prefix and app partition, and the game
   of this boot with the source of its folder. */
void p4_nano_info(void);
/* "sd": logs the card state. "sd retry": asks the waiting main task to mount
   the card again. */
void p4_nano_sd_command(const char *args);

#endif
