/* GT911 touch controller of the Guition JC1060P470-V2.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdkconfig.h"
#include "p4_dsi_touch.h"

#include <string.h>

#include "esp_log.h"

/* INT and reset (GPIO 21 and 22 in the schematic) are left alone, as the
   vendor demo: the controller keeps the address it latched at power-up,
   0x5D on this board; 0x14 is tried too. */
#define PANEL_WIDTH 1024
#define PANEL_HEIGHT 600
#define GT911_POINTS 5

static const char *TAG = "jc1060_touch";
static unsigned s_width, s_height;
static struct p4_touch_contact s_last[P4_TOUCH_CONTACTS];

static esp_err_t gt911_read(i2c_master_dev_handle_t device, unsigned reg, void *data,
        size_t bytes)
{
    const uint8_t address[2] = {reg >> 8, reg};
    return i2c_master_transmit_receive(device, address, 2, data, bytes, 20);
}

static esp_err_t gt911_write(i2c_master_dev_handle_t device, unsigned reg, uint8_t value)
{
    const uint8_t data[3] = {reg >> 8, reg, value};
    return i2c_master_transmit(device, data, sizeof(data), 20);
}

/* Product ID (0x8140) and the configured resolution (0x8048, little endian) */
static esp_err_t gt911_probe(i2c_master_dev_handle_t device)
{
    uint8_t id[4], size[4];
    esp_err_t result = gt911_read(device, 0x8140, id, sizeof(id));

    if (result == ESP_OK)
        result = gt911_read(device, 0x8048, size, sizeof(size));
    if (result != ESP_OK)
        return result;
    s_width = size[0] | size[1] << 8;
    s_height = size[2] | size[3] << 8;
    if (!s_width || !s_height)
        return ESP_ERR_INVALID_RESPONSE;
    memset(s_last, 0, sizeof(s_last));
    ESP_LOGI(TAG, "GT911 id=%.4s size=%ux%u", (const char *)id, s_width, s_height);
    return ESP_OK;
}

/* Status 0x814E: bit 7 a new report, bits 0..3 its points (up to 5) of 8
   bytes from 0x814F: track id, x, y (little endian). Without a new report
   the contacts stay as they were. */
static bool gt911_contacts(i2c_master_dev_handle_t device, struct p4_touch_contact *contacts,
        esp_err_t *result)
{
    uint8_t status, points[GT911_POINTS * 8];

    *result = gt911_read(device, 0x814E, &status, 1);
    if (*result != ESP_OK)
        return false;
    if (status & 0x80)
    {
        unsigned count = status & 15;
        if (count > GT911_POINTS)
            count = 0;
        if (count)
            *result = gt911_read(device, 0x814F, points, count * 8);
        if (*result == ESP_OK)
            *result = gt911_write(device, 0x814E, 0);
        if (*result != ESP_OK)
            return false;
        memset(s_last, 0, sizeof(s_last));
        for (unsigned i = 0; i < count; i++)
        {
            const uint8_t *p = points + i * 8;
            unsigned id = p[0], x = p[1] | p[2] << 8, y = p[3] | p[4] << 8;

            if (id >= P4_TOUCH_CONTACTS || x >= s_width || y >= s_height)
                continue;
            x = x * PANEL_WIDTH / s_width;
            y = y * PANEL_HEIGHT / s_height;
#if CONFIG_PCSX_LCD_ROTATE_180
            x = PANEL_WIDTH - 1 - x;
            y = PANEL_HEIGHT - 1 - y;
#endif
            s_last[id] = (struct p4_touch_contact){.x = x, .y = y, .down = true};
        }
    }
    memcpy(contacts, s_last, sizeof(s_last));
    return true;
}

/* Axes as the vendor demo (no swap or mirror); polled at 400 kHz as there */
const struct p4_dsi_touch_chip p4_dsi_touch_chip = {
    .name = "GT911",
    .address = 0x5D,
    .alt_address = 0x14,
    .scl_hz = 400000,
    .int_pin = -1,
    .reset = NULL,
    .probe = gt911_probe,
    .read = gt911_contacts,
};
