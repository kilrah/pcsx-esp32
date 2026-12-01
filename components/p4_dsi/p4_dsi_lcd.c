/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_board.h"
#include "p4_cache.h"
#include "p4_crc.h"
#include "p4_frames.h"
#include "p4_lcd_workers.h"
#include "p4_osd.h"
#include "p4_ppa.h"
#include "p4_screen.h"
#include "p4_ui.h"
#include "p4_virtual_pad.h"
#include "p4_dsi_overlay.h"
#include "p4_dsi_pad.h"
#include "p4_dsi_native.h"
#include "p4_dsi_panel.h"
#include "p4_dsi_touch.h"
#include "pcsx_board.h"
#include "pcsx_profile.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

/* The DPI frame buffers: one scanned, one written, one for the last
   finished refresh before it is written again. */
#define LCD_BUFFERS 3
/* PPA output buffers must cover whole L1 and L2 cache lines. */
#define LCD_ALIGN 128
/* LCD buffers not from a converted frame. */
#define NO_FRAME UINT32_MAX
/* The source index of menu pictures; frontend frames use -1. */
#define MENU_SOURCE (-2)
/* A game frame while the menu shows: dropped, so no producer waits for it */
#define MENU_DROP ESP_ERR_NOT_ALLOWED
#if CONFIG_PCSX_P4_OUTPUT_NO_DROP
#define OUTPUT_DROPS false
#else
#define OUTPUT_DROPS true
#endif
/* PPA scale factors have 1/16 steps. */
#define SCALE_ONE 16
/* The longest wait for a refresh to take a buffer. */
#define PRESENT_WAIT_MS 250
/* D-PHY supply */
#define DSI_LDO_CHANNEL 3
#define DSI_LDO_MV 2500

/* The LCD workers present frames (p4_lcd_workers.h); CPU0 runs the emulator. */
#if CONFIG_FREERTOS_UNICORE
#define OUTPUT_TASK_CORE tskNO_AFFINITY
#else
#define OUTPUT_TASK_CORE 0
#endif

/* The buffer after the shown one: free, being scaled into, or scaled and
   waiting for the LCD task. */
enum output_state
{
    OUTPUT_FREE,
    OUTPUT_WRITING,
    OUTPUT_READY
};

/* In shown (landscape) pixels. */
struct geometry
{
    uint16_t in_x, in_y, in_w, in_h;
    uint16_t out_x, out_y;
    uint16_t scale_x, scale_y;
};

static const char *TAG = "p4_dsi_lcd";
static esp_lcd_dsi_bus_handle_t dsi;
static esp_lcd_panel_io_handle_t panel_io;
static esp_lcd_panel_handle_t panel;
static esp_ldo_channel_handle_t dsi_power;
static ppa_client_handle_t ppa;
static uint16_t *buffers[LCD_BUFFERS];
/* The buffer written next; buffer 0 is scanned first. A buffer is written
   again only after two later presents. */
static int next = 1;
static enum output_state output = OUTPUT_FREE;
/* Set after a failed present: the buffer's state is unknown, so output stops. */
static atomic_bool output_failed;
/* Geometry last drawn into each buffer. Borders stay black until it changes. */
static struct geometry drawn[LCD_BUFFERS];
/* Given by each refresh that takes a buffer. */
static SemaphoreHandle_t refreshed;
/* Status bar and pad blends, and fills */
static ppa_client_handle_t blend, fill, pad_srm, source_blend;
/* Blends into source frames (the scale's caller): their own handover and
   done signal */
static SemaphoreHandle_t source_ready, source_blended;
/* Given once per finished blend. */
static SemaphoreHandle_t blended;
/* Given with the engine token. */
static SemaphoreHandle_t blend_ready;
#if CONFIG_PCSX_P4_OSD
/* Status bars on black at the top and bottom of the shown picture: drawn
   across, then turned into strips of the native buffer. Only the LCD task
   draws them. */
static unsigned bar_rows;
static uint16_t *bars;
static uint16_t *strips;
/* Bar text versions: of the strips (from 1), and blended into the parts of
   each buffer's bar columns outside the game (0: black, BORDER_UNKNOWN:
   unknown). Blending the same text again leaves those parts as they are. */
#define BORDER_UNKNOWN UINT32_MAX
static uint32_t bars_version = 1;
static uint32_t border_version[LCD_BUFFERS];
/* The last frame went out without its bars after a failed blend. */
static bool bars_missing;
#endif
/* The pad drawn into each buffer: whether its borders (outside the game)
   hold the pad, and with which state and opacity. */
static bool pad_borders[LCD_BUFFERS];
/* The pad over the game went into the source frame before the scale */
static bool pad_in_source[LCD_BUFFERS];
static uint32_t pad_state[LCD_BUFFERS];
static unsigned pad_opacity[LCD_BUFFERS];
/* Pad changes; the LCD task redraws the menu for them. */
static atomic_uint pad_revision;
static unsigned pad_drawn;
/* Menu layers. The menu draws into menu_layer and menu_background; each
   menu picture keeps copies for redraws without a new picture, the layer
   turned to the native buffer at the panel size. The console task writes
   the copies while it holds the scale token and the next buffer is free. */
static uint32_t *menu_layer, *layer_native;
/* Panels larger than 800x480 keep the layer copy at the UI size and turn it
   into the native buffer one band of LAYER_ROWS shown rows at a time, at
   each blend: a whole native copy would take 2.3 MiB at 1024x600. */
#define LAYER_BANDED (LCD_WIDTH * LCD_HEIGHT > 800 * 480)
#define LAYER_ROWS 60
#if LAYER_BANDED
_Static_assert(LCD_HEIGHT % LAYER_ROWS == 0, "whole bands");
static uint32_t *layer_ui;
#endif
static uint16_t *menu_background, *background_cached, *picture_cached;
static bool layers_failed, layer_cached, picture_valid;
/* The next scale is a menu background, to get the menu layer above the pad.
   Set with the scale token held. */
static bool scale_layered;
static bool layered[LCD_BUFFERS];
/* Odd fields shown one panel row lower: the buffer's first and last game
   rows are not scaled and are cleared before it is presented. */
static bool field_shifted[LCD_BUFFERS];
/* Buffers that hold a menu picture: the pad goes under the menu layer only. */
static bool menu_buffer[LCD_BUFFERS];
/* Set by the LCD task when the menu layer could not be blended: menus are
   then shown from the composed picture, without the pad. */
static atomic_bool layer_broken;
/* Last buffer submitted, for captures; -1 for none. Its picture is the
   newest the panel was given; scanout may still read the one before. */
static int last_submitted = -1;
/* The buffer a screenshot reads in place, or -1 */
static int held = -1;
static volatile uint32_t sent_frames;
/* Converted frames; the first is also the frame buffer of the frontend task. */
#if CONFIG_PCSX_GPU_THREAD_VOUT
#define SOURCES P4_FRAMES
#else
#define SOURCES 1
#endif
static uint16_t *sources[P4_FRAMES];
static struct p4_frames frames;
struct source_info
{
    unsigned width, height;
    size_t pitch;
    uint32_t frame;
    unsigned field;
};
static struct source_info source_info[P4_FRAMES];
/* Request frame of the frame in each LCD buffer. */
static uint32_t lcd_frame[LCD_BUFFERS];
/* Given when a source buffer becomes free. */
static SemaphoreHandle_t frame_freed;
static TaskHandle_t output_task;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
/* Given while no scale runs. */
static SemaphoreHandle_t scale_idle;
/* While set, only menu pictures are scaled. */
static atomic_bool menu_mode;

/* The scale in flight; source is -1 for frames from the frontend task. */
static struct
{
    int target, source;
    uint32_t frame;
    int64_t start_us;
} job;
/* PPA time of the last finished scale, for the frontend task to record. */
static volatile uint32_t scale_us;
static volatile bool scale_measured;

/* A capture copies the shown picture into pixels; without pixels it holds
   the shown buffer instead: no present until the hold ends, so nothing
   writes it. */
struct screenshot
{
    uint8_t *pixels;
    SemaphoreHandle_t done;
    esp_err_t result;
};

/* The caller owns the request until the LCD task signals completion. */
static struct screenshot *capture_request;

/* The native pixel index of shown pixel (x, y). */
static size_t native_index(unsigned x, unsigned y)
{
    struct rect r = native_rect((struct rect){x, y, 1, 1});

    return (size_t)r.y * NATIVE_WIDTH + r.x;
}

