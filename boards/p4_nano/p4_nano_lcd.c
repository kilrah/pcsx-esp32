/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_crc.h"
#include "p4_cache.h"
#include "p4_frames.h"
#include "p4_board.h"
#include "p4_ppa.h"
#include "p4_osd.h"
#include "p4_screen.h"
#include "p4_ui.h"
#include "pcsx_board.h"
#include "pcsx_profile.h"
#include "pcsx_sleep.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ppa.h"
#include "driver/spi_master.h"
#include "esp_rom_crc.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

#define LCD_HOST SPI2_HOST
#define LCD_PIN_SCLK GPIO_NUM_20
#define LCD_PIN_MOSI GPIO_NUM_21
#define LCD_PIN_CS GPIO_NUM_5
#define LCD_PIN_DC CONFIG_PCSX_LCD_PIN_DC
#define LCD_PIN_RESET CONFIG_PCSX_LCD_PIN_RESET
#define LCD_PIN_BL GPIO_NUM_32
#define LCD_WIDTH 320
#define LCD_HEIGHT 240
#define LCD_BYTES (LCD_WIDTH * LCD_HEIGHT * 2)
/* The first row of the bottom status bar */
#define OSD_BOTTOM (LCD_HEIGHT - P4_OSD_ROWS)
/* One buffer written by the PPA, one ready and one on the SPI. */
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
/* ST7789 reset release to Sleep Out, when reset while awake. */
#define LCD_RESET_WAIT_US 120000

/* CPU1 sends frames; CPU0 runs the emulator. */
#if CONFIG_FREERTOS_UNICORE
#define LCD_TASK_CORE tskNO_AFFINITY
#define OUTPUT_TASK_CORE tskNO_AFFINITY
#else
#define LCD_TASK_CORE 1
#define OUTPUT_TASK_CORE 0
#endif

enum buffer_state
{
    BUFFER_FREE,
    BUFFER_WRITING,
    BUFFER_READY,
    BUFFER_SENDING
};

struct geometry
{
    uint16_t in_x, in_y, in_w, in_h;
    uint16_t out_x, out_y;
    uint16_t scale_x, scale_y;
};

static const char *TAG = "p4_nano_lcd";
static esp_lcd_panel_io_handle_t panel_io;
static esp_lcd_panel_handle_t panel;
static ppa_client_handle_t ppa;
static uint16_t *buffers[LCD_BUFFERS];
static enum buffer_state state[LCD_BUFFERS];
/* Geometry last drawn into each buffer. Borders stay black until it changes. */
static struct geometry drawn[LCD_BUFFERS];
#if CONFIG_PCSX_P4_OSD
/* Status bars on black, top then bottom, covering rows the buffers also
   hold. Only the LCD task draws and sends them; they are drawn only
   between sends. Dirty until both are sent after the last draw. */
#define BAR_BYTES (P4_OSD_ROWS * LCD_WIDTH * 2)
_Static_assert(BAR_BYTES == 9600 && BAR_BYTES % LCD_ALIGN == 0, "status bar size");
_Static_assert((OSD_BOTTOM - P4_OSD_ROWS) * LCD_WIDTH * 2 == 134400,
        "game rows between the bars");
/* The bars hold status text at a UI scale of 1. */
_Static_assert(LCD_WIDTH < 640 || LCD_HEIGHT < 480, "status bar scale");
static uint16_t *bars;
static bool bars_dirty = true;
#endif
#if CONFIG_PCSX_P4_OSD_BLEND
/* The last frame went out without its bars after a failed blend: the
   panel shows older bar rows. */
static bool bars_missing;
/* Bar text versions: of bars (from 1), and blended into the parts of each
   buffer's bar rows outside the game (0: black, BORDER_UNKNOWN: unknown).
   Blending the same text again leaves those parts as they are. */
