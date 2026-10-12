/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "esp_log.h"
#include "pcsx_board.h"

void app_main(void)
{
    ESP_ERROR_CHECK(pcsx_board_init());
    ESP_LOGI("pcsx", "Core integration is pending");
    ESP_LOGI("pcsx", "PCSX ESP32 scaffold ready");
}
