/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The virtual pad of the boards with a DSI panel and touch */

#include "p4_board.h"
#include "p4_dsi_overlay.h"
#include "p4_dsi_pad.h"
#include "p4_dsi_touch.h"

#include <stdbool.h>

void p4_board_virtual_pad_init(void)
{
    p4_dsi_touch_init(p4_dsi_lcd_pad_changed);
}

bool p4_board_virtual_pad_available(void)
{
    return p4_dsi_touch_available();
}

bool p4_board_virtual_pad_enabled(void)
{
    return p4_dsi_touch_enabled();
}

void p4_board_set_virtual_pad(bool enabled)
{
    p4_dsi_touch_set_enabled(enabled);
}

unsigned p4_board_virtual_pad_opacity(void)
{
    return p4_dsi_pad_opacity();
}

void p4_board_set_virtual_pad_opacity(unsigned percent)
{
    p4_dsi_pad_set_opacity(percent, p4_dsi_lcd_pad_changed);
}

uint32_t p4_board_virtual_input(void)
{
    return p4_dsi_touch_read() & 0x1ffff;
}

uint32_t p4_board_virtual_pressed(void)
{
    return p4_dsi_touch_pressed();
}

void p4_board_virtual_pad_cancel(void)
{
    p4_dsi_touch_cancel();
}
