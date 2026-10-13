/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "esp_log.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_frontend.h"
#include "sdkconfig.h"

void app_main(void)
{
    ESP_ERROR_CHECK(pcsx_control_init());
    ESP_ERROR_CHECK(pcsx_board_init());
#if CONFIG_PCSX_CORE_CHECK_ONLY
    ESP_ERROR_CHECK(pcsx_frontend_run(NULL));
    ESP_LOGI("pcsx", "PCSX ESP32 core check passed");
#else
    char game_path[512];
    ESP_ERROR_CHECK(pcsx_board_connect(game_path, sizeof(game_path)));
    ESP_ERROR_CHECK(pcsx_frontend_run(game_path));
#endif
}
