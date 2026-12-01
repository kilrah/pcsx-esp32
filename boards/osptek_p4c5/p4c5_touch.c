/* ST7123 touch controller of the OSPTEK P4C5 panel.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdkconfig.h"
#include "p4_dsi_touch.h"
#include "esp_log.h"

static const char *TAG = "p4c5_touch";
static unsigned s_width, s_height, s_contacts;

static esp_err_t st7123_read(i2c_master_dev_handle_t device, unsigned reg, void *data,
        size_t bytes)
{
    const uint8_t address[2] = {reg >> 8, reg};
    return i2c_master_transmit_receive(device, address, 2, data, bytes, 5);
}

static esp_err_t st7123_probe(i2c_master_dev_handle_t device)
{
    uint8_t info[5], version;
    esp_err_t result = st7123_read(device, 0x05, info, sizeof(info));

    if (result != ESP_OK)
        return result;
    s_width = ((info[0] & 63) << 8) | info[1];
    s_height = ((info[2] & 63) << 8) | info[3];
    s_contacts = info[4];
    if (!s_width || !s_height || !s_contacts || s_contacts > P4_TOUCH_CONTACTS)
        return ESP_ERR_INVALID_RESPONSE;
    result = st7123_read(device, 0, &version, 1);
    if (result != ESP_OK)
        return result;
    ESP_LOGI(TAG, "ST7123 address=0x%02x firmware=%u size=%ux%u contacts=%u",
            p4_dsi_touch_chip.address, version, s_width, s_height, s_contacts);
    return ESP_OK;
}

static bool st7123_contacts(i2c_master_dev_handle_t device, struct p4_touch_contact *contacts,
        esp_err_t *result)
{
    uint8_t report[4 + P4_TOUCH_CONTACTS * 7];

    /* The contacts only while the report says the panel is touched */
    *result = st7123_read(device, 0x10, report, 4);
    if (*result == ESP_OK && !(report[0] & 0x80) && (report[0] & 8))
        *result = st7123_read(device, 0x14, report + 4, s_contacts * 7);
    return *result == ESP_OK && p4_st7123_decode(report, 4 + s_contacts * 7, s_contacts,
            s_width, s_height,
#if CONFIG_PCSX_LCD_ROTATE_180
            true,
#else
            false,
#endif
            contacts);
}

const struct p4_dsi_touch_chip p4_dsi_touch_chip = {
    .name = "ST7123",
    .address = 0x55,
    .scl_hz = 400000,
    /* TP_INT (carrier V1.3) */
    .int_pin = 21,
    .probe = st7123_probe,
    .read = st7123_contacts,
};
