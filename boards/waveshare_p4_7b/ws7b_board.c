/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "pcsx_board.h"

#include <stdbool.h>

#include "driver/gpio.h"

/* SD power switch, active low (Waveshare board description) */
#define SD_POWER_GATE 45

unsigned p4_board_interlace_modes(void)
{
    return (1u << PCSX_INTERLACE_MODES) - 1;
}

void p4_board_sd_power(bool on)
{
    const gpio_config_t gate = {
        .pin_bit_mask = 1ULL << SD_POWER_GATE,
        .mode = GPIO_MODE_OUTPUT,
    };
    /* Once: gpio_config() reserves the pin on each call. */
    static bool configured;

    gpio_set_level(SD_POWER_GATE, !on);
    if (!configured)
        configured = gpio_config(&gate) == ESP_OK;
}
