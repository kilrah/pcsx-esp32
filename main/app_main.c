/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_frontend.h"
#include "sdkconfig.h"

/* The emulator runs in its own "main" task with the stack in PSRAM, which
   leaves internal RAM to the 512 KB L2 cache. CD loading nests several large
   directory and sector buffers, a state load or save a 49 KB buffer
   (LoadState(), SaveState()). Without the RV32 recompiler the core's
   ndrc_freeze() adds 16 KB of block addresses below that. */
#if CONFIG_PCSX_RV32REC
#define MAIN_STACK (64 * 1024)
#else
#define MAIN_STACK (80 * 1024)
#endif

static void psram_main(void *arg)
{
    (void)arg;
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
    /* Frees the PSRAM stack and the TCB, which vTaskDelete() would not */
    vTaskDeleteWithCaps(NULL);
}

void app_main(void)
{
    if (xTaskCreatePinnedToCoreWithCaps(psram_main, "main", MAIN_STACK, NULL, uxTaskPriorityGet(NULL), NULL,
            0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        abort();
}
