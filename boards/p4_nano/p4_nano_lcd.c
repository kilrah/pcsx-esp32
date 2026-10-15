/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_console.h"
#include "p4_nano_frames.h"
#include "p4_nano_lcd.h"
#include "p4_nano_osd.h"
#include "pcsx_profile.h"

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
#include "sdkconfig.h"

#define LCD_HOST SPI2_HOST
#define LCD_PIN_SCLK GPIO_NUM_20
#define LCD_PIN_MOSI GPIO_NUM_21
#define LCD_PIN_CS GPIO_NUM_5
#define LCD_PIN_DC GPIO_NUM_26
#define LCD_PIN_RESET GPIO_NUM_25
#define LCD_PIN_BL GPIO_NUM_32
#define LCD_WIDTH 320
#define LCD_HEIGHT 240
#define LCD_BYTES (LCD_WIDTH * LCD_HEIGHT * 2)
/* One buffer written by the PPA, one ready and one on the SPI. */
#define LCD_BUFFERS 3
/* PPA output buffers must cover whole L1 and L2 cache lines. */
#define LCD_ALIGN 128
/* The core retains pixels outside its active display area. */
#define SOURCE_BYTES (640 * 512 * 2)
/* LCD buffers not from a converted frame. */
#define NO_FRAME UINT32_MAX
#if CONFIG_PCSX_P4_OUTPUT_NO_DROP
#define OUTPUT_DROPS false
#else
#define OUTPUT_DROPS true
#endif
/* PPA scale factors have 1/16 steps. */
#define SCALE_ONE 16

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
/* Status rows of each buffer without the overlay: top, then bottom. */
static uint16_t *status_rows[LCD_BUFFERS];
/* Last buffer sent, for status updates without new frames; -1 for none. */
static int last_sent = -1;
static volatile uint32_t sent_frames;
/* Converted frames; the first is also the frame buffer of the frontend task. */
#if CONFIG_PCSX_GPU_THREAD_VOUT
#define SOURCES P4_NANO_FRAMES
#else
#define SOURCES 1
#endif
static uint16_t *sources[P4_NANO_FRAMES];
static struct p4_nano_frames frames;
struct source_info
{
    unsigned width, height;
    size_t pitch;
    uint32_t frame;
};
static struct source_info source_info[P4_NANO_FRAMES];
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
    if (job.source >= 0)
        p4_nano_frames_release(&frames, job.source);
    portEXIT_CRITICAL_ISR(&lock);
    xSemaphoreGiveFromISR(scale_idle, &woken);
    vTaskNotifyGiveFromISR(task, &woken);
    if (job.source >= 0)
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

static esp_err_t draw_rows(const uint16_t *frame, int y0, int y1)
{
    esp_err_t result = esp_lcd_panel_draw_bitmap(panel, 0, y0, LCD_WIDTH, y1,
            frame + y0 * LCD_WIDTH);
    if (result == ESP_OK)
        xSemaphoreTake(sent, portMAX_DELAY);
    return result;
}

static esp_err_t draw(const uint16_t *frame)
{
    return draw_rows(frame, 0, LCD_HEIGHT);
}

