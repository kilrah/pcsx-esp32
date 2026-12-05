/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "pcsx_board.h"

#include <stdbool.h>

unsigned p4_board_interlace_modes(void)
{
    return (1u << PCSX_INTERLACE_MODES) - 1;
}

/* The card is powered from LDO channel 4 directly: the GPIO 45 switch is
   not fitted. */
void p4_board_sd_power(bool on)
{
    (void)on;
}
