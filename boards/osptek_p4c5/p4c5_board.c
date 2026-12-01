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

/* The card takes the carrier's 3.3 V rail: no switch. */
void p4_board_sd_power(bool on)
{
    (void)on;
}
