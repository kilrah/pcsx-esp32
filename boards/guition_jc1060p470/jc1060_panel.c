/* JD9165 1024x600 panel of the Guition JC1060P470-V2.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The initialization sequence and timing are the board vendor's demo; the
 * reset and the MADCTL before the sequence are as Espressif's
 * esp_lcd_jd9165 2.0.2 (Apache-2.0), which the demo drives the panel with.
 */

#include "p4_dsi_panel.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Reset GPIO 5 as the vendor demo (the schematic says GPIO 0). */
#define PANEL_PIN_RESET 5
/* MP3202 boost enable, active high */
#define PANEL_PIN_BACKLIGHT 23

/* esp_lcd_jd9165: MADCTL 0 (RGB order), then the vendor sequence, which
   ends with RGB565, sleep out (120 ms) and display on (20 ms). */
static const struct dsi_init_command s_init_commands[] = {
    {0x36, {0x00}, 1, 0},
    {0x30, {0x00}, 1, 0},
    {0xF7, {0x49, 0x61, 0x02, 0x00}, 4, 0},
    {0x30, {0x01}, 1, 0},
    {0x04, {0x0C}, 1, 0},
    {0x05, {0x08}, 1, 0},
    {0x0B, {0x11}, 1, 0},
    {0x20, {0x04}, 1, 0},
    {0x1F, {0x05}, 1, 0},
    {0x23, {0x38}, 1, 0},
    {0x28, {0x18}, 1, 0},
    {0x29, {0x29}, 1, 0},
    {0x2A, {0x01}, 1, 0},
    {0x2B, {0x29}, 1, 0},
    {0x2C, {0x01}, 1, 0},
    {0x30, {0x02}, 1, 0},
    {0x00, {0x05}, 1, 0},
    {0x01, {0x22}, 1, 0},
    {0x02, {0x08}, 1, 0},
    {0x03, {0x12}, 1, 0},
    {0x04, {0x16}, 1, 0},
    {0x05, {0x64}, 1, 0},
    {0x06, {0x00}, 1, 0},
    {0x07, {0x00}, 1, 0},
    {0x08, {0x78}, 1, 0},
    {0x09, {0x00}, 1, 0},
    {0x0A, {0x04}, 1, 0},
    {0x0B, {0x16, 0x17, 0x0B, 0x0D, 0x0D, 0x0D, 0x11, 0x10, 0x07, 0x07, 0x09}, 11, 0},
    {0x0C, {0x09, 0x1E, 0x1E, 0x1C, 0x1C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x0D, {0x0A, 0x05, 0x0B, 0x0D, 0x0D, 0x0D, 0x11, 0x10, 0x06, 0x06, 0x08}, 11, 0},
    {0x0E, {0x08, 0x1F, 0x1F, 0x1D, 0x1D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x0F, {0x0A, 0x05, 0x0D, 0x0B, 0x0D, 0x0D, 0x11, 0x10, 0x1D, 0x1D, 0x1F}, 11, 0},
    {0x10, {0x1F, 0x08, 0x08, 0x06, 0x06, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x11, {0x16, 0x17, 0x0D, 0x0B, 0x0D, 0x0D, 0x11, 0x10, 0x1C, 0x1C, 0x1E}, 11, 0},
    {0x12, {0x1E, 0x09, 0x09, 0x07, 0x07, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x13, {0x00, 0x00, 0x00, 0x00}, 4, 0},
    {0x14, {0x00, 0x00, 0x41, 0x41}, 4, 0},
    {0x15, {0x00, 0x00, 0x00, 0x00}, 4, 0},
    {0x17, {0x00}, 1, 0},
    {0x18, {0x85}, 1, 0},
    {0x19, {0x06, 0x09}, 2, 0},
    {0x1A, {0x05, 0x08}, 2, 0},
    {0x1B, {0x0A, 0x04}, 2, 0},
    {0x26, {0x00}, 1, 0},
    {0x27, {0x00}, 1, 0},
    {0x30, {0x06}, 1, 0},
    {0x12, {0x3F, 0x25, 0x27, 0x35, 0x1D, 0x1B, 0x1B, 0x1A, 0x18, 0x0A, 0x2A, 0x21, 0x19,
            0x30}, 14, 0},
    {0x13, {0x3F, 0x26, 0x27, 0x35, 0x1E, 0x1C, 0x1C, 0x1A, 0x18, 0x0B, 0x2A, 0x21, 0x19,
            0x30}, 14, 0},
    {0x30, {0x0A}, 1, 0},
    {0x02, {0x4F}, 1, 0},
    {0x0B, {0x40}, 1, 0},
    {0x30, {0x0D}, 1, 0},
    {0x0D, {0x04}, 1, 0},
    {0x10, {0x05}, 1, 0},
    {0x11, {0x0C}, 1, 0},
    {0x12, {0x05}, 1, 0},
    {0x13, {0x0C}, 1, 0},
    {0x30, {0x00}, 1, 0},
    {0x3A, {0x55}, 1, 0},
    {0x11, {0x00}, 1, 120},
    {0x29, {0x00}, 1, 20},
};

static bool s_gpio_ready;

static esp_err_t panel_backlight(bool enabled)
{
    return s_gpio_ready ? gpio_set_level(PANEL_PIN_BACKLIGHT, enabled) : ESP_OK;
}

/* Reset as esp_lcd_jd9165: high 5 ms, low 10 ms, then 120 ms before the
   sequence */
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
    if (result == ESP_OK)
        result = gpio_set_level(PANEL_PIN_RESET, 1);
    if (result != ESP_OK)
        return result;
    vTaskDelay(pdMS_TO_TICKS(5));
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
    if (s_gpio_ready)
    {
        panel_backlight(false);
        gpio_set_level(PANEL_PIN_RESET, 0);
    }
}

/* The DPI clock is 240 MHz divided by an integer: 52 MHz asked gives 48 MHz.
   The IDF keeps the asked refresh by shortening the bridge line to 1241
   clocks: 48 MHz over 1241 x 635 is 60.9 Hz. */
const struct p4_dsi_panel p4_dsi_panel = {
    .name = "JC1060P470 JD9165",
    .lane_mbps = 750,
    .clock_mhz = 52.0f,
    .timing = { .h_size = 1024, .v_size = 600,
        .hsync_back_porch = 136, .hsync_pulse_width = 24, .hsync_front_porch = 160,
        .vsync_back_porch = 21, .vsync_pulse_width = 2, .vsync_front_porch = 12 },
    .commands = s_init_commands,
    .command_count = sizeof(s_init_commands) / sizeof(s_init_commands[0]),
    .power = panel_power,
    .backlight = panel_backlight,
    .shutdown = panel_shutdown,
};