static bool refresh_done(esp_lcd_panel_handle_t handle, esp_lcd_dpi_panel_event_data_t *event,
        void *context)
{
    BaseType_t woken = pdFALSE;

    xSemaphoreGiveFromISR(refreshed, &woken);
    return woken == pdTRUE;
}

static bool scale_done(ppa_client_handle_t client, ppa_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    /* job belongs to the next scale once scale_idle is given. */
    int source = job.source;

    scale_us = esp_timer_get_time() - job.start_us;
    scale_measured = true;
    portENTER_CRITICAL_ISR(&lock);
    output = OUTPUT_READY;
    lcd_frame[job.target] = job.frame;
    if (source >= 0)
        p4_frames_release(&frames, source);
    portEXIT_CRITICAL_ISR(&lock);
    xSemaphoreGiveFromISR(scale_idle, &woken);
    p4_lcd_workers_wake_from_isr(&woken);
    if (source >= 0)
        xSemaphoreGiveFromISR(frame_freed, &woken);
    if (output_task)
        vTaskNotifyGiveFromISR(output_task, &woken);
    return woken == pdTRUE;
}

/* Acquires the idle token and consumes the previous result before reuse. */
static void acquire_scale(void)
{
    int64_t start = esp_timer_get_time();
    xSemaphoreTake(scale_idle, portMAX_DELAY);
    pcsx_profile_record(PCSX_PROFILE_SCALE_WAIT, esp_timer_get_time() - start);
    if (scale_measured)
    {
        pcsx_profile_record(PCSX_PROFILE_SCALE, scale_us);
        scale_measured = false;
    }
}

/* Selects buffer index for scanout and waits for a refresh callback given
   after the selection. The driver restarts the DMA on the buffer selected
   when that refresh began, so the callback can still belong to the one
   before: scanout reads one of the last two selected buffers, and index is
   only known to be submitted. Gives from before the selection are dropped
   after it. */
static esp_err_t present(int index)
{
    esp_err_t result = esp_lcd_panel_draw_bitmap(panel, 0, 0, NATIVE_WIDTH, NATIVE_HEIGHT,
            buffers[index]);

    xSemaphoreTake(refreshed, 0);
    if (result == ESP_OK && !xSemaphoreTake(refreshed, pdMS_TO_TICKS(PRESENT_WAIT_MS)))
        result = ESP_ERR_TIMEOUT;
    return result;
}

static bool blend_done(ppa_client_handle_t client, ppa_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    bool next_owner = p4_ppa_blend_give_from_isr();

    xSemaphoreGiveFromISR(blended, &woken);
    return next_owner || woken == pdTRUE;
}

static bool source_blend_done(ppa_client_handle_t client, ppa_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    bool next_owner = p4_ppa_blend_give_from_isr();

    xSemaphoreGiveFromISR(source_blended, &woken);
    return next_owner || woken == pdTRUE;
}

/* An ARGB8888 crop over an RGB565 picture (pic_w x pic_h, bytes long) through
   client; ready and done are its handover and done signals. */
