/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SERIAL_PAD_KEYS_H
#define SERIAL_PAD_KEYS_H

#include <stdint.h>

struct pad_key
{
    int scancode;
    uint16_t button;
};

/* Keyboard buttons by SDL scancode; ends with a zero button. */
extern const struct pad_key pad_keys[];

/* The RetroPad mask of the pressed keys (SDL_GetKeyboardState). */
uint16_t pad_keyboard_mask(const uint8_t *pressed);

#endif
