/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_board.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"

esp_err_t pcsx_board_state_path(const char *game_path, char *path, size_t capacity)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t pcsx_board_card_path(const char *game_path, char *path, size_t capacity)
{
    return ESP_ERR_NOT_SUPPORTED;
}

void pcsx_board_state_auto(bool *save, bool *load)
{
    *save = *load = false;
}

size_t pcsx_board_deflate(const uint8_t *data, size_t size, uint8_t *out)
{
    return 0;
}

/* The host window shows whole frames. */
void pcsx_board_panel_info(struct pcsx_panel *panel)
{
    *panel = (struct pcsx_panel){
        .width = 640,
        .height = 480,
        .format = PCSX_PANEL_XRGB8888,
        .align = 4,
    };
}

bool pcsx_board_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    return false;
}

esp_err_t pcsx_board_init(void)
{
    if (!esp_psram_is_initialized())
        return ESP_ERR_INVALID_STATE;

    ESP_LOGI("pcsx", "ESP-EMU: PSRAM %zu MiB, free %zu KiB",
            esp_psram_get_size() / (1024 * 1024),
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    return ESP_OK;
}