#if CONFIG_PCSX_P4_OSD
static esp_err_t sync_status(int index)
{
    const size_t band = P4_NANO_OSD_ROWS * LCD_WIDTH * 2;
    uint16_t *frame = buffers[index];
    uint16_t *bottom = frame + P4_NANO_OSD_BOTTOM * LCD_WIDTH;

    esp_err_t result = esp_cache_msync(frame, band, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    if (result == ESP_OK)
        result = esp_cache_msync(bottom, band, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    return result;
}
#endif

/* FREE buffers retain the background without the overlay. */
static esp_err_t draw_status(int index)
{
#if CONFIG_PCSX_P4_OSD
    const size_t band = P4_NANO_OSD_ROWS * LCD_WIDTH * 2;
    uint16_t *frame = buffers[index];
    uint16_t *saved = status_rows[index];

    memcpy(saved, frame, band);
    memcpy(saved + band / 2, frame + P4_NANO_OSD_BOTTOM * LCD_WIDTH, band);
    p4_nano_osd_draw(frame);
    return sync_status(index);
#else
    return ESP_OK;
#endif
}

static esp_err_t restore_status(int index)
{
#if CONFIG_PCSX_P4_OSD
    const size_t band = P4_NANO_OSD_ROWS * LCD_WIDTH * 2;
    uint16_t *frame = buffers[index];
    uint16_t *saved = status_rows[index];

    memcpy(frame, saved, band);
    memcpy(frame + P4_NANO_OSD_BOTTOM * LCD_WIDTH, saved + band / 2, band);
    /* The next PPA operation invalidates its output cache lines. */
    return sync_status(index);
#else
    return ESP_OK;
#endif
}

/* Sends the newest ready buffer; the emulator never waits for the SPI.
   Without new frames, the status bands of the last one are sent again. */
static void lcd_task(void *arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
#if CONFIG_PCSX_P4_OSD
        bool changed = p4_nano_osd_update(sent_frames);
#else
        bool changed = false;
#endif
        bool full_frame = false, busy = false;
        int index = -1;
        struct screenshot *capture = NULL;

        portENTER_CRITICAL(&lock);
        for (int i = 0; i < LCD_BUFFERS; i++)
        {
            if (state[i] == BUFFER_READY)
                index = i;
            if (state[i] != BUFFER_FREE)
                busy = true;
        }
        full_frame = index >= 0;
        if (index < 0 && (changed || capture_request) && last_sent >= 0 &&
                state[last_sent] == BUFFER_FREE)
            index = last_sent;
        if (index >= 0)
            state[index] = BUFFER_SENDING;
        if (index >= 0 || !busy)
        {
            capture = capture_request;
            capture_request = NULL;
        }
        portEXIT_CRITICAL(&lock);
        if (index < 0)
        {
            if (capture)
            {
                capture->result = ESP_ERR_INVALID_STATE;
                xSemaphoreGive(capture->done);
            }
            continue;
        }

        esp_err_t result = draw_status(index);
        if (result == ESP_OK && full_frame)
            result = draw(buffers[index]);
        else if (result == ESP_OK)
        {
            result = draw_rows(buffers[index], 0, P4_NANO_OSD_ROWS);
            if (result == ESP_OK)
                result = draw_rows(buffers[index], P4_NANO_OSD_BOTTOM, LCD_HEIGHT);
        }
        if (result == ESP_OK && full_frame)
        {
            sent_frames++;
            if (lcd_frame[index] != NO_FRAME)
                pcsx_profile_output(PCSX_PROFILE_OUT_SENT_AGE,
                        pcsx_profile_output_age(lcd_frame[index]));
        }
        if (result != ESP_OK)
            ESP_LOGE(TAG, "Frame send failed: %s", esp_err_to_name(result));
        if (capture)
        {
            if (result == ESP_OK)
                memcpy(capture->pixels, buffers[index], LCD_BYTES);
            capture->result = result;
            xSemaphoreGive(capture->done);
        }
        esp_err_t restored = restore_status(index);
        if (restored != ESP_OK)
            ESP_LOGE(TAG, "Status restore failed: %s", esp_err_to_name(restored));
        portENTER_CRITICAL(&lock);
        if (result == ESP_OK && restored == ESP_OK)
            last_sent = index;
        else
        {
            memset(&drawn[index], 0xff, sizeof(drawn[index]));
            if (last_sent == index)
                last_sent = -1;
        }
        state[index] = BUFFER_FREE;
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

bool p4_nano_lcd_framebuffer(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    size_t bytes = (size_t)width * height * 2;

    if (!task || !width || !height || bytes > SOURCE_BYTES)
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
    bool frontend = source_index < 0;
    int index = -1;

    /* Scale the width in 1/16 steps, allowing cropped edges or side borders.
       Heights up to 240 lines stay 1:1. */
    fit(width, LCD_WIDTH, true, &geometry.in_x, &geometry.in_w,
            &geometry.out_x, &geometry.scale_x);
    fit(height, LCD_HEIGHT, false, &geometry.in_y, &geometry.in_h,
            &geometry.out_y, &geometry.scale_y);

    portENTER_CRITICAL(&lock);
    bool waiting = false;
    for (int i = 0; i < LCD_BUFFERS; i++)
        waiting |= state[i] == BUFFER_READY;
    /* Without drops, a frame waits for the panel to take the last one. */
    if (frontend || OUTPUT_DROPS || !waiting)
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
        job.start_us = esp_timer_get_time();
        result = ppa_do_scale_rotate_mirror(ppa, &config);
        uint32_t submit_us = esp_timer_get_time() - job.start_us;
        if (frontend)
            pcsx_profile_record(PCSX_PROFILE_SCALE_SUBMIT, submit_us);
        else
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

esp_err_t p4_nano_lcd_present(const void *pixels, unsigned width, unsigned height,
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
        return result == ESP_ERR_NOT_FOUND ? ESP_OK : result;
    }

    /* The core may reuse its own buffer at once, so wait for that scale. */
    if (pixels != sources[0])
    {
        acquire_scale();
        xSemaphoreGive(scale_idle);
    }
    return ESP_OK;
}

void *p4_nano_lcd_task(void)
{
    return task;
}

int p4_nano_lcd_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    if (!output_task || !width || !height || (size_t)width * height * 2 > SOURCE_BYTES)
        return -1;
    for (;;)
    {
        bool dropped;
        portENTER_CRITICAL(&lock);
        int index = p4_nano_frames_acquire(&frames, OUTPUT_DROPS, &dropped);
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

void p4_nano_lcd_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame)
{
    portENTER_CRITICAL(&lock);
    source_info[index] = (struct source_info){width, height, pitch, frame};
    p4_nano_frames_ready(&frames, index);
    portEXIT_CRITICAL(&lock);
    xTaskNotifyGive(output_task);
}

#if CONFIG_PCSX_GPU_THREAD_VOUT
/* Starts scales of converted frames when the PPA and an LCD buffer are free.
   Woken by new frames, finished scales and sent buffers. */
static void output_main(void *arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (xSemaphoreTake(scale_idle, 0) != pdTRUE)
            continue;
        struct source_info info = {0};
        portENTER_CRITICAL(&lock);
        int index = p4_nano_frames_take(&frames);
        if (index >= 0)
            info = source_info[index];
        portEXIT_CRITICAL(&lock);
        esp_err_t result = index < 0 ? ESP_ERR_NOT_FOUND
                : start_scale(sources[index], info.width, info.height, info.pitch, index,
                        info.frame);
        if (result == ESP_OK)
            continue;
        if (index >= 0)
        {
            portENTER_CRITICAL(&lock);
            if (result == ESP_ERR_NOT_FOUND)
                p4_nano_frames_untake(&frames, index);
            else
                p4_nano_frames_release(&frames, index);
            portEXIT_CRITICAL(&lock);
            if (result != ESP_ERR_NOT_FOUND)
                xSemaphoreGive(frame_freed);
        }
        xSemaphoreGive(scale_idle);
    }
}
#endif

static void print_base64(const uint8_t *data, size_t size)
{
    static const char digits[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    /* 57 bytes make one 76-character line. */
    char line[80];

    for (size_t offset = 0; offset < size; offset += 57)
    {
        size_t count = size - offset < 57 ? size - offset : 57;
        int length = 0;

        for (size_t i = 0; i < count; i += 3)
        {
            const uint8_t *p = data + offset + i;
            uint32_t bits = p[0] << 16 | (i + 1 < count ? p[1] << 8 : 0) |
                    (i + 2 < count ? p[2] : 0);
            line[length++] = digits[bits >> 18 & 63];
            line[length++] = digits[bits >> 12 & 63];
            line[length++] = i + 1 < count ? digits[bits >> 6 & 63] : '=';
            line[length++] = i + 2 < count ? digits[bits & 63] : '=';
        }
        line[length] = '\0';
        p4_nano_console_printf("SS %s\n", line);
        /* VFS console output can poll; let the idle task run. */
        vTaskDelay(1);
    }
}

esp_err_t p4_nano_lcd_screenshot(void)
{
    if (!task)
        return ESP_ERR_INVALID_STATE;
    struct screenshot capture = {
        .pixels = heap_caps_malloc(LCD_BYTES, MALLOC_CAP_SPIRAM),
        .done = xSemaphoreCreateBinary(),
    };

    if (!capture.pixels || !capture.done)
    {
        free(capture.pixels);
        if (capture.done)
            vSemaphoreDelete(capture.done);
        return ESP_ERR_NO_MEM;
    }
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

    if (capture.result == ESP_OK)
    {
        p4_nano_console_printf("SCREENSHOT_BEGIN %u %u RGB565LE %u %08lx\n",
                LCD_WIDTH, LCD_HEIGHT, LCD_BYTES,
                (unsigned long)esp_rom_crc32_le(0, capture.pixels, LCD_BYTES));
        print_base64(capture.pixels, LCD_BYTES);
        p4_nano_console_printf("SCREENSHOT_END\n");
    }
    free(capture.pixels);
    return capture.result;
}

esp_err_t p4_nano_lcd_init(void)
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
        sources[i] = heap_caps_aligned_calloc(LCD_ALIGN, 1, SOURCE_BYTES, MALLOC_CAP_SPIRAM);
        if (!sources[i])
            return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < LCD_BUFFERS; i++)
    {
        buffers[i] = heap_caps_aligned_calloc(LCD_ALIGN, 1, LCD_BYTES,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!buffers[i])
            return ESP_ERR_NO_MEM;
        status_rows[i] = heap_caps_calloc(2, P4_NANO_OSD_ROWS * LCD_WIDTH * 2,
                MALLOC_CAP_SPIRAM);
        if (!status_rows[i])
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

    p4_nano_osd_init();
    if (xTaskCreatePinnedToCore(lcd_task, "pcsx_lcd", 3072, NULL,
            tskIDLE_PRIORITY + 5, &task, LCD_TASK_CORE) != pdPASS)
        return ESP_ERR_NO_MEM;
#if CONFIG_PCSX_GPU_THREAD_VOUT
    /* Converted frames come from CPU1, which also renders; scales start on CPU0. */
    if (xTaskCreatePinnedToCore(output_main, "pcsx_output", 3072, NULL,
            tskIDLE_PRIORITY + 5, &output_task, OUTPUT_TASK_CORE) != pdPASS)
        return ESP_ERR_NO_MEM;
#endif

    ESP_LOGI(TAG, "ST7789 %ux%u, SPI %u MHz, PPA scaling, status overlay", LCD_WIDTH, LCD_HEIGHT,
            CONFIG_PCSX_LCD_SPI_MHZ);
    return ESP_OK;
}
