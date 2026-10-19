/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "keys.h"

#include <SDL_scancode.h>

#include "pcsx_serial_protocol.h"

const struct pad_key pad_keys[] = {
    {SDL_SCANCODE_UP, PCSX_SERIAL_UP},
    {SDL_SCANCODE_DOWN, PCSX_SERIAL_DOWN},
    {SDL_SCANCODE_LEFT, PCSX_SERIAL_LEFT},
    {SDL_SCANCODE_RIGHT, PCSX_SERIAL_RIGHT},
    {SDL_SCANCODE_RETURN, PCSX_SERIAL_START},
    {SDL_SCANCODE_BACKSPACE, PCSX_SERIAL_SELECT},
    {SDL_SCANCODE_X, PCSX_SERIAL_A},
    {SDL_SCANCODE_Z, PCSX_SERIAL_B},
    {SDL_SCANCODE_V, PCSX_SERIAL_X},
    {SDL_SCANCODE_C, PCSX_SERIAL_Y},
    {SDL_SCANCODE_A, PCSX_SERIAL_L},
    {SDL_SCANCODE_S, PCSX_SERIAL_R},
    {SDL_SCANCODE_D, PCSX_SERIAL_L2},
    {SDL_SCANCODE_F, PCSX_SERIAL_R2},
    {0, 0},
};

uint16_t pad_keyboard_mask(const uint8_t *pressed)
{
    uint16_t mask = 0;

    for (const struct pad_key *key = pad_keys; key->button; key++)
        if (pressed[key->scancode])
            mask |= key->button;
    return mask;
}
