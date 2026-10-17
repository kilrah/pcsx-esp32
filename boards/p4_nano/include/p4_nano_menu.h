/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_MENU_H
#define P4_NANO_MENU_H

#include <stdbool.h>
#include <stdint.h>

/* Characters of the menu line in the bottom status bar. */
#define P4_NANO_MENU_CHARS 45

enum p4_nano_menu_style
{
    P4_NANO_MENU_LABEL,
    P4_NANO_MENU_ITEM,
    P4_NANO_MENU_SELECTED,
    P4_NANO_MENU_MESSAGE,
    P4_NANO_MENU_FAILED
};

/* The console task calls these. */

/* HOME toggles the menu and restores the prior run state on close.
   Opening is refused during a measured range. buttons is the held set. */
bool p4_nano_menu_toggle(uint16_t buttons);
/* Returns true if the menu consumed the buttons, including on close. */
bool p4_nano_menu_input(uint16_t buttons);
/* Closes without changing the run state. */
void p4_nano_menu_close(void);
/* True while a save or load from the menu waits for its result. */
bool p4_nano_menu_pending(void);
/* Applies a finished save or load. */
void p4_nano_menu_poll(void);
/* Logs "Menu open, item=NAME slot=N" while open. */
void p4_nano_menu_status(void);

/* Registers the callback invoked by the console task on menu changes. */
void p4_nano_menu_set_redraw(void (*redraw)(void));
/* Changes with the menu line; readable from any task. */
uint32_t p4_nano_menu_version(void);
/* Copies styled characters without a terminator; returns 0 while closed. */
int p4_nano_menu_line(char text[P4_NANO_MENU_CHARS],
        enum p4_nano_menu_style style[P4_NANO_MENU_CHARS]);

#endif
