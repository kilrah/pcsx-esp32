/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_MENU_H
#define P4_MENU_H

#include <stdbool.h>
#include <stdint.h>

/* The console task calls these. */

/* HOME toggles the menu; closing restores the prior run state. Opening is
   refused during a measured range. buttons is the held set. */
bool p4_menu_toggle(uint16_t buttons);
/* The buttons of one input message. True if the menu took them: while it
   is open, and for Select and Start pressed together, which open it while
   the game runs. */
bool p4_menu_input(uint16_t buttons);
/* Closes without changing the run state. */
void p4_menu_close(void);
/* True while open; then p4_menu_tick() runs about every 20 ms. */
bool p4_menu_active(void);
/* With CONFIG_PCSX_P4_VIRTUAL_PAD, any task: true from opening until the
   touch pad was cancelled at close. */
bool p4_menu_touch_blocked(void);
/* Key repeat, scrolling names and save or load results */
void p4_menu_tick(void);
/* Logs "Menu open, page=NAME item=NAME slot=N" while open. */
void p4_menu_status(void);

/* The main task at boot, before the console: reads the frameskip, the
   stall choice and, with touch, the virtual pad choices from
   /sdcard/settings.txt (only from a mounted card). */
void p4_menu_init(void);
/* The frontend task between frames: saves a changed frameskip, stall or
   virtual pad choice, outside measured ranges. */
void p4_menu_upkeep(void);

#endif
