/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* VRAM fills with the PPA fill operation. The driver writes back and drops
   the cached rows of the block first, and the call waits until the DMA ends;
   the core then reads the result through the cache. */

#include "p4_nano_cache.h"
#include "p4_nano_ppa.h"
#include "pcsx_board.h"
#include "pcsx_vram.h"

#include "driver/ppa.h"
#include "esp_log.h"

#define VRAM_W PCSX_VRAM_ROW	/* halfwords per row in memory */
#define VRAM_H 512

static const char *TAG = "p4_nano_fill";
static ppa_client_handle_t fill;
static SemaphoreHandle_t fill_ready, filled;
static bool unavailable;

static bool fill_done(ppa_client_handle_t client, ppa_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    bool next = p4_nano_ppa_blend_give_from_isr();

    xSemaphoreGiveFromISR(filled, &woken);
    return next || woken == pdTRUE;
}

/* The renderer is the only caller. */
static bool fill_client(void)
{
    if (!fill && !unavailable)
    {
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_FILL};
        const ppa_event_callbacks_t callbacks = {.on_trans_done = fill_done};
        esp_err_t result = ESP_ERR_NO_MEM;

        fill_ready = xSemaphoreCreateBinary();
        filled = xSemaphoreCreateBinary();
        if (fill_ready && filled)
            result = ppa_register_client(&config, &fill);
        if (result == ESP_OK)
            result = ppa_client_register_event_callbacks(fill, &callbacks);
        if (result != ESP_OK)
        {
            unavailable = true;
            ESP_LOGW(TAG, "PPA fill unavailable: %s", esp_err_to_name(result));
        }
    }
    return !unavailable;
}

bool pcsx_board_vram_fill(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step)
{
    /* First row that is a multiple of step */
    int y0 = (y + step - 1) / step * step;
    int rows = (y + h - y0 + step - 1) / step;

    /* Board times at idle: about 40 us per call, 1.2 us per VRAM row for the
       cache sync and 5.3 ns per pixel, against 15.7 ns per pixel for the CPU
       loop. Smaller fills stay on the CPU. */
    if (((uintptr_t)vram & 63) || rows <= 0 ||
            (int64_t)w * rows * 104 < 400000 + 12300LL * rows * step || !fill_client())
        return false;

    const ppa_fill_oper_config_t config = {
        .out = {
            .buffer = vram,
            .buffer_size = VRAM_W * VRAM_H * 2,
            .pic_w = VRAM_W * step,
            .pic_h = VRAM_H / step,
            .block_offset_x = x,
            .block_offset_y = y0 / step,
            .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
        },
        .fill_block_w = w,
        .fill_block_h = rows,
        /* The color register is ARGB8888 also for RGB565 output. */
        .fill_argb_color = {
            .b = (color & 0x1f) << 3,
            .g = (color >> 5 & 0x3f) << 2,
            .r = (color >> 11) << 3,
            .a = 0xff,
        },
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };
    if (!p4_nano_ppa_blend_take(fill_ready, pdMS_TO_TICKS(1000)))
    {
        unavailable = true;
        ESP_LOGE(TAG, "PPA blend engine stuck: fills stay on the CPU");
        return false;
    }
    /* No autoload between the driver's cache drop and the end of the DMA;
       the CPU loop runs when autoload does not stop. */
    bool pause = p4_nano_cache_covers(vram, VRAM_W * VRAM_H * 2);
    esp_err_t result = ESP_ERR_TIMEOUT;
    if (!pause || p4_nano_cache_pause())
        result = ppa_do_fill(fill, &config);
    if (result == ESP_OK)
        xSemaphoreTake(filled, portMAX_DELAY);
    else
        p4_nano_ppa_blend_give();
    if (pause)
        p4_nano_cache_resume();
    return result == ESP_OK;
}
