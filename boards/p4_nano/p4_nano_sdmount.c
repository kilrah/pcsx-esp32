/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_sdmount.h"

#include "esp_log.h"

static const char *TAG = "p4_nano";

bool p4_nano_sd_retryable(esp_err_t error)
{
    return error == ESP_ERR_TIMEOUT || error == ESP_ERR_INVALID_RESPONSE
            || error == ESP_ERR_INVALID_CRC;
}

bool p4_nano_sd_can_remount(esp_err_t error)
{
    return p4_nano_sd_retryable(error) || error == ESP_FAIL;
}

/* The SD pins stay low while the card is off; the supply switch keeps its
   own supply. */
static void power_cycle(const struct p4_nano_sd_ops *ops)
{
    ops->pins_low(true);
    ops->power(false);
    ops->delay_ms(P4_NANO_SD_OFF_MS);
    ops->power(true);
    ops->delay_ms(P4_NANO_SD_ON_MS);
    ops->pins_low(false);
}

esp_err_t p4_nano_sd_mount(const struct p4_nano_sd_ops *ops)
{
    esp_err_t result = ops->mount();

    for (int attempt = 2; attempt <= P4_NANO_SD_ATTEMPTS && p4_nano_sd_retryable(result);
            attempt++)
    {
        ESP_LOGW(TAG, "SD card mount failed: %s; power cycle, attempt %d of %d",
                esp_err_to_name(result), attempt, P4_NANO_SD_ATTEMPTS);
        power_cycle(ops);
        result = ops->mount();
    }
    return result;
}