#define BORDER_UNKNOWN UINT32_MAX
static uint32_t bars_version = 1;
static uint32_t border_version[LCD_BUFFERS];
static ppa_client_handle_t blend;
/* Given once per finished blend. */
static SemaphoreHandle_t blended;
/* Given with the engine token. */
static SemaphoreHandle_t blend_ready;
#endif
/* Last buffer sent, for status updates without new frames; -1 for none. */
static int last_sent = -1;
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
};
static struct source_info source_info[P4_FRAMES];
/* Request frame of the frame in each LCD buffer. */
static uint32_t lcd_frame[LCD_BUFFERS];
/* Given when a source buffer becomes free. */
static SemaphoreHandle_t frame_freed;
static TaskHandle_t output_task;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t sent;
/* Given while no scale runs. */
static SemaphoreHandle_t scale_idle;
static TaskHandle_t task;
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

struct screenshot
{
    uint8_t *pixels;
    SemaphoreHandle_t done;
    esp_err_t result;
};

/* The caller owns the request until the LCD task signals completion. */
static struct screenshot *capture_request;

static bool transfer_done(esp_lcd_panel_io_handle_t io,
        esp_lcd_panel_io_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(sent, &woken);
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
    /* Only the newest frame waits; an older one is dropped. */
    for (int i = 0; i < LCD_BUFFERS; i++)
        if (state[i] == BUFFER_READY)
        {
            state[i] = BUFFER_FREE;
            pcsx_profile_output(PCSX_PROFILE_OUT_LCD_DROP, 1);
        }
    state[job.target] = BUFFER_READY;
    lcd_frame[job.target] = job.frame;
    if (source >= 0)
        p4_frames_release(&frames, source);
    portEXIT_CRITICAL_ISR(&lock);
    xSemaphoreGiveFromISR(scale_idle, &woken);
    vTaskNotifyGiveFromISR(task, &woken);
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

/* Sends rows y0 to y1 from pixels and waits until the SPI is done. After
   an error, collects the chunks already queued (a call without a command
   sends nothing), so the pixels are free again; that must not fail. */
static esp_err_t send_rows(const uint16_t *pixels, int y0, int y1)
{
    esp_err_t result = esp_lcd_panel_draw_bitmap(panel, 0, y0, LCD_WIDTH, y1, pixels);
    if (result == ESP_OK)
        xSemaphoreTake(sent, portMAX_DELAY);
    else
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io, -1, NULL, 0));
    return result;
}

static esp_err_t draw_rows(const uint16_t *frame, int y0, int y1)
{
    return send_rows(frame + y0 * LCD_WIDTH, y0, y1);
}

static esp_err_t draw(const uint16_t *frame)
{
    return draw_rows(frame, 0, LCD_HEIGHT);
}

#if CONFIG_PCSX_P4_OSD && !CONFIG_PCSX_P4_OSD_BLEND
/* Sends both bars; they are clean only when both reached the panel. */
static esp_err_t send_bars(const uint16_t *pixels)
{
    esp_err_t result = send_rows(pixels, 0, P4_OSD_ROWS);

    if (result == ESP_OK)
        result = send_rows(pixels + BAR_BYTES / 2, OSD_BOTTOM, LCD_HEIGHT);
    if (result == ESP_OK)
        bars_dirty = false;
    else
        ESP_LOGE(TAG, "Status send failed: %s", esp_err_to_name(result));
    return result;
}
#endif

#if CONFIG_PCSX_P4_OSD_BLEND
static bool blend_done(ppa_client_handle_t client, ppa_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    bool next = p4_ppa_blend_give_from_isr();

    xSemaphoreGiveFromISR(blended, &woken);
    return next || woken == pdTRUE;
}

/* Blends the bars over the top and bottom rows of buffer index in place:
   text stays opaque, the game shows at alpha 128. The parts of those rows
   outside the game, which the scale does not write, are cleared first
   when they hold other text.
   Returns the number started; each callback gives blended. */
