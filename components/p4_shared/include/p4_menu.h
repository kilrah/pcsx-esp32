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
const char *p4_menu_frame_rate_name(int rate);
bool p4_menu_set_frame_rate(const char *key);
bool p4_menu_set_frame_rate_threshold(unsigned threshold);

/* The main task at boot, before the console: reads Frame Rate, the
   stall choice, the state slot and auto choices and, with touch, the
   virtual pad choices from /sdcard/settings.txt (only from a mounted
   card). */
void p4_menu_init(void);
/* The frontend task between frames: saves a changed frame rate, stall,
   state slot, auto or virtual pad choice, outside measured ranges. */
void p4_menu_upkeep(void);
/* The same with the game held, before a restart, also writing again
   choices whose last write failed; false when a write failed. */
bool p4_menu_settings_save(void);

/* For the screens that the menu runs in its screen task: the keyboard, the
   Wi-Fi network list and File Transfer. The input is fed by
   p4_menu_input() and p4_menu_toggle() while a screen runs. */

#define P4_MENU_INPUT_HOME (1u << 16)

/* True while a screen runs; the console refuses a game change meanwhile. */
bool p4_menu_screen_active(void);

/* The held buttons (PCSX_SERIAL_*). After a home, P4_MENU_INPUT_HOME on
   every second read until the screen ends. */
uint32_t p4_menu_screen_input(void);
/* True once the console closes the menu: the screen ends with P4_UI_QUIT. */
bool p4_menu_screen_quit(void);
/* Starts a screen picture: the saved screen dimmed (black without one), and
   with the touch pad the board's background and an empty menu layer, as for
   the menu's own pages. */
void p4_menu_screen_backdrop(uint16_t *pixels, const uint16_t *frame);
/* Ends the picture begun by p4_menu_screen_backdrop() and shows it. */
void p4_menu_screen_draw(const uint16_t *pixels);

#endif
