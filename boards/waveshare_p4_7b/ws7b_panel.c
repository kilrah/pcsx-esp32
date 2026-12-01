/* EK79007 1024x600 panel of the Waveshare ESP32-P4-WIFI6-Touch-LCD-7B.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The initialization entries are from Espressif's esp_lcd_ek79007 2.0.2
 * (Apache-2.0; see THIRD_PARTY_NOTICES.md). Link, timing and pins are from
 * Waveshare's board description (waveshare_boards, Apache-2.0).
 */

#include "p4_dsi_panel.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PANEL_PIN_RESET 33
/* Backlight, active low (the board drives it through an inverted PWM) */
#define PANEL_PIN_BACKLIGHT 32

/* esp_lcd_ek79007 2.0.2: the two-lane pad setting (0xB2), then its default
   vendor sequence, which ends with sleep out (0x11) and 120 ms. */
static const struct dsi_init_command s_init_commands[] = {
    {0xB2, {0x10}, 1, 0},
    {0x80, {0x8B}, 1, 0},
    {0x81, {0x78}, 1, 0},
    {0x82, {0x84}, 1, 0},
    {0x83, {0x88}, 1, 0},
    {0x84, {0xA8}, 1, 0},
    {0x85, {0xE3}, 1, 0},
    {0x86, {0x88}, 1, 0},
    {0x11, {0x00}, 0, 120},
};

static bool s_gpio_ready;

static esp_err_t panel_backlight(bool enabled)
{
    return s_gpio_ready ? gpio_set_level(PANEL_PIN_BACKLIGHT, !enabled) : ESP_OK;
}

/* Reset as esp_lcd_ek79007: low 10 ms, then 20 ms before the sequence */
static esp_err_t panel_power(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << PANEL_PIN_RESET | 1ULL << PANEL_PIN_BACKLIGHT,
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t result = s_gpio_ready ? ESP_OK : gpio_config(&config);

    if (result != ESP_OK)
        return result;
    s_gpio_ready = true;
    result = panel_backlight(false);
    if (result != ESP_OK)
        return result;
    result = gpio_set_level(PANEL_PIN_RESET, 0);
    if (result != ESP_OK)
        return result;
    vTaskDelay(pdMS_TO_TICKS(10));
    result = gpio_set_level(PANEL_PIN_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    return result;
}

static void panel_shutdown(void)
{
    if (s_gpio_ready)
    {
        panel_backlight(false);
        gpio_set_level(PANEL_PIN_RESET, 0);
    }
}

/* 52 MHz over 1354 x 636 clocks: 60.4 Hz */
const struct p4_dsi_panel p4_dsi_panel = {
    .name = "Waveshare 7B EK79007",
    .lane_mbps = 1000,
    .clock_mhz = 52.0f,
    .timing = { .h_size = 1024, .v_size = 600,
        .hsync_back_porch = 160, .hsync_pulse_width = 10, .hsync_front_porch = 160,
        .vsync_back_porch = 23, .vsync_pulse_width = 1, .vsync_front_porch = 12 },
    .commands = s_init_commands,
    .command_count = sizeof(s_init_commands) / sizeof(s_init_commands[0]),
    .power = panel_power,
    .backlight = panel_backlight,
    .shutdown = panel_shutdown,
};