static int start_blends(int index)
{
    uint16_t *frame = buffers[index];
    const struct geometry *geometry = &drawn[index];
    int x0 = geometry->out_x, x1 = x0 + geometry->in_w * geometry->scale_x / SCALE_ONE;
    int y0 = geometry->out_y, y1 = y0 + geometry->in_h * geometry->scale_y / SCALE_ONE;
    int started = 0;

    for (int bar = 0; bar < 2; bar++)
    {
        int top = bar ? OSD_BOTTOM : 0;
        uint16_t *rows = frame + top * LCD_WIDTH;

        if (y0 <= top && y1 >= top + P4_OSD_ROWS && x0 == 0 && x1 == LCD_WIDTH)
            continue;
        /* Black, or the same text: no older text shows through. */
        if (border_version[index] == 0 || border_version[index] == bars_version)
            continue;
        /* The CPU writes whole cache lines: drop old copies first. */
        esp_cache_msync(rows, BAR_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        for (int y = top; y < top + P4_OSD_ROWS; y++)
        {
            uint16_t *row = frame + y * LCD_WIDTH;

            if (y < y0 || y >= y1)
                memset(row, 0, LCD_WIDTH * 2);
            else
            {
                memset(row, 0, x0 * 2);
                memset(row + x1, 0, (LCD_WIDTH - x1) * 2);
            }
        }
        esp_cache_msync(rows, BAR_BYTES,
                ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    }
    for (int bar = 0; bar < 2; bar++)
    {
        const ppa_blend_oper_config_t config = {
            .in_bg = {
                .buffer = bars,
                .pic_w = LCD_WIDTH,
                .pic_h = 2 * P4_OSD_ROWS,
                .block_w = LCD_WIDTH,
                .block_h = P4_OSD_ROWS,
                .block_offset_y = bar * P4_OSD_ROWS,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            .in_fg = {
                .buffer = frame,
                .pic_w = LCD_WIDTH,
                .pic_h = LCD_HEIGHT,
                .block_w = LCD_WIDTH,
                .block_h = P4_OSD_ROWS,
                .block_offset_y = bar ? OSD_BOTTOM : 0,
                .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
            },
            /* In place: the driver syncs the same window for both. */
            .out = {
                .buffer = frame,
                .buffer_size = LCD_BYTES,
                .pic_w = LCD_WIDTH,
                .pic_h = LCD_HEIGHT,
                .block_offset_y = bar ? OSD_BOTTOM : 0,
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

/* Waits for completion callbacks before releasing the buffers. */
static void join_blends(int n)
{
    while (n--)
        ESP_ERROR_CHECK(xSemaphoreTake(blended, pdMS_TO_TICKS(1000)) == pdTRUE
                ? ESP_OK : ESP_ERR_TIMEOUT);
}
#endif

/* Sends the newest ready buffer; the emulator never waits for the SPI.
   With the overlay, a frame sends only the rows between the bars, and the
   bars go out only after they change or failed to send. Blended bars are
   part of every frame, sent in one transfer; new text waits for the next
   frame. */
static void lcd_task(void *arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
#if CONFIG_PCSX_P4_OSD
        if (p4_osd_update(sent_frames))
        {
            p4_osd_draw(bars, bars + BAR_BYTES / 2);
            bars_dirty = true;
#if CONFIG_PCSX_P4_OSD_BLEND
            bars_version++;
#endif
        }
#endif
        bool busy = false;
        int index = -1, shown = -1;
        struct screenshot *capture = NULL;

        portENTER_CRITICAL(&lock);
        for (int i = 0; i < LCD_BUFFERS; i++)
        {
            if (state[i] == BUFFER_READY)
                index = i;
            if (state[i] != BUFFER_FREE)
                busy = true;
        }
        if (index >= 0)
            state[index] = BUFFER_SENDING;
        if (index >= 0 || !busy)
        {
            capture = capture_request;
            capture_request = NULL;
        }
        /* Without a new frame, a capture reads the last one sent. */
        bool hold = capture != NULL;
        if (hold && index < 0 && last_sent >= 0 && state[last_sent] == BUFFER_FREE)
        {
            shown = last_sent;
            state[shown] = BUFFER_SENDING;
        }
        portEXIT_CRITICAL(&lock);

        esp_err_t result = ESP_OK;
        if (index >= 0)
        {
#if CONFIG_PCSX_P4_OSD_BLEND
            int blends = start_blends(index);

            join_blends(blends);
            border_version[index] = blends == 2 ? bars_version : BORDER_UNKNOWN;
            /* After a failed blend, the bars go with the next frame. */
            bars_missing = blends < 2;
            if (bars_missing)
                result = draw_rows(buffers[index], P4_OSD_ROWS, OSD_BOTTOM);
            else
                result = draw(buffers[index]);
#elif CONFIG_PCSX_P4_OSD
            result = draw_rows(buffers[index], P4_OSD_ROWS, OSD_BOTTOM);
#else
            result = draw(buffers[index]);
#endif
            if (result == ESP_OK)
            {
                sent_frames++;
                if (lcd_frame[index] != NO_FRAME)
                    pcsx_profile_output(PCSX_PROFILE_OUT_SENT_AGE,
                            pcsx_profile_output_age(lcd_frame[index]));
            }
            else
                ESP_LOGE(TAG, "Frame send failed: %s", esp_err_to_name(result));
        }
#if CONFIG_PCSX_P4_OSD && !CONFIG_PCSX_P4_OSD_BLEND
        if (bars_dirty)
            send_bars(bars);
#endif
        if (capture)
        {
            /* The screen as sent: no capture with unsent bars. */
            int from = index >= 0 ? index : shown;
            esp_err_t taken = from < 0 ? ESP_ERR_INVALID_STATE : index >= 0 ? result : ESP_OK;
#if CONFIG_PCSX_P4_OSD_BLEND
            if (taken == ESP_OK && bars_missing)
                taken = ESP_ERR_INVALID_STATE;
#elif CONFIG_PCSX_P4_OSD
            if (taken == ESP_OK && bars_dirty)
                taken = ESP_ERR_INVALID_STATE;
#endif
            /* The PPA wrote this picture (with blended bars); the CPU draws
               the plain bars. */
            if (taken == ESP_OK)
                taken = p4_cache_settle(buffers[from], LCD_BYTES);
            if (taken == ESP_OK)
            {
                memcpy(capture->pixels, buffers[from], LCD_BYTES);
#if CONFIG_PCSX_P4_OSD && !CONFIG_PCSX_P4_OSD_BLEND
                memcpy(capture->pixels, bars, BAR_BYTES);
                memcpy(capture->pixels + OSD_BOTTOM * LCD_WIDTH * 2,
                        bars + BAR_BYTES / 2, BAR_BYTES);
#endif
            }
            capture->result = taken;
            xSemaphoreGive(capture->done);
        }
        if (index < 0 && shown < 0)
            continue;
        portENTER_CRITICAL(&lock);
        if (index >= 0)
        {
            if (result == ESP_OK)
                last_sent = index;
            else
            {
                /* The panel may show part of this frame: no capture until the next one. */
                memset(&drawn[index], 0xff, sizeof(drawn[index]));
                last_sent = -1;
            }
            state[index] = BUFFER_FREE;
        }
        if (shown >= 0)
            state[shown] = BUFFER_FREE;
        portEXIT_CRITICAL(&lock);
        if (output_task)
            xTaskNotifyGive(output_task);
    }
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

void p4_lcd_panel(struct pcsx_panel *panel)
{
    *panel = (struct pcsx_panel){
        .width = LCD_WIDTH,
        .height = LCD_HEIGHT,
#if CONFIG_PCSX_LCD_ROTATE_180
        .rotation = 180,
#endif
        .format = PCSX_PANEL_RGB565,
        .align = LCD_ALIGN,
    };
}

/* Source buffers hold converted frames or a panel-sized menu picture. */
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
    if (*width < LCD_WIDTH)
        *width = LCD_WIDTH;
    if (*height < LCD_HEIGHT)
        *height = LCD_HEIGHT;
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
    if (!task || !width || !height || too_large(width, height))
        return false;
    /* Keep partial core updates intact and finish PPA reads before reuse. */
    acquire_scale();
    xSemaphoreGive(scale_idle);
    *pixels = sources[0];
    *pitch = width * 2;
    return true;
}

/* Starts a scale into a free LCD buffer; the caller holds the idle token.
   ESP_ERR_NOT_FOUND leaves the token with the caller. */
static esp_err_t start_scale(const void *pixels, unsigned width, unsigned height,
        size_t pitch, int source_index, uint32_t frame)
{
    struct geometry geometry = {0};
    bool frontend = source_index == -1, menu_picture = source_index == MENU_SOURCE;
    int index = -1;

    if (atomic_load(&menu_mode) && !menu_picture)
        return MENU_DROP;

    /* Games fill the 4:3 area of the panel, menu pictures the whole panel.
       The width scales in 1/16 steps, allowing cropped edges or side
       borders; 240 lines take a whole number of panel rows. */
    struct pcsx_panel panel;
    unsigned area_x = 0, area_y = 0, area_w = LCD_WIDTH, area_h = LCD_HEIGHT;
    p4_lcd_panel(&panel);
    if (!menu_picture)
        pcsx_panel_game_area(&panel, &area_x, &area_y, &area_w, &area_h);
    unsigned rows = area_h / 240 ? area_h / 240 : 1;
    fit(width, area_w, true, &geometry.in_x, &geometry.in_w, &geometry.out_x,
            &geometry.scale_x);
    fit(height, area_h / rows, false, &geometry.in_y, &geometry.in_h, &geometry.out_y,
            &geometry.scale_y);
    geometry.out_x += area_x;
    geometry.out_y = geometry.out_y * rows + area_y;
    geometry.scale_y *= rows;

    portENTER_CRITICAL(&lock);
    bool waiting = false;
    for (int i = 0; i < LCD_BUFFERS; i++)
        waiting |= state[i] == BUFFER_READY;
    /* Without drops, a frame waits for the panel to take the last one. */
    if (frontend || menu_picture || OUTPUT_DROPS || !waiting)
        for (int i = 0; i < LCD_BUFFERS && index < 0; i++)
            if (state[i] == BUFFER_FREE)
                index = i;
    if (index >= 0)
    {
        state[index] = BUFFER_WRITING;
        if (last_sent == index)
            last_sent = -1;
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
#if CONFIG_PCSX_P4_OSD_BLEND
        border_version[index] = 0;
#endif
        if (frontend)
            pcsx_profile_record(PCSX_PROFILE_COPY, esp_timer_get_time() - start);
    }

    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = pixels,
            .pic_w = pitch / 2,
            .pic_h = height,
            .block_w = geometry.in_w,
            .block_h = geometry.in_h,
            .block_offset_x = geometry.in_x,
            .block_offset_y = geometry.in_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = buffer,
            .buffer_size = LCD_BYTES,
            .pic_w = LCD_WIDTH,
            .pic_h = LCD_HEIGHT,
            .block_offset_x = geometry.out_x,
            .block_offset_y = geometry.out_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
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
        state[index] = BUFFER_FREE;
        memset(&drawn[index], 0xff, sizeof(drawn[index]));
        portEXIT_CRITICAL(&lock);
        ESP_LOGE(TAG, "Frame %ux%u scale failed: %s", width, height, esp_err_to_name(result));
    }
    return result;
}

esp_err_t p4_lcd_present(const void *pixels, unsigned width, unsigned height,
        size_t pitch)
{
    if (!task || !width || !height || pitch % 2 || pitch / 2 < width)
        return ESP_ERR_INVALID_ARG;

    /* One scale runs at a time. */
    acquire_scale();
    esp_err_t result = start_scale(pixels, width, height, pitch, -1, NO_FRAME);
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

void p4_lcd_gpu_wait_begin(void)
{
}

void p4_lcd_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset)
{
    (void)wait_us;
    (void)gpu_task;
    (void)reset;
}

void *p4_lcd_task(void)
{
    return task;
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
                        info.frame);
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
   scales and sent buffers. */
static void output_main(void *arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        start_ready();
    }
}
#endif

/* A 240-line panel shows each field on the same rows. */
void p4_lcd_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field)
{
    portENTER_CRITICAL(&lock);
    source_info[index] = (struct source_info){width, height, pitch, frame};
    p4_frames_ready(&frames, index);
    portEXIT_CRITICAL(&lock);
#if CONFIG_PCSX_GPU_THREAD_VOUT
    /* Avoid the CPU0 handoff when the scale can start now. */
    if (start_ready())
        return;
#endif
    xTaskNotifyGive(output_task);
}

/* Copies the panel picture as sent into pixels. */
static esp_err_t capture_into(uint8_t *pixels)
{
    if (!task)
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
        xTaskNotifyGive(task);
        xSemaphoreTake(capture.done, portMAX_DELAY);
    }
    else
        capture.result = ESP_ERR_INVALID_STATE;
    vSemaphoreDelete(capture.done);
    return capture.result;
}

/* Copies the panel picture as sent into a new PSRAM buffer. */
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
    struct pcsx_panel panel;

    p4_lcd_panel(&panel);
    return pcsx_panel_ui_scale(&panel);
}

esp_err_t p4_lcd_menu_open(uint16_t *saved)
{
    unsigned scale = ui_scale();
    uint8_t *pixels;

    atomic_store(&menu_mode, true);
    /* The output task drops the converted frames that wait. */
    if (output_task)
        xTaskNotifyGive(output_task);
    if (scale == 1)
        return capture_into((uint8_t *)saved);
    esp_err_t result = capture_screen(&pixels);
    if (result == ESP_OK)
    {
        p4_ui_shrink(saved, (const uint16_t *)pixels, scale);
        free(pixels);
    }
    return result;
}

esp_err_t p4_lcd_menu_present(const uint16_t *picture)
{
    if (!task)
        return ESP_ERR_INVALID_STATE;
    acquire_scale();
    esp_err_t result = start_scale(picture, p4_ui_width(), p4_ui_height(), p4_ui_width() * 2,
            MENU_SOURCE, NO_FRAME);
    if (result == ESP_OK)
        /* The caller draws the next picture into the same buffer. */
        acquire_scale();
    xSemaphoreGive(scale_idle);
    return result;
}

void p4_lcd_menu_close(const uint16_t *saved)
{
    p4_lcd_menu_present(saved);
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
    }
    return result;
}

