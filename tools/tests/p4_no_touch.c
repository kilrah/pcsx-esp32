/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* A board with the virtual pad built in and no working touch panel */

#include "p4_board.h"

void p4_board_virtual_pad_init(void)
{
}

bool p4_board_virtual_pad_available(void)
{
    return false;
}

bool p4_board_virtual_pad_enabled(void)
{
    return false;
}

void p4_board_set_virtual_pad(bool enabled)
{
}

unsigned p4_board_virtual_pad_opacity(void)
{
    return 25;
}

void p4_board_set_virtual_pad_opacity(unsigned percent)
{
}

uint32_t p4_board_virtual_input(void)
{
    return 0;
}

uint32_t p4_board_virtual_pressed(void)
{
    return 0;
}

void p4_board_virtual_pad_cancel(void)
{
}

/* No layers unless a test sets them */
uint32_t *mock_menu_layer;
uint16_t *mock_menu_background;

uint32_t *p4_lcd_menu_layer(uint16_t **background)
{
    *background = mock_menu_background;
    return mock_menu_layer;
}
