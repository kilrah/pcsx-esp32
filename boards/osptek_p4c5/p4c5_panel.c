/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4c5_panel.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "p4c5_init.h"

#define PANEL_PIN_RESET 5
#define PANEL_PIN_BACKLIGHT 20

static bool s_gpio_ready;

static esp_err_t panel_backlight(bool enabled)
{
    return s_gpio_ready ? gpio_set_level(PANEL_PIN_BACKLIGHT, enabled) : ESP_OK;
}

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
    vTaskDelay(pdMS_TO_TICKS(120));
    return result;
}

static void panel_shutdown(void)
{
    /* Keep reset and backlight low between display sessions. */
    if (s_gpio_ready)
        gpio_set_level(PANEL_PIN_RESET, 0);
}

const struct p4c5_dsi_panel p4c5_dsi_panel = {
    .name = "OSPTEK YDP430BT009 ST7102",
    .lane_mbps = 820,
    .clock_mhz = 37.8f,
    .timing = { .h_size = 480, .v_size = 800,
        .hsync_back_porch = 40, .hsync_pulse_width = 2, .hsync_front_porch = 40,
        .vsync_back_porch = 10, .vsync_pulse_width = 2, .vsync_front_porch = 310 },
    .commands = s_init_commands,
    .command_count = sizeof(s_init_commands) / sizeof(s_init_commands[0]),
    .power = panel_power,
    .backlight = panel_backlight,
    .shutdown = panel_shutdown,
};
