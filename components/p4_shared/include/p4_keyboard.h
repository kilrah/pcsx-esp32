/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Screen keyboard: type text with the pad. */

#ifndef P4_KEYBOARD_H
#define P4_KEYBOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "p4_ui.h"

/**
 * Edit text on the full-screen UI. Printable ASCII only.
 *
 * @param pixels The menu picture; it runs in the menu screen task.
 * @param frame The paused game screen behind the keyboard, or NULL.
 * @param title What the text is for, shown above it.
 * @param text The text to edit; holds the result.
 * @param size The size of text, its terminating zero included.
 * @param secret Show the text as '*' until X shows it.
 * @return P4_UI_DONE on OK; otherwise text is unchanged: Select gives
 *         P4_UI_BACK, Home P4_UI_RESUME, and the console closing the
 *         menu P4_UI_QUIT.
 */
enum p4_ui_exit p4_keyboard_run(uint16_t *pixels, const uint16_t *frame,
        const char *title, char *text, size_t size, bool secret);

#endif /* P4_KEYBOARD_H */