esp_err_t p4_lcd_screen_crc(void)
{
    uint8_t *pixels;
    esp_err_t result = capture_screen(&pixels);

    if (result == ESP_OK)
    {
        ESP_LOGI(TAG, "SCREENCRC lcd=%08lx game=%08lx rows=%d-%d",
                (unsigned long)esp_rom_crc32_le(0, pixels, LCD_BYTES),
                (unsigned long)p4_rgb_crc((const uint16_t *)pixels, LCD_WIDTH,
                        P4_OSD_ROWS, OSD_BOTTOM),
                P4_OSD_ROWS, OSD_BOTTOM - 1);
        free(pixels);
    }
    return result;
}

esp_err_t p4_lcd_init(void)
{
    const gpio_config_t backlight_config = {
        .pin_bit_mask = 1ULL << LCD_PIN_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    const spi_bus_config_t bus_config = {
        .sclk_io_num = LCD_PIN_SCLK,
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_BYTES,
    };
    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = CONFIG_PCSX_LCD_SPI_MHZ * 1000000u,
        .trans_queue_depth = 2,
        .on_color_trans_done = transfer_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        /* Frames stay in PSRAM; DMA reads them without a bounce buffer. */
        .flags.psram_dma_direct = 1,
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_PIN_RESET,
#if CONFIG_PCSX_LCD_BGR
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
#else
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
#endif
        /* The panel takes little-endian RGB565, so frames need no byte swap. */
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
    };
    const ppa_client_config_t ppa_config = {
        .oper_type = PPA_OPERATION_SRM,
    };
    const ppa_event_callbacks_t ppa_callbacks = {
        .on_trans_done = scale_done,
    };
    esp_err_t result = ESP_OK;

    sent = xSemaphoreCreateBinary();
    scale_idle = xSemaphoreCreateBinary();
    frame_freed = xSemaphoreCreateBinary();
    if (!sent || !scale_idle || !frame_freed)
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
    /* PSRAM: internal DMA memory is scarce with the 512 KB L2 cache, and the
       bars go out only when their text changes. */
    bars = heap_caps_aligned_calloc(LCD_ALIGN, 2, BAR_BYTES,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!bars)
        return ESP_ERR_NO_MEM;
#endif
#if CONFIG_PCSX_P4_OSD_BLEND
    blended = xSemaphoreCreateCounting(2, 0);
    blend_ready = xSemaphoreCreateBinary();
    if (!blended || !blend_ready)
        return ESP_ERR_NO_MEM;
#endif
    for (int i = 0; i < LCD_BUFFERS; i++)
    {
        buffers[i] = heap_caps_aligned_calloc(LCD_ALIGN, 1, LCD_BYTES,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!buffers[i])
            return ESP_ERR_NO_MEM;
        state[i] = BUFFER_FREE;
        lcd_frame[i] = NO_FRAME;
        result = esp_cache_msync(buffers[i], LCD_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        if (result != ESP_OK)
            return result;
    }

    result = ppa_register_client(&ppa_config, &ppa);
    if (result == ESP_OK)
        result = ppa_client_register_event_callbacks(ppa, &ppa_callbacks);
#if CONFIG_PCSX_P4_OSD_BLEND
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
#endif
    if (result == ESP_OK)
        result = gpio_config(&backlight_config);
    if (result == ESP_OK)
        result = gpio_set_level(LCD_PIN_BL, 0);
    if (result == ESP_OK)
        result = spi_bus_initialize(LCD_HOST, &bus_config, SPI_DMA_CH_AUTO);
    if (result == ESP_OK)
        result = esp_lcd_new_panel_io_spi(LCD_HOST, &io_config, &panel_io);
    if (result == ESP_OK)
        result = esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel);
    if (result == ESP_OK)
        result = esp_lcd_panel_reset(panel);
    /* ST7789: Sleep Out (the first command of init) at least 120 ms after
       the reset is released when the panel was awake, as after a P4 reset;
       the driver's own wait is 10 ms in ticks. */
    if (result == ESP_OK)
        pcsx_sleep_us(LCD_RESET_WAIT_US);
    if (result == ESP_OK)
        result = esp_lcd_panel_init(panel);
    if (result == ESP_OK)
        result = esp_lcd_panel_swap_xy(panel, true);
    if (result == ESP_OK)
#if CONFIG_PCSX_LCD_ROTATE_180
        result = esp_lcd_panel_mirror(panel, false, true);
#else
        result = esp_lcd_panel_mirror(panel, true, false);
#endif
    if (result == ESP_OK)
#if CONFIG_PCSX_LCD_INVERT_COLORS
        result = esp_lcd_panel_invert_color(panel, true);
#else
        result = esp_lcd_panel_invert_color(panel, false);
#endif
    if (result == ESP_OK)
        result = draw(buffers[0]);
    if (result == ESP_OK)
        result = esp_lcd_panel_disp_on_off(panel, true);
    if (result == ESP_OK)
        result = gpio_set_level(LCD_PIN_BL, 1);
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "LCD init failed: %s", esp_err_to_name(result));
        return result;
    }

    p4_osd_init(LCD_WIDTH, ui_scale());
    if (xTaskCreatePinnedToCoreWithCaps(lcd_task, "pcsx_lcd", 3072, NULL,
            tskIDLE_PRIORITY + 5, &task, LCD_TASK_CORE, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
#if CONFIG_PCSX_GPU_THREAD_VOUT
    /* Converted frames come from CPU1, which also renders. Their scales start
       on CPU1 when the PPA is idle, else in this task on CPU0. */
    if (xTaskCreatePinnedToCoreWithCaps(output_main, "pcsx_output", 3072, NULL,
            tskIDLE_PRIORITY + 5, &output_task, OUTPUT_TASK_CORE, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
#endif

    ESP_LOGI(TAG, "ST7789 %ux%u, SPI %u MHz, PPA scaling, status overlay", LCD_WIDTH, LCD_HEIGHT,
            CONFIG_PCSX_LCD_SPI_MHZ);
    unsigned source_w, source_h;
    source_size(&source_w, &source_h);
    ESP_LOGI(TAG, "Frame sources: %d x %ux%u, PSRAM free %zu KiB", SOURCES, source_w, source_h,
            heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    return ESP_OK;
}
