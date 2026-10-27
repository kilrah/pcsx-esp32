/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "pcsx_board.h"

#include <stdbool.h>

#include "driver/gpio.h"

/* The card supply switch: high turns it off; a pull-down keeps it on. */
#define SD_POWER_GATE GPIO_NUM_45

/* A 240-line panel: one field of 480-line frames, or both averaged
   (Progressive) */
unsigned p4_board_interlace_modes(void)
{
    return 1u << PCSX_INTERLACE_PROGRESSIVE | 1u << PCSX_INTERLACE_DISCARD
            | 1u << PCSX_INTERLACE_BOB;
}

void p4_board_sd_power(bool on)
{
    const gpio_config_t gate = {
        .pin_bit_mask = 1ULL << SD_POWER_GATE,
        .mode = GPIO_MODE_OUTPUT,
    };
    /* Once: gpio_config() reserves the pin on each call and warns of a
       conflict when it was reserved before. */
    static bool configured;

    gpio_set_level(SD_POWER_GATE, !on);
    if (!configured)
        configured = gpio_config(&gate) == ESP_OK;
}
