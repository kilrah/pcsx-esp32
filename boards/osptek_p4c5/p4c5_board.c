/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "p4c5_overlay.h"
#include "p4c5_pad.h"
#include "p4c5_touch.h"
#include "pcsx_board.h"

#include <stdbool.h>

unsigned p4_board_interlace_modes(void)
{
    return (1u << PCSX_INTERLACE_MODES) - 1;
}

/* The card takes the carrier's 3.3 V rail: no switch. */
void p4_board_sd_power(bool on)
{
    (void)on;
}

void p4_board_virtual_pad_init(void)
{
    p4c5_touch_init(p4c5_lcd_pad_changed);
}

bool p4_board_virtual_pad_available(void)
{
    return p4c5_touch_available();
}

bool p4_board_virtual_pad_enabled(void)
{
    return p4c5_touch_enabled();
}

void p4_board_set_virtual_pad(bool enabled)
{
    p4c5_touch_set_enabled(enabled);
}

unsigned p4_board_virtual_pad_opacity(void)
{
    return p4c5_pad_opacity();
}

void p4_board_set_virtual_pad_opacity(unsigned percent)
{
    p4c5_pad_set_opacity(percent, p4c5_lcd_pad_changed);
}

uint32_t p4_board_virtual_input(void)
{
    return p4c5_touch_read() & 0x1ffff;
}

uint32_t p4_board_virtual_pressed(void)
{
    return p4c5_touch_pressed();
}

void p4_board_virtual_pad_cancel(void)
{
    p4c5_touch_cancel();
}