static esp_err_t blend_into(ppa_client_handle_t client, SemaphoreHandle_t ready,
        SemaphoreHandle_t done, uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_overlay_crop *crop, unsigned width, unsigned height, unsigned x,
        unsigned y, unsigned opacity)
{
    if (!opacity || opacity > 100)
        return ESP_ERR_INVALID_ARG;
    const ppa_blend_oper_config_t config = {
        .in_bg = {
            .buffer = frame,
            .pic_w = pic_w, .pic_h = pic_h,
            .block_w = width, .block_h = height,
            .block_offset_x = x, .block_offset_y = y,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .in_fg = {
            .buffer = crop->pixels,
            .pic_w = crop->pitch, .pic_h = crop->rows,
            .block_w = width, .block_h = height,
            .block_offset_x = crop->x, .block_offset_y = crop->y,
            .blend_cm = PPA_BLEND_COLOR_MODE_ARGB8888,
        },
        .out = {
            .buffer = frame, .buffer_size = bytes,
            .pic_w = pic_w, .pic_h = pic_h,
            .block_offset_x = x, .block_offset_y = y,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
        .bg_alpha_fix_val = 255,
        .fg_alpha_update_mode = opacity == 100 ? PPA_ALPHA_NO_CHANGE : PPA_ALPHA_SCALE,
        .fg_alpha_scale_ratio = (float)opacity / 100.0f,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };

    /* Not started: the buffer is as it was. */
    if (!p4_ppa_blend_take(ready, pdMS_TO_TICKS(1000)))
        return ESP_ERR_TIMEOUT;
    esp_err_t result = ppa_do_blend(client, &config);
    if (result != ESP_OK)
    {
        p4_ppa_blend_give();
        return result;
    }
    /* Started and not finished: the PPA may still write the buffer and give
       later, so output stops as after a failed present. */
    if (!xSemaphoreTake(done, pdMS_TO_TICKS(1000)))
    {
        atomic_store(&output_failed, true);
        ESP_LOGE(TAG, "Blend did not finish; output stopped");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t p4_dsi_lcd_blend_crop(uint16_t *frame, const struct p4_dsi_overlay_crop *crop,
        unsigned width, unsigned height, unsigned x, unsigned y, unsigned opacity)
{
    return blend_into(blend, blend_ready, blended, frame, NATIVE_WIDTH, NATIVE_HEIGHT, LCD_BYTES,
            crop, width, height, x, y, opacity);
}

esp_err_t p4_dsi_lcd_blend_source(uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_overlay_crop *crop, unsigned width, unsigned height, unsigned x,
        unsigned y, unsigned opacity)
{
    return blend_into(source_blend, source_ready, source_blended, frame, pic_w, pic_h, bytes,
            crop, width, height, x, y, opacity);
}

esp_err_t p4_dsi_lcd_pad_scale(const uint32_t *small, unsigned small_w, unsigned small_h,
        const struct p4_pad_rect *r, uint32_t *strip)
{
    struct rect native = native_rect((struct rect){r->x, r->y, r->width, r->height});
    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = small,
            .pic_w = small_w, .pic_h = small_h,
            .block_w = r->width / 2, .block_h = r->height / 2,
            .block_offset_x = r->x / 2, .block_offset_y = r->y / 2,
            .srm_cm = PPA_SRM_COLOR_MODE_ARGB8888,
        },
        .out = {
            .buffer = strip,
            .buffer_size = P4_DSI_PAD_BYTES((size_t)r->width * r->height * sizeof(uint32_t)),
            .pic_w = native.w, .pic_h = native.h,
            .srm_cm = PPA_SRM_COLOR_MODE_ARGB8888,
        },
        /* As the frame scale */
        .rotation_angle = PPA_ROTATION,
        .scale_x = 2.0f,
        .scale_y = 2.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return pad_srm ? ppa_do_scale_rotate_mirror(pad_srm, &config) : ESP_ERR_INVALID_STATE;
}

#if CONFIG_PCSX_P4_OSD

/* The shown rectangle of bar 0 (top) or 1 (bottom). */
static struct rect bar_rect(int bar)
{
    return (struct rect){0, bar ? LCD_HEIGHT - bar_rows : 0, LCD_WIDTH, bar_rows};
}

/* Turns the drawn bars into native strips (the bar's native rectangle, rows
   of it top first). */
static void rotate_bars(void)
{
    for (int bar = 0; bar < 2; bar++)
    {
        struct rect shown = bar_rect(bar), strip = native_rect(shown);
        const uint16_t *from = bars + (size_t)bar * bar_rows * LCD_WIDTH;
        uint16_t *to = strips + (size_t)bar * bar_rows * LCD_WIDTH;

        for (unsigned y = 0; y < bar_rows; y++)
        {
            const uint16_t *src = from + (size_t)y * LCD_WIDTH;

            for (unsigned x = 0; x < LCD_WIDTH; x++)
            {
                struct rect n = native_rect((struct rect){x, shown.y + y, 1, 1});

                to[(size_t)(n.y - strip.y) * strip.w + n.x - strip.x] = src[x];
            }
        }
    }
    esp_cache_msync(strips, 2 * bar_rows * LCD_WIDTH * 2,
            ESP_CACHE_MSYNC_FLAG_DIR_C2M);
}

/* Blends the bars over buffer index in place: text stays opaque, the game
   shows at alpha 128. The parts of the bar strips outside the game, which
   the scale does not write, are cleared first when they hold other text.
   Returns the number started; each callback gives blended. wanted: the
   number that should start. */
static int start_blends(int index, int *wanted)
{
    uint16_t *frame = buffers[index];
    const struct geometry *geometry = &drawn[index];
    struct rect game = native_rect((struct rect){geometry->out_x, geometry->out_y,
            geometry->in_w * geometry->scale_x / SCALE_ONE,
            geometry->in_h * geometry->scale_y / SCALE_ONE});
    int started = 0;

    *wanted = 0;
    for (int bar = 0; bar < 2; bar++)
    {
        struct rect strip = native_rect(bar_rect(bar));

        if (game.x <= strip.x && game.x + game.w >= strip.x + strip.w && game.y <= strip.y
                && game.y + game.h >= strip.y + strip.h)
            continue;
        /* Black, or the same text: no older text shows through. */
        if (border_version[index] == 0 || border_version[index] == bars_version)
            continue;
        /* The rows written: those outside the game when the game covers the
           strip's columns, else all. The CPU writes whole cache lines: drop
           old copies first. */
        bool columns_in_game = game.x <= strip.x && game.x + game.w >= strip.x + strip.w;
        unsigned strip_end = strip.y + strip.h;
        struct { size_t from, to; } spans[2] = {
            {strip.y, columns_in_game ? MIN(MAX(game.y, strip.y), strip_end) : strip_end},
            {columns_in_game ? MIN(MAX(game.y + game.h, strip.y), strip_end) : strip_end,
                strip_end},
        };
        for (int i = 0; i < 2; i++)
        {
            size_t from = spans[i].from * NATIVE_WIDTH * 2 / LCD_ALIGN * LCD_ALIGN;
            size_t to = (spans[i].to * NATIVE_WIDTH * 2 + LCD_ALIGN - 1) / LCD_ALIGN * LCD_ALIGN;
            if (to > from)
                esp_cache_msync((uint8_t *)frame + from, to - from, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        }
        for (unsigned y = strip.y; y < strip_end; y++)
        {
            uint16_t *row = frame + (size_t)y * NATIVE_WIDTH;

            if (y < game.y || y >= game.y + game.h)
                memset(row + strip.x, 0, strip.w * 2);
            else
            {
                unsigned left = MIN(strip.x + strip.w, MAX(strip.x, game.x));
                unsigned right = MAX(strip.x, MIN(strip.x + strip.w, game.x + game.w));

                memset(row + strip.x, 0, (left - strip.x) * 2);
                memset(row + right, 0, (strip.x + strip.w - right) * 2);
            }
        }
        for (int i = 0; i < 2; i++)
        {
            size_t from = spans[i].from * NATIVE_WIDTH * 2 / LCD_ALIGN * LCD_ALIGN;
            size_t to = (spans[i].to * NATIVE_WIDTH * 2 + LCD_ALIGN - 1) / LCD_ALIGN * LCD_ALIGN;
            if (to > from)
                esp_cache_msync((uint8_t *)frame + from, to - from,
                        ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
        }
    }
    for (int bar = 0; bar < 2; bar++)
    {
        struct rect strip = native_rect(bar_rect(bar));
        /* Border parts that hold this text (and the pad under it) keep it:
           blending again would darken them. */
        unsigned first = 0, rows = strip.h, left = 0, columns = strip.w;
        if (border_version[index] == bars_version)
        {
            /* The strip and the game picture, in native pixels */
            unsigned x0 = game.x > strip.x ? game.x : strip.x;
            unsigned x1 = game.x + game.w < strip.x + strip.w ? game.x + game.w
                    : strip.x + strip.w;
            unsigned y0 = game.y > strip.y ? game.y : strip.y;
            unsigned y1 = game.y + game.h < strip.y + strip.h ? game.y + game.h
                    : strip.y + strip.h;
            if (x0 >= x1 || y0 >= y1)
                continue;
            left = x0 - strip.x;
            columns = x1 - x0;
            first = y0 - strip.y;
            rows = y1 - y0;
        }
        ++*wanted;
        const ppa_blend_oper_config_t config = {
            .in_bg = {
                .buffer = strips + (size_t)bar * bar_rows * LCD_WIDTH,
                .pic_w = strip.w,
                .pic_h = strip.h,
                .block_w = columns,
                .block_h = rows,
                .block_offset_x = left,
                .block_offset_y = first,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            .in_fg = {
                .buffer = frame,
                .pic_w = NATIVE_WIDTH,
                .pic_h = NATIVE_HEIGHT,
                .block_w = columns,
                .block_h = rows,
                .block_offset_x = strip.x + left,
                .block_offset_y = strip.y + first,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            /* In place: the driver syncs the same window for both. */
            .out = {
                .buffer = frame,
                .buffer_size = LCD_BYTES,
                .pic_w = NATIVE_WIDTH,
                .pic_h = NATIVE_HEIGHT,
                .block_offset_x = strip.x + left,
                .block_offset_y = strip.y + first,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            .bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
            .bg_alpha_fix_val = 255,
            .fg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
            .fg_alpha_fix_val = 128,
            /* Text pixels (red above 0) are taken as they are. */
            .bg_ck_en = true,
            .bg_ck_rgb_low_thres = { .r = 1 },
            .bg_ck_rgb_high_thres = { .r = 255, .g = 255, .b = 255 },
            .mode = PPA_TRANS_MODE_NON_BLOCKING,
        };
        if (!p4_ppa_blend_take(blend_ready, pdMS_TO_TICKS(1000)))
        {
            ESP_LOGE(TAG, "Status blend failed: engine busy");
            break;
        }
        esp_err_t result = ppa_do_blend(blend, &config);
        if (result != ESP_OK)
        {
            p4_ppa_blend_give();
            ESP_LOGE(TAG, "Status blend failed: %s", esp_err_to_name(result));
            break;
        }
        started++;
    }
    return started;
}

/* Waits for completion callbacks before the buffer is presented. */
static void join_blends(int n)
{
    while (n--)
        ESP_ERROR_CHECK(xSemaphoreTake(blended, pdMS_TO_TICKS(1000)) == pdTRUE
                ? ESP_OK : ESP_ERR_TIMEOUT);
}
#endif

/* Clears a native rectangle of buffer index with the PPA. */
static esp_err_t fill_black(int index, struct rect r)
{
    const ppa_fill_oper_config_t config = {
        .out = {
            .buffer = buffers[index], .buffer_size = LCD_BYTES,
            .pic_w = NATIVE_WIDTH, .pic_h = NATIVE_HEIGHT,
            .block_offset_x = r.x, .block_offset_y = r.y,
            .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
        },
        .fill_block_w = r.w, .fill_block_h = r.h,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };

    if (!p4_ppa_blend_take(blend_ready, pdMS_TO_TICKS(1000)))
        return ESP_ERR_TIMEOUT;
    esp_err_t result = ppa_do_fill(fill, &config);
    if (result != ESP_OK)
    {
        p4_ppa_blend_give();
        return result;
    }
    /* Started and not finished: output stops, as for blends. */
    if (!xSemaphoreTake(blended, pdMS_TO_TICKS(1000)))
    {
        atomic_store(&output_failed, true);
        ESP_LOGE(TAG, "Fill did not finish; output stopped");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* The rows an odd field leaves: the first game row (above the field) and
   the last (half of the last line, off the panel). Stops at the first
   failure: the buffer must not be shown then. */
static esp_err_t clear_field_edges(int index)
{
    const struct geometry *g = &drawn[index];
    unsigned w = g->in_w * g->scale_x / SCALE_ONE, h = g->in_h * g->scale_y / SCALE_ONE;
    esp_err_t result = ESP_OK;

    for (int edge = 0; edge < 2 && result == ESP_OK; edge++)
        result = fill_black(index, native_rect((struct rect){g->out_x,
                g->out_y + (edge ? h - 1 : 0), w, 1}));
    if (result != ESP_OK)
        ESP_LOGE(TAG, "Field edge clear failed: %s", esp_err_to_name(result));
    return result;
}

/* The game picture of buffer index in shown pixels */
static struct rect shown_game(int index)
{
    const struct geometry *geometry = &drawn[index];

    return (struct rect){geometry->out_x, geometry->out_y,
            geometry->in_w * geometry->scale_x / SCALE_ONE,
            geometry->in_h * geometry->scale_y / SCALE_ONE};
}

/* The game picture of buffer index in native pixels */
static struct rect game_rect(int index)
{
    return native_rect(shown_game(index));
}

/* Clears buffer index outside its game picture. */
static void clear_borders(int index)
{
    uint16_t *frame = buffers[index];
    struct rect game = game_rect(index);

    /* The CPU writes whole cache lines: drop old copies first. */
    esp_cache_msync(frame, LCD_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    for (unsigned y = 0; y < NATIVE_HEIGHT; y++)
    {
        uint16_t *row = frame + (size_t)y * NATIVE_WIDTH;

        if (y < game.y || y >= game.y + game.h)
            memset(row, 0, NATIVE_WIDTH * 2);
        else
        {
            memset(row, 0, game.x * 2);
            memset(row + game.x + game.w, 0, (NATIVE_WIDTH - game.x - game.w) * 2);
        }
    }
    esp_cache_msync(frame, LCD_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
#if CONFIG_PCSX_P4_OSD
    border_version[index] = 0;
#endif
}

/* The pad over the scaled picture of buffer index, then the menu layer.
   Borders are drawn again only when the pad, its opacity or the bar text
   changed; the game picture each time. A menu picture scaled without the
   layer gets no pad: a pad change since then draws the menu again. A
   failed pad blend turns the pad off. False: the buffer is not to be shown
   (the menu layer failed). */
#if LAYER_BANDED
static void layer_band(unsigned y0, struct rect band);
#endif

static bool pad_compose(int index)
{
    uint32_t state = p4_dsi_touch_read();
    unsigned opacity = p4_dsi_pad_opacity();
    bool visible = (state & P4_VIRTUAL_PAD_VISIBLE) && (!menu_buffer[index] || layered[index]);
    struct rect game = game_rect(index);
    bool reuse = visible && pad_borders[index] && pad_state[index] == state &&
            pad_opacity[index] == opacity;

#if CONFIG_PCSX_P4_OSD
    /* The bars would clear their border parts and the pad in them. */
    if (border_version[index] != 0 && border_version[index] != bars_version)
        reuse = false;
#endif
    if ((pad_borders[index] || visible) && !reuse)
        clear_borders(index);
    pad_borders[index] = visible;
    if (visible)
    {
        esp_err_t result = ESP_OK;
        if (!pad_in_source[index])
            result = p4_dsi_pad_draw(buffers[index], state, opacity,
                    reuse ? game.x : 0, reuse ? game.x + game.w : NATIVE_WIDTH,
                    reuse ? game.y : 0, reuse ? game.y + game.h : NATIVE_HEIGHT);
        /* The game part came with the scale: the borders beside it only
           (shown left and right), after a change */
        else if (!reuse)
        {
            struct rect shown = shown_game(index);
            struct rect sides[2] = {
                native_rect((struct rect){0, 0, shown.x, LCD_HEIGHT}),
                native_rect((struct rect){shown.x + shown.w, 0, LCD_WIDTH - shown.x - shown.w,
                        LCD_HEIGHT}),
            };
            for (int i = 0; i < 2 && result == ESP_OK; i++)
                result = p4_dsi_pad_draw(buffers[index], state, opacity, sides[i].x,
                        sides[i].x + sides[i].w, sides[i].y, sides[i].y + sides[i].h);
        }
        if (atomic_load(&output_failed))
            return false;
        if (result != ESP_OK)
        {
            pad_opacity[index] = 0;
            p4_dsi_touch_set_enabled(false);
            ESP_LOGW(TAG, "Virtual pad disabled: %s; needs %u KiB, PSRAM free %u KiB, "
                    "largest %u KiB", esp_err_to_name(result), (unsigned)(p4_dsi_pad_bytes() / 1024),
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                    (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
        }
        else
        {
            pad_state[index] = state;
            pad_opacity[index] = opacity;
        }
    }
    if (layered[index])
    {
#if LAYER_BANDED
        esp_err_t result = ESP_OK;
        for (unsigned y0 = 0; y0 < LCD_HEIGHT && result == ESP_OK; y0 += LAYER_ROWS)
        {
            struct rect band = native_rect((struct rect){0, y0, LCD_WIDTH, LAYER_ROWS});
            const struct p4_dsi_overlay_crop crop = {layer_native, band.w, band.h, 0, 0};

            layer_band(y0, band);
            result = p4_dsi_lcd_blend_crop(buffers[index], &crop, band.w, band.h, band.x,
                    band.y, 100);
        }
#else
        const struct p4_dsi_overlay_crop crop = {layer_native, NATIVE_WIDTH, NATIVE_HEIGHT, 0, 0};
        esp_err_t result = p4_dsi_lcd_blend_crop(buffers[index], &crop, NATIVE_WIDTH,
                NATIVE_HEIGHT, 0, 0, 100);
#endif
        if (result != ESP_OK && !atomic_load(&output_failed))
        {
            /* Not started: show the menu again from its picture. */
            ESP_LOGE(TAG, "Menu layer blend failed: %s; virtual pad off",
                    esp_err_to_name(result));
            atomic_store(&layer_broken, true);
            p4_dsi_touch_set_enabled(false);
            return false;
        }
    }
    return true;
}

static esp_err_t start_scale(const void *pixels, unsigned width, unsigned height,
        size_t pitch, int source_index, uint32_t frame, unsigned field);

/* Draws the menu again for a pad change without a new menu picture: from
   the kept background under the layer while the pad shows, else from the
   kept picture. Skipped while the console task holds the scale token. */
static void menu_redraw(void)
{
    unsigned revision = atomic_load(&pad_revision);

    if (!atomic_load(&menu_mode) || revision == pad_drawn || atomic_load(&output_failed))
        return;
    if (xSemaphoreTake(scale_idle, 0) != pdTRUE)
        return;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (picture_valid)
    {
        bool under = layer_cached && !atomic_load(&layer_broken)
                && (p4_dsi_touch_read() & P4_VIRTUAL_PAD_VISIBLE);
        scale_layered = under;
        result = start_scale(under ? background_cached : picture_cached, p4_ui_width(),
                p4_ui_height(), p4_ui_width() * 2, MENU_SOURCE, NO_FRAME, 0);
        scale_layered = false;
    }
    if (result != ESP_OK)
        xSemaphoreGive(scale_idle);
    /* Without a free buffer, the next pass tries again. */
    if (result != ESP_ERR_NOT_FOUND)
        pad_drawn = revision;
}

void p4_dsi_lcd_pad_changed(void)
{
    atomic_fetch_add(&pad_revision, 1);
    p4_lcd_workers_wake();
}

/* Copies the shown picture of buffer index into pixels, LCD_WIDTH x
   LCD_HEIGHT rows top first. */
static void copy_shown(uint8_t *pixels, int index)
{
    const uint16_t *frame = buffers[index];
    uint16_t *out = (uint16_t *)pixels;

    for (unsigned y = 0; y < LCD_HEIGHT; y++)
        for (unsigned x = 0; x < LCD_WIDTH; x++)
            out[y * LCD_WIDTH + x] = frame[native_index(x, y)];
}

/* One pass of the LCD task: presents the scaled buffer and serves a
   capture. The emulator never waits for the panel. With the overlay, the
   bars are blended into every frame; new text waits for the next frame. */
static void serve(void)
{
#if CONFIG_PCSX_P4_OSD
    if (p4_osd_update(sent_frames))
    {
        p4_osd_draw(bars, bars + (size_t)bar_rows * LCD_WIDTH);
        rotate_bars();
        bars_version++;
    }
#endif
    int index = -1;
    struct screenshot *capture;

    portENTER_CRITICAL(&lock);
    /* After a failed present that buffer may be scanned: it stays as it is. */
    if (output == OUTPUT_READY && !atomic_load(&output_failed) && held < 0)
        index = next;
    capture = capture_request;
    capture_request = NULL;
    portEXIT_CRITICAL(&lock);

    /* After a blend that did not finish, nothing more is written or shown. */
    if (index >= 0)
    {
        /* Edges not cleared: the frame is not shown (as a refused layer). */
        bool shown = !field_shifted[index] || clear_field_edges(index) == ESP_OK;
        shown = atomic_load(&output_failed) || (shown && pad_compose(index));
        if (atomic_load(&output_failed))
            index = -1;
        else if (!shown)
        {
            /* Not presented: the next frame or the menu redraw writes it. */
            portENTER_CRITICAL(&lock);
            output = OUTPUT_FREE;
            portEXIT_CRITICAL(&lock);
            atomic_fetch_add(&pad_revision, 1);
            index = -1;
        }
    }
    if (index >= 0)
    {
#if CONFIG_PCSX_P4_OSD
        int wanted, blends = start_blends(index, &wanted);

        join_blends(blends);
        border_version[index] = blends == wanted ? bars_version : BORDER_UNKNOWN;
        bars_missing = blends < wanted;
#endif
        esp_err_t result = present(index);

        portENTER_CRITICAL(&lock);
        if (result == ESP_OK)
        {
            last_submitted = index;
            next = (next + 1) % LCD_BUFFERS;
            output = OUTPUT_FREE;
        }
        else
            atomic_store(&output_failed, true);
        portEXIT_CRITICAL(&lock);
        /* Sent here: submitted, with a refresh after it. */
        if (result == ESP_OK)
        {
            sent_frames++;
            if (lcd_frame[index] != NO_FRAME)
                pcsx_profile_output(PCSX_PROFILE_OUT_SENT_AGE,
                        pcsx_profile_output_age(lcd_frame[index]));
        }
        else
            ESP_LOGE(TAG, "Present failed: %s; output stopped", esp_err_to_name(result));
    }
    if (capture)
    {
        int from = last_submitted;
        esp_err_t taken = from < 0 || atomic_load(&output_failed) ? ESP_ERR_INVALID_STATE : ESP_OK;
#if CONFIG_PCSX_P4_OSD
        if (taken == ESP_OK && bars_missing)
            taken = ESP_ERR_INVALID_STATE;
#endif
        /* The PPA wrote this picture; nothing writes a submitted buffer. */
        if (taken == ESP_OK)
            taken = p4_cache_settle(buffers[from], LCD_BYTES);
        if (taken == ESP_OK && capture->pixels)
            copy_shown(capture->pixels, from);
        else if (taken == ESP_OK)
        {
            portENTER_CRITICAL(&lock);
            if (held < 0)
                held = from;
            else
                taken = ESP_ERR_INVALID_STATE;
            portEXIT_CRITICAL(&lock);
        }
        capture->result = taken;
        xSemaphoreGive(capture->done);
    }
    if (index >= 0 && output_task)
        xTaskNotifyGive(output_task);
    menu_redraw();
}

/* Fits one axis to the panel. A larger source shrinks, and its edges are
   cropped to the scale step. A smaller one grows only when stretch is set;
   otherwise it is centered. */
static void fit(unsigned size, unsigned panel_size, bool stretch,
        uint16_t *in_offset, uint16_t *in_size, uint16_t *out_offset, uint16_t *scale)
{
    unsigned factor = SCALE_ONE;
    unsigned used = size;

    if (size > panel_size || (stretch && size < panel_size))
        factor = (panel_size * SCALE_ONE + size / 2) / size;
    if (factor < 1)
        factor = 1;
    if (used * factor / SCALE_ONE > panel_size)
        used = panel_size * SCALE_ONE / factor;

    *in_offset = (size - used) / 2;
    *in_size = used;
    *out_offset = (panel_size - used * factor / SCALE_ONE) / 2;
    *scale = factor;
}

void p4_lcd_panel(struct pcsx_panel *info)
{
    *info = (struct pcsx_panel){
        .width = LCD_WIDTH,
        .height = LCD_HEIGHT,
        .rotation = ROTATION,
        .format = PCSX_PANEL_RGB565,
        .align = LCD_ALIGN,
        .scanout = true,
    };
}

/* Source buffers hold converted frames or a menu picture. */
static void source_size(unsigned *width, unsigned *height)
{
#if CONFIG_PCSX_P4_SOURCE_BUFFER_PANEL
    pcsx_frame_max(LCD_WIDTH, width, height);
#elif CONFIG_PCSX_P4_SOURCE_BUFFER_CUSTOM
    *width = CONFIG_PCSX_P4_SOURCE_BUFFER_WIDTH;
    *height = CONFIG_PCSX_P4_SOURCE_BUFFER_HEIGHT;
#else
    *width = 640;
    *height = 512;
#endif
}

static size_t source_bytes(void)
{
    unsigned width, height;

    source_size(&width, &height);
    return (size_t)width * height * 2;
}

/* Allocated to whole LCD_ALIGN blocks: conversions write back and drop
   cache lines up to the 64-byte boundary after the last row. */
static size_t source_alloc_bytes(void)
{
    return (source_bytes() + LCD_ALIGN - 1) & ~(size_t)(LCD_ALIGN - 1);
}

/* A frame larger than the source buffers is not shown; each new size is
   logged with the count so far. */
static bool too_large(unsigned width, unsigned height)
{
    static atomic_uint count, last;
    unsigned source_w, source_h;

    if ((size_t)width * height * 2 <= source_bytes())
        return false;
    source_size(&source_w, &source_h);
    atomic_fetch_add(&count, 1);
    if (atomic_exchange(&last, width << 16 | height) != (width << 16 | height))
        ESP_LOGW(TAG, "Frame %ux%u larger than the source buffers (%ux%u): not shown, %u so far",
                width, height, source_w, source_h, atomic_load(&count));
    return true;
}

bool p4_lcd_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    if (!p4_lcd_workers_task() || !width || !height || too_large(width, height))
        return false;
    /* Keep partial core updates intact and finish PPA reads before reuse. */
    acquire_scale();
    xSemaphoreGive(scale_idle);
    *pixels = sources[0];
    *pitch = width * 2;
    return true;
}

/* Starts a scale into the next buffer; the caller holds the idle token.
   ESP_ERR_NOT_FOUND leaves the token with the caller. Field 1 (odd display
   rows) of a frame shown at two panel rows per line goes one row lower: its
   last line is left out. */
static esp_err_t start_scale(const void *pixels, unsigned width, unsigned height,
        size_t pitch, int source_index, uint32_t frame, unsigned field)
{
    struct geometry geometry = {0};
    bool frontend = source_index == -1, menu_picture = source_index == MENU_SOURCE;
    int index = -1;

    if (atomic_load(&menu_mode) && !menu_picture)
        return MENU_DROP;

    /* Games fill the 4:3 area of the panel, menu pictures the whole panel.
       The width scales in 1/16 steps, allowing cropped edges or side
       borders; 240 lines take a whole number of panel rows where the area
       height is a multiple of 240, else the height scales as the width. */
    struct pcsx_panel info;
    unsigned area_x = 0, area_y = 0, area_w = LCD_WIDTH, area_h = LCD_HEIGHT;
    p4_lcd_panel(&info);
    if (!menu_picture)
        pcsx_panel_game_area(&info, &area_x, &area_y, &area_w, &area_h);
    bool whole_rows = area_h % 240 == 0;
    unsigned rows = whole_rows && area_h / 240 ? area_h / 240 : 1;
    fit(width, area_w, true, &geometry.in_x, &geometry.in_w, &geometry.out_x,
            &geometry.scale_x);
    fit(height, area_h / rows, !whole_rows, &geometry.in_y, &geometry.in_h, &geometry.out_y,
            &geometry.scale_y);
    geometry.out_x += area_x;
    geometry.out_y = geometry.out_y * rows + area_y;
    geometry.scale_y *= rows;

    portENTER_CRITICAL(&lock);
    if (output == OUTPUT_FREE && !atomic_load(&output_failed))
    {
        index = next;
        output = OUTPUT_WRITING;
        layered[index] = menu_picture && scale_layered;
        menu_buffer[index] = menu_picture;
        field_shifted[index] = field && rows == 2 && geometry.scale_y == 2 * SCALE_ONE;
    }
    portEXIT_CRITICAL(&lock);
    if (index < 0)
        return ESP_ERR_NOT_FOUND;

    uint16_t *buffer = buffers[index];
    esp_err_t result = ESP_OK;
    int64_t start = esp_timer_get_time();
    if (memcmp(&drawn[index], &geometry, sizeof(geometry)) != 0)
    {
        memset(buffer, 0, LCD_BYTES);
        result = esp_cache_msync(buffer, LCD_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        drawn[index] = geometry;
        pad_borders[index] = false;
#if CONFIG_PCSX_P4_OSD
        border_version[index] = 0;
#endif
        if (frontend)
            pcsx_profile_record(PCSX_PROFILE_COPY, esp_timer_get_time() - start);
    }

    /* drawn keeps the field's place: both fields have the same borders. */
    struct geometry scaled = geometry;
    if (field_shifted[index])
    {
        scaled.out_y++;
        scaled.in_h--;
    }
    /* The pad over the game is blended into a converted source frame at its
       size, then scaled with it; the LCD task draws only the borders. */
    pad_in_source[index] = false;
    uint32_t pad = p4_dsi_touch_read();
    if (result == ESP_OK && source_index >= 0 && (pad & P4_VIRTUAL_PAD_VISIBLE))
    {
        const struct p4_dsi_pad_map map = {scaled.in_x, scaled.in_y, scaled.in_w, scaled.in_h,
            scaled.out_x, scaled.out_y, scaled.scale_x, scaled.scale_y};
        esp_err_t blended_pad = p4_dsi_pad_source((uint16_t *)pixels, pitch / 2, height,
                source_alloc_bytes(), &map, pad, p4_dsi_pad_opacity());
        if (blended_pad == ESP_OK)
            pad_in_source[index] = true;
        else if (!atomic_load(&output_failed))
        {
            p4_dsi_touch_set_enabled(false);
            ESP_LOGW(TAG, "Virtual pad disabled: %s", esp_err_to_name(blended_pad));
        }
    }
    struct rect out = native_rect((struct rect){scaled.out_x, scaled.out_y,
            scaled.in_w * scaled.scale_x / SCALE_ONE,
            scaled.in_h * scaled.scale_y / SCALE_ONE});
    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = pixels,
            .pic_w = pitch / 2,
            .pic_h = height,
            .block_w = scaled.in_w,
            .block_h = scaled.in_h,
            .block_offset_x = scaled.in_x,
            .block_offset_y = scaled.in_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = buffer,
            .buffer_size = LCD_BYTES,
            .pic_w = NATIVE_WIDTH,
            .pic_h = NATIVE_HEIGHT,
            .block_offset_x = out.x,
            .block_offset_y = out.y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        /* Counterclockwise: shown x runs up the native buffer at 90. */
        .rotation_angle = PPA_ROTATION,
        .scale_x = (float)geometry.scale_x / SCALE_ONE,
        .scale_y = (float)geometry.scale_y / SCALE_ONE,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };
    if (result == ESP_OK)
    {
        job.target = index;
        job.source = source_index;
        job.frame = frame;
        /* The scale can end and the next one start before the call returns. */
        int64_t submit_start = esp_timer_get_time();
        job.start_us = submit_start;
        result = ppa_do_scale_rotate_mirror(ppa, &config);
        uint32_t submit_us = esp_timer_get_time() - submit_start;
        if (frontend)
            pcsx_profile_record(PCSX_PROFILE_SCALE_SUBMIT, submit_us);
        else if (!menu_picture)
            pcsx_profile_output(PCSX_PROFILE_OUT_SUBMIT, submit_us);
    }
    if (result != ESP_OK)
    {
        portENTER_CRITICAL(&lock);
        output = OUTPUT_FREE;
        memset(&drawn[index], 0xff, sizeof(drawn[index]));
        portEXIT_CRITICAL(&lock);
        ESP_LOGE(TAG, "Frame %ux%u scale failed: %s", width, height, esp_err_to_name(result));
    }
    return result;
}

esp_err_t p4_lcd_present(const void *pixels, unsigned width, unsigned height,
        size_t pitch)
{
    if (!p4_lcd_workers_task() || !width || !height || pitch % 2 || pitch / 2 < width)
        return ESP_ERR_INVALID_ARG;

    /* One scale runs at a time. */
    acquire_scale();
    esp_err_t result = start_scale(pixels, width, height, pitch, -1, NO_FRAME, 0);
    if (result != ESP_OK)
    {
        xSemaphoreGive(scale_idle);
        return result == ESP_ERR_NOT_FOUND || result == MENU_DROP ? ESP_OK : result;
    }

    /* The core may reuse its own buffer at once, so wait for that scale. */
    if (pixels != sources[0])
    {
        acquire_scale();
        xSemaphoreGive(scale_idle);
    }
    return ESP_OK;
}

void *p4_lcd_task(void)
{
    return p4_lcd_workers_task();
}

void p4_lcd_gpu_wait_begin(void)
{
    p4_lcd_workers_gpu_wait_begin();
}

void p4_lcd_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset)
{
    p4_lcd_workers_gpu_wait(wait_us, gpu_task, reset);
}

int p4_lcd_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    if (!output_task || !width || !height || too_large(width, height))
        return -1;
    for (;;)
    {
        bool dropped;
        portENTER_CRITICAL(&lock);
        int index = p4_frames_acquire(&frames, OUTPUT_DROPS, &dropped);
        portEXIT_CRITICAL(&lock);
        if (index >= 0)
        {
            if (dropped)
                pcsx_profile_output(PCSX_PROFILE_OUT_DROP, 1);
            *pixels = sources[index];
            *pitch = width * 2;
            return index;
        }
        xSemaphoreTake(frame_freed, portMAX_DELAY);
    }
}

#if CONFIG_PCSX_GPU_THREAD_VOUT
/* Takes the scale token before consuming a ready frame. The done callback
   releases it after the driver frees the engine. */
static bool start_ready(void)
{
    if (xSemaphoreTake(scale_idle, 0) != pdTRUE)
        return false;
    esp_err_t result;
    do
    {
        struct source_info info = {0};
        portENTER_CRITICAL(&lock);
        int index = p4_frames_take(&frames);
        if (index >= 0)
            info = source_info[index];
        portEXIT_CRITICAL(&lock);
        result = index < 0 ? ESP_ERR_NOT_FOUND
                : start_scale(sources[index], info.width, info.height, info.pitch, index,
                        info.frame, info.field);
        if (result == ESP_OK)
            return true;
        if (index >= 0)
        {
            portENTER_CRITICAL(&lock);
            if (result == ESP_ERR_NOT_FOUND)
                p4_frames_untake(&frames, index);
            else
                p4_frames_release(&frames, index);
            portEXIT_CRITICAL(&lock);
            if (result != ESP_ERR_NOT_FOUND)
                xSemaphoreGive(frame_freed);
        }
        /* While the menu shows, every waiting frame goes. */
    } while (result == MENU_DROP);
    xSemaphoreGive(scale_idle);
    return false;
}

/* Starts the scales the GPU thread could not. Woken by new frames, finished
   scales and presented buffers. */
static void output_main(void *arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        start_ready();
    }
}
#endif

void p4_lcd_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field)
{
    portENTER_CRITICAL(&lock);
    source_info[index] = (struct source_info){width, height, pitch, frame, field};
    p4_frames_ready(&frames, index);
    portEXIT_CRITICAL(&lock);
#if CONFIG_PCSX_GPU_THREAD_VOUT
    /* Avoid the CPU0 handoff when the scale can start now. */
    if (start_ready())
        return;
#endif
    xTaskNotifyGive(output_task);
}

/* Copies the shown picture as presented into pixels (shown size). With pixels
   NULL it holds the shown buffer instead (held): no present until
   release_held(). */
static esp_err_t capture_into(uint8_t *pixels)
{
    if (!p4_lcd_workers_task())
        return ESP_ERR_INVALID_STATE;
    struct screenshot capture = {
        .pixels = pixels,
        .done = xSemaphoreCreateBinary(),
    };

    if (!capture.done)
        return ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&lock);
    bool queued = capture_request == NULL;
    if (queued)
        capture_request = &capture;
    portEXIT_CRITICAL(&lock);
    if (queued)
    {
        p4_lcd_workers_wake();
        xSemaphoreTake(capture.done, portMAX_DELAY);
    }
    else
        capture.result = ESP_ERR_INVALID_STATE;
    vSemaphoreDelete(capture.done);
    return capture.result;
}

/* Ends a hold: the waiting picture is presented. */
static void release_held(void)
{
    portENTER_CRITICAL(&lock);
    held = -1;
    portEXIT_CRITICAL(&lock);
    p4_lcd_workers_wake();
}

/* One shown row of the held buffer */
static void held_row(void *context, unsigned y, uint8_t *out)
{
    const uint16_t *frame = buffers[held];
    uint16_t *pixels = (uint16_t *)out;

    (void)context;
    for (unsigned x = 0; x < LCD_WIDTH; x++)
        pixels[x] = frame[native_index(x, y)];
}

/* Copies the shown picture into a new PSRAM buffer. */
static esp_err_t capture_screen(uint8_t **pixels)
{
    uint8_t *buffer = heap_caps_malloc(LCD_BYTES, MALLOC_CAP_SPIRAM);

    if (!buffer)
        return ESP_ERR_NO_MEM;
    esp_err_t result = capture_into(buffer);
    if (result == ESP_OK)
        *pixels = buffer;
    else
        free(buffer);
    return result;
}

static unsigned ui_scale(void)
{
    struct pcsx_panel info;

    p4_lcd_panel(&info);
    return pcsx_panel_ui_scale(&info);
}

esp_err_t p4_lcd_menu_open(uint16_t *saved)
{
    uint8_t *pixels;

    atomic_store(&menu_mode, true);
    /* The output task drops the converted frames that wait. */
    if (output_task)
        xTaskNotifyGive(output_task);
    esp_err_t result = capture_screen(&pixels);
    if (result == ESP_OK)
    {
        p4_ui_shrink(saved, (const uint16_t *)pixels, ui_scale());
        free(pixels);
    }
    return result;
}

uint32_t *p4_lcd_menu_layer(uint16_t **background)
{
    size_t bytes = (size_t)p4_ui_width() * p4_ui_height() * 2;

    *background = NULL;
    if (!p4_dsi_touch_available() || layers_failed)
        return NULL;
    /* Allocated once the pad shows; kept after that. */
    if (!menu_layer && !(p4_dsi_touch_read() & P4_VIRTUAL_PAD_VISIBLE))
        return NULL;
    if (!menu_layer)
    {
        menu_layer = heap_caps_malloc(bytes * 2, MALLOC_CAP_SPIRAM);
        menu_background = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
        background_cached = heap_caps_aligned_calloc(LCD_ALIGN, 1, bytes, MALLOC_CAP_SPIRAM);
#if LAYER_BANDED
        layer_native = heap_caps_aligned_calloc(LCD_ALIGN, 1, (size_t)LCD_WIDTH * LAYER_ROWS * 4,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        layer_ui = heap_caps_malloc(bytes * 2, MALLOC_CAP_SPIRAM);
        bool layer_ui_ready = layer_ui != NULL;
#else
        layer_native = heap_caps_aligned_calloc(LCD_ALIGN, 1, LCD_BYTES * 2,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        bool layer_ui_ready = true;
#endif
        if (!menu_layer || !menu_background || !background_cached || !layer_native
                || !layer_ui_ready)
        {
            /* The menu then covers the pad: the pad turns off. */
            heap_caps_free(menu_layer);
            heap_caps_free(menu_background);
            heap_caps_free(background_cached);
            heap_caps_free(layer_native);
#if LAYER_BANDED
            heap_caps_free(layer_ui);
            layer_ui = NULL;
#endif
            menu_layer = layer_native = NULL;
            menu_background = background_cached = NULL;
            layers_failed = true;
            ESP_LOGW(TAG, "Menu layers: no memory; virtual pad off; PSRAM free %u KiB, "
                    "largest %u KiB",
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                    (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
            p4_dsi_touch_set_enabled(false);
            return NULL;
        }
    }
    *background = menu_background;
    return menu_layer;
}

#if LAYER_BANDED
/* The copy at the UI size; each blend turns it band by band. */
static void turn_layer(void)
{
    memcpy(layer_ui, menu_layer, (size_t)p4_ui_width() * p4_ui_height() * 4);
}

/* The shown rows [y0, y0 + LAYER_ROWS) of the layer in the native band
   buffer, as band (its native rectangle) */
static void layer_band(unsigned y0, struct rect band)
{
    unsigned width = p4_ui_width(), height = p4_ui_height(), scale = ui_scale();

    for (unsigned y = y0; y < y0 + LAYER_ROWS; y++)
        for (unsigned x = 0; x < LCD_WIDTH; x++)
        {
            struct rect n = native_rect((struct rect){x, y, 1, 1});
            unsigned ux = x / scale, uy = y / scale;

            layer_native[(size_t)(n.y - band.y) * band.w + n.x - band.x] =
                    ux < width && uy < height ? layer_ui[uy * width + ux] : 0;
        }
}
#else
/* The menu layer at the UI scale, turned into the native buffer */
static void turn_layer(void)
{
    unsigned width = p4_ui_width(), height = p4_ui_height(), scale = ui_scale();

    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++)
        {
            uint32_t color = menu_layer[y * width + x];

            for (unsigned dy = 0; dy < scale; dy++)
                for (unsigned dx = 0; dx < scale; dx++)
                    layer_native[native_index(x * scale + dx, y * scale + dy)] = color;
        }
}
#endif

/* Shows a menu picture; with layers, keeps copies for pad redraws and,
   while the pad shows, scales the background to get the layer above it. */
static esp_err_t menu_show(const uint16_t *picture, bool layers)
{
    size_t bytes = (size_t)p4_ui_width() * p4_ui_height() * 2;
    esp_err_t result;

    if (!p4_lcd_workers_task())
        return ESP_ERR_INVALID_STATE;
    acquire_scale();
    /* The next buffer frees once the LCD task presents the one before; after
       a failed present it never does. The copies change only then: the LCD
       task no longer blends the old layer. */
    for (;;)
    {
        portENTER_CRITICAL(&lock);
        bool writable = output == OUTPUT_FREE;
        portEXIT_CRITICAL(&lock);
        if (writable || atomic_load(&output_failed))
            break;
        vTaskDelay(1);
    }
    /* The PPA may still read the copies. */
    if (atomic_load(&output_failed))
    {
        xSemaphoreGive(scale_idle);
        return ESP_ERR_INVALID_STATE;
    }
    layer_cached = layers && menu_layer;
    if (layer_cached)
    {
        turn_layer();
        memcpy(background_cached, menu_background, bytes);
    }
    picture_valid = false;
    if (!picture_cached && menu_layer)
        picture_cached = heap_caps_aligned_calloc(LCD_ALIGN, 1, bytes, MALLOC_CAP_SPIRAM);
    if (picture_cached && layers)
    {
        memcpy(picture_cached, picture, bytes);
        picture_valid = true;
    }
    /* The revision before the touch snapshot: a change after it is drawn
       again by the LCD task. */
    pad_drawn = atomic_load(&pad_revision);
    scale_layered = layer_cached && !atomic_load(&layer_broken)
            && (p4_dsi_touch_read() & P4_VIRTUAL_PAD_VISIBLE);
    while ((result = start_scale(scale_layered ? background_cached : picture, p4_ui_width(),
            p4_ui_height(), p4_ui_width() * 2, MENU_SOURCE, NO_FRAME, 0)) == ESP_ERR_NOT_FOUND)
    {
        if (atomic_load(&output_failed))
        {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        vTaskDelay(1);
    }
    scale_layered = false;
    if (result == ESP_OK)
        /* The caller draws the next picture into the same buffer. */
        acquire_scale();
    xSemaphoreGive(scale_idle);
    return result;
}

esp_err_t p4_lcd_menu_present(const uint16_t *picture)
{
    return menu_show(picture, true);
}

void p4_lcd_menu_close(const uint16_t *saved)
{
    menu_show(saved, false);
    atomic_store(&menu_mode, false);
}

esp_err_t p4_lcd_screenshot(bool deflate)
{
    uint8_t *pixels;
    esp_err_t result = capture_screen(&pixels);

    if (result == ESP_OK)
    {
        p4_screen_send(pixels, LCD_WIDTH, LCD_HEIGHT, deflate);
        free(pixels);
        return ESP_OK;
    }
    if (result != ESP_ERR_NO_MEM)
        return result;
    /* No free block of a whole picture (the virtual pad and the menu layers
       take PSRAM): the shown buffer is sent in place, as is. The panel keeps
       that picture until the transfer ends. */
    ESP_LOGW(TAG, "Screenshot in place: PSRAM free %u KiB, largest %u KiB",
            (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
            (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
    result = capture_into(NULL);
    if (result == ESP_OK)
    {
        if (!p4_screen_send_rows(held_row, NULL, LCD_WIDTH, LCD_HEIGHT))
            result = ESP_ERR_NO_MEM;
        release_held();
    }
    return result;
}

esp_err_t p4_lcd_screen_crc(void)
{
    uint8_t *pixels;
    esp_err_t result = capture_screen(&pixels);

    if (result == ESP_OK)
    {
        /* The rows between the status bars */
        ESP_LOGI(TAG, "SCREENCRC lcd=%08lx game=%08lx rows=%u-%u",
                (unsigned long)esp_rom_crc32_le(0, pixels, LCD_BYTES),
                (unsigned long)p4_rgb_crc((const uint16_t *)pixels, LCD_WIDTH,
                        P4_OSD_ROWS * ui_scale(), LCD_HEIGHT - P4_OSD_ROWS * ui_scale()),
                P4_OSD_ROWS * ui_scale(), LCD_HEIGHT - P4_OSD_ROWS * ui_scale() - 1);
        free(pixels);
    }
    return result;
}

static esp_err_t dsi_init(void)
{
    const esp_ldo_channel_config_t power = {
        .chan_id = DSI_LDO_CHANNEL,
        .voltage_mv = DSI_LDO_MV,
    };
    const esp_lcd_dsi_bus_config_t bus = {
        .bus_id = 0,
        .num_data_lanes = 2,
        /* IDF selects the PHY reference clock for the chip revision. */
        .phy_clk_src = 0,
        .lane_bit_rate_mbps = p4_dsi_panel.lane_mbps,
    };
    const esp_lcd_dbi_io_config_t io = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    const esp_lcd_dpi_panel_config_t dpi = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = p4_dsi_panel.clock_mhz,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = LCD_BUFFERS,
        .video_timing = p4_dsi_panel.timing,
    };
    const esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_frame_buf_complete = refresh_done,
    };
    /* The driver sizes its buffers from the timing; this file from the
       board's Kconfig size: they must agree. */
    if (p4_dsi_panel.timing.h_size != NATIVE_WIDTH || p4_dsi_panel.timing.v_size != NATIVE_HEIGHT)
    {
        ESP_LOGE(TAG, "Panel timing %ux%u is not the native %ux%u",
                (unsigned)p4_dsi_panel.timing.h_size, (unsigned)p4_dsi_panel.timing.v_size,
                NATIVE_WIDTH, NATIVE_HEIGHT);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = p4_dsi_panel.power();

    if (result == ESP_OK)
        result = esp_ldo_acquire_channel(&power, &dsi_power);
    if (result == ESP_OK)
        result = esp_lcd_new_dsi_bus(&bus, &dsi);
    if (result == ESP_OK)
        result = esp_lcd_new_panel_io_dbi(dsi, &io, &panel_io);
    for (size_t i = 0; result == ESP_OK && i < p4_dsi_panel.command_count; i++)
    {
        const struct dsi_init_command *command = &p4_dsi_panel.commands[i];

        result = esp_lcd_panel_io_tx_param(panel_io, command->command, command->data,
                command->size);
        if (result == ESP_OK && command->delay_ms)
            vTaskDelay(pdMS_TO_TICKS(command->delay_ms) ? pdMS_TO_TICKS(command->delay_ms) : 1);
    }
    if (result == ESP_OK)
        result = esp_lcd_new_panel_dpi(dsi, &dpi, &panel);
    if (result == ESP_OK)
        result = esp_lcd_dpi_panel_get_frame_buffer(panel, LCD_BUFFERS, (void **)&buffers[0],
                (void **)&buffers[1], (void **)&buffers[2]);
    if (result == ESP_OK)
        result = esp_lcd_dpi_panel_register_event_callbacks(panel, &callbacks, NULL);
    for (int i = 0; result == ESP_OK && i < LCD_BUFFERS; i++)
    {
        memset(buffers[i], 0, LCD_BYTES);
        lcd_frame[i] = NO_FRAME;
        result = esp_cache_msync(buffers[i], LCD_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
    /* Scanout starts on buffer 0. */
    if (result == ESP_OK)
        result = esp_lcd_panel_init(panel);
    if (result == ESP_OK)
        result = p4_dsi_panel.backlight(true);
    return result;
}

/* The PPA clients. The first one sets up the 2D-DMA, whose completion
   interrupts go to the core that does it. */
static esp_err_t accelerators_init(void)
{
    p4_dsi_pad_init();
    const ppa_client_config_t ppa_config = {
        .oper_type = PPA_OPERATION_SRM,
    };
    const ppa_event_callbacks_t ppa_callbacks = {
        .on_trans_done = scale_done,
    };
    esp_err_t result = ppa_register_client(&ppa_config, &ppa);

    if (result == ESP_OK)
        result = ppa_client_register_event_callbacks(ppa, &ppa_callbacks);
    const ppa_client_config_t fill_config = {
        .oper_type = PPA_OPERATION_FILL,
    };
    const ppa_client_config_t blend_config = {
        .oper_type = PPA_OPERATION_BLEND,
        .max_pending_trans_num = 2,
    };
    const ppa_event_callbacks_t blend_callbacks = {
        .on_trans_done = blend_done,
    };
    if (result == ESP_OK)
        result = ppa_register_client(&blend_config, &blend);
    if (result == ESP_OK)
        result = ppa_client_register_event_callbacks(blend, &blend_callbacks);
    /* Fills run on the blend engine and give the same token. */
    if (result == ESP_OK)
        result = ppa_register_client(&fill_config, &fill);
    if (result == ESP_OK)
        result = ppa_client_register_event_callbacks(fill, &blend_callbacks);
    /* The pad's own scales: blocking, without the frame scale's callback */
    const ppa_client_config_t pad_config = {
        .oper_type = PPA_OPERATION_SRM,
    };
    if (result == ESP_OK)
        result = ppa_register_client(&pad_config, &pad_srm);
    /* The pad over source frames, before their scale */
    if (result == ESP_OK)
        result = ppa_register_client(&blend_config, &source_blend);
    const ppa_event_callbacks_t source_callbacks = {
        .on_trans_done = source_blend_done,
    };
    if (result == ESP_OK)
        result = ppa_client_register_event_callbacks(source_blend, &source_callbacks);
    return result;
}

struct accelerators
{
    SemaphoreHandle_t done;
    esp_err_t result;
};

static void accelerators_task(void *arg)
{
    struct accelerators *init = arg;

    init->result = accelerators_init();
    xSemaphoreGive(init->done);
    vTaskDelete(NULL);
}

/* Sets up the PPA on CPU1, so its interrupts stay off the emulator's core. */
static esp_err_t accelerators_start(void)
{
#if CONFIG_FREERTOS_UNICORE
    return accelerators_init();
#else
    if (xPortGetCoreID() == 1)
        return accelerators_init();
    struct accelerators init = {
        .done = xSemaphoreCreateBinary(),
        .result = ESP_ERR_NO_MEM,
    };

    if (!init.done)
        return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(accelerators_task, "p4_dsi_ppa", 4096, &init, 4, NULL, 1)
            == pdPASS)
        xSemaphoreTake(init.done, portMAX_DELAY);
    vSemaphoreDelete(init.done);
    return init.result;
#endif
}

esp_err_t p4_lcd_init(void)
{
    esp_err_t result = ESP_OK;

    refreshed = xSemaphoreCreateBinary();
    scale_idle = xSemaphoreCreateBinary();
    frame_freed = xSemaphoreCreateBinary();
    if (!refreshed || !scale_idle || !frame_freed)
        return ESP_ERR_NO_MEM;
    xSemaphoreGive(scale_idle);
    for (int i = 0; i < SOURCES; i++)
    {
        sources[i] = heap_caps_aligned_calloc(LCD_ALIGN, 1, source_alloc_bytes(),
                MALLOC_CAP_SPIRAM);
        if (!sources[i])
            return ESP_ERR_NO_MEM;
    }
#if CONFIG_PCSX_P4_OSD
    bar_rows = P4_OSD_ROWS * ui_scale();
    bars = heap_caps_calloc(2, (size_t)bar_rows * LCD_WIDTH * 2, MALLOC_CAP_SPIRAM);
    strips = heap_caps_aligned_calloc(LCD_ALIGN, 2, (size_t)bar_rows * LCD_WIDTH * 2,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!bars || !strips)
        return ESP_ERR_NO_MEM;
#endif
    blended = xSemaphoreCreateCounting(2, 0);
    blend_ready = xSemaphoreCreateBinary();
    source_ready = xSemaphoreCreateBinary();
    source_blended = xSemaphoreCreateBinary();
    if (!blended || !blend_ready || !source_ready || !source_blended)
        return ESP_ERR_NO_MEM;

    result = accelerators_start();
    if (result == ESP_OK)
        result = dsi_init();
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "LCD init failed: %s", esp_err_to_name(result));
        return result;
    }

    p4_osd_init(LCD_WIDTH, ui_scale());
#if CONFIG_PCSX_GPU_THREAD
    /* A second worker on CPU0 presents a scaled frame when the GPU thread
       draws on CPU1 and CPU0 has recently waited for it. */
    result = p4_lcd_workers_start(serve, true);
#else
    result = p4_lcd_workers_start(serve, false);
#endif
    if (result != ESP_OK)
        return result;
#if CONFIG_PCSX_GPU_THREAD_VOUT
    /* Converted frames come from CPU1, which also renders. Their scales start
       on CPU1 when the PPA is idle, else in this task on CPU0. */
    if (xTaskCreatePinnedToCoreWithCaps(output_main, "pcsx_output", 3072, NULL,
            tskIDLE_PRIORITY + 5, &output_task, OUTPUT_TASK_CORE, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
#endif

    ESP_LOGI(TAG, "%s %ux%u (native %ux%u), DSI 2 lanes %u Mbps, PPA scaling", p4_dsi_panel.name,
            LCD_WIDTH, LCD_HEIGHT, NATIVE_WIDTH, NATIVE_HEIGHT, p4_dsi_panel.lane_mbps);
    unsigned source_w, source_h;
    source_size(&source_w, &source_h);
    ESP_LOGI(TAG, "Frame sources: %d x %ux%u, PSRAM free %zu KiB", SOURCES, source_w, source_h,
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    return ESP_OK;
}
