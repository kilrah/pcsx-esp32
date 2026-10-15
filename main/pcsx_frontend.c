/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdkconfig.h"

/* Core compiler macros precede ESP-IDF's guarded definitions. */
#if CONFIG_PCSX_GPU_THREAD
#include "gpu.h"
#include "gpu_async.h"
#endif

#include "pcsx_frontend.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_core_time.h"
#include "pcsx_vout.h"
#include "pcsx_profile.h"
#if CONFIG_PCSX_RV32REC
#include "rv32rec.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libretro.h"

#if CONFIG_PCSX_VIDEO_RGB565
#define VIDEO_RGB565 1
#define VIDEO_FORMAT RETRO_PIXEL_FORMAT_RGB565
#define VIDEO_FORMAT_NAME "RGB565"
#else
#define VIDEO_RGB565 0
#define VIDEO_FORMAT RETRO_PIXEL_FORMAT_XRGB8888
#define VIDEO_FORMAT_NAME "XRGB8888"
#endif

/* Each yield waits for the next tick. */
#define YIELD_INTERVAL_US 100000

static const struct retro_core_option_v2_definition *core_options;

/* Runs in the task watchdog interrupt. */
void esp_task_wdt_isr_user_handler(void)
{
    pcsx_profile_watchdog();
}

static int64_t yield_us;
static uint16_t buttons;
static esp_err_t output_result;
static unsigned video_frames;
static unsigned video_width, video_height;

static void core_log(enum retro_log_level level, const char *format, ...)
{
    static const esp_log_level_t levels[] = {
        [RETRO_LOG_DEBUG] = ESP_LOG_DEBUG, [RETRO_LOG_INFO] = ESP_LOG_INFO,
        [RETRO_LOG_WARN] = ESP_LOG_WARN, [RETRO_LOG_ERROR] = ESP_LOG_ERROR,
    };
    bool known = (unsigned)level < sizeof(levels) / sizeof(levels[0]);
    va_list args;

    if (pcsx_profile_quiet())
    {
        if (known && level < RETRO_LOG_WARN)
        {
            pcsx_profile_skip_log();
            return;
        }
        pcsx_profile_disturb(PCSX_PROFILE_LOG);
    }
    va_start(args, format);
    esp_log_writev(known ? levels[level] : ESP_LOG_ERROR, "pcsx", format, args);
    va_end(args);
}

static bool environment(unsigned command, void *data)
{
    switch (command)
    {
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
        ((struct retro_log_callback *)data)->log = core_log;
        return true;
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        *(unsigned *)data = 2;
        return true;
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
        core_options = ((const struct retro_core_options_v2 *)data)->definitions;
        return true;
    case RETRO_ENVIRONMENT_GET_LANGUAGE:
        *(unsigned *)data = RETRO_LANGUAGE_ENGLISH;
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE:
    {
        struct retro_variable *variable = data;
        variable->value = NULL;
        if (strcmp(variable->key, "pcsx_rearmed_bios") == 0)
        {
            variable->value = "HLE";
            return true;
        }
        if (strcmp(variable->key, "pcsx_rearmed_rgb32_output") == 0)
        {
            variable->value = VIDEO_RGB565 ? "disabled" : "enabled";
            return true;
        }
        /* RGB565 boards have a 320x240 panel; the core halves 512/640-wide
           and interlaced frames during conversion. */
        if (strcmp(variable->key, "pcsx_rearmed_scale_hires") == 0)
        {
            variable->value = VIDEO_RGB565 ? "enabled" : "disabled";
            return true;
        }
        /* Asked only when the core is built with CONFIG_PCSX_GPU_THREAD. */
        if (strcmp(variable->key, "pcsx_rearmed_gpu_thread_rendering") == 0)
        {
            variable->value = "enabled";
            return true;
        }
        for (const struct retro_core_option_v2_definition *option = core_options;
             option && option->key; option++)
        {
            if (strcmp(variable->key, option->key) == 0)
            {
                variable->value = option->default_value;
                return variable->value != NULL;
            }
        }
        return false;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        *(bool *)data = false;
        return true;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool *)data = true;
        return true;
    case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER:
    {
#if CONFIG_PCSX_VIDEO_OUTPUT
        struct retro_framebuffer *fb = data;
        /* Converted frames go to board buffers instead. */
        if (pcsx_vout_async())
            return false;
        void *pixels;
        size_t pitch;
        if (!pcsx_board_framebuffer(fb->width, fb->height, &pixels, &pitch))
            return false;
        fb->data = pixels;
        fb->pitch = pitch;
        fb->format = VIDEO_FORMAT;
        return true;
#else
        return false;
#endif
    }
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
        return *(enum retro_pixel_format *)data == VIDEO_FORMAT;
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
    {
        const struct retro_system_av_info *av = data;
        pcsx_profile_av(av->timing.fps, av->timing.sample_rate, retro_get_region());
        return true;
    }
    case RETRO_ENVIRONMENT_SET_MESSAGE:
        if (pcsx_profile_quiet())
            pcsx_profile_skip_log();
        else
            ESP_LOGI("pcsx", "%s", ((const struct retro_message *)data)->msg);
        return true;
    default:
        return false;
    }
}

static void video_refresh(const void *data, unsigned width, unsigned height, size_t pitch)
{
    if (!data && pcsx_vout_async())
    {
        bool fresh = pcsx_vout_frames(&width, &height);
        pcsx_profile_video(!fresh, width, height);
        return;
    }
    pcsx_profile_video(data == NULL, width, height);
    if (!data || output_result != ESP_OK)
        return;
#if CONFIG_PCSX_VIDEO_OUTPUT
    output_result = pcsx_board_video(data, width, height, pitch);
#endif
    if (output_result == ESP_OK)
    {
        bool changed = !video_frames || width != video_width || height != video_height;
        if (changed && pcsx_profile_quiet())
            pcsx_profile_skip_log();
        else if (changed)
            ESP_LOGI("pcsx", "Video: %ux%u " VIDEO_FORMAT_NAME ", pitch %zu",
                    width, height, pitch);
        video_frames++;
        video_width = width;
        video_height = height;
    }
}

static void audio_sample(int16_t left, int16_t right)
{
    pcsx_profile_audio(1);
}

static size_t audio_batch(const int16_t *data, size_t frames)
{
    pcsx_profile_audio(frames);
    return frames;
}

static void input_poll(void)
{
    int input = pcsx_board_input();
    if (input < 0)
        output_result = ESP_FAIL;
    buttons = input < 0 ? 0 : input;
    if (buttons)
        pcsx_profile_disturb(PCSX_PROFILE_INPUT);
}

static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
    if (port || device != RETRO_DEVICE_JOYPAD || index || id >= 16)
        return 0;
    return (buttons >> id) & 1;
}

static void quiesce(void)
{
#if CONFIG_PCSX_GPU_THREAD
    gpu_async_sync(&gpu);
#endif
}

esp_err_t pcsx_frontend_run(const char *path)
{
    struct retro_system_info info = {0};
    esp_err_t result = ESP_OK;

    if (retro_api_version() != RETRO_API_VERSION)
        return ESP_ERR_NOT_SUPPORTED;

    core_options = NULL;
    buttons = 0;
    output_result = ESP_OK;
    video_frames = 0;
    retro_set_environment(environment);
    retro_set_video_refresh(video_refresh);
    retro_set_audio_sample(audio_sample);
    retro_set_audio_sample_batch(audio_batch);
    retro_set_input_poll(input_poll);
    retro_set_input_state(input_state);
    retro_get_system_info(&info);
    ESP_LOGI("pcsx", "%s %s: initializing core",
            info.library_name, info.library_version);

    retro_init();

    void *ram = retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
    size_t ram_size = retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
    if (ram == NULL || ram_size != 2 * 1024 * 1024 || !esp_ptr_external_ram(ram))
    {
        ESP_LOGE("pcsx", "Invalid core RAM: %p, %zu bytes", ram, ram_size);
        result = ESP_FAIL;
    }
    else
    {
        ESP_LOGI("pcsx", "Core initialized: RAM %zu KiB in PSRAM, free %zu KiB",
                ram_size / 1024, heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    }

    if (result == ESP_OK && path)
    {
        struct retro_game_info game = {.path = path};
        ESP_LOGI("pcsx", "Loading %s", path);
        pcsx_vout_init();
        if (!retro_load_game(&game))
        {
            ESP_LOGE("pcsx", "Game load failed");
            result = ESP_FAIL;
        }
        else
        {
            struct retro_system_av_info av;
            retro_get_system_av_info(&av);
            retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
            ESP_LOGI("pcsx", "Game loaded: %ux%u, %.2f Hz",
                    av.geometry.base_width, av.geometry.base_height, av.timing.fps);
            pcsx_profile_av(av.timing.fps, av.timing.sample_rate, retro_get_region());
            pcsx_core_time_hook();
            output_result = pcsx_profile_start(pcsx_board_profile, pcsx_board_drain_output);
            while (output_result == ESP_OK)
            {
                if (pcsx_control_wait(quiesce))
                    pcsx_profile_reset_window();
                uint64_t io_start = pcsx_profile_io_time();
                int64_t start = esp_timer_get_time();
                retro_run();
                uint32_t run_us = esp_timer_get_time() - start;
                uint64_t io_us = pcsx_profile_io_time() - io_start;
                pcsx_profile_record(PCSX_PROFILE_RUN, run_us);
                uint32_t core_us = io_us < run_us ? run_us - io_us : 0;
                pcsx_profile_record(PCSX_PROFILE_CORE, core_us);
                pcsx_core_time_frame(core_us);
                /* The task watchdog needs the idle task to run. */
                start = esp_timer_get_time();
                if (start - yield_us >= YIELD_INTERVAL_US)
                {
                    vTaskDelay(1);
                    yield_us = esp_timer_get_time();
                    pcsx_profile_record(PCSX_PROFILE_WAIT, yield_us - start);
                }
                else
                    pcsx_profile_record(PCSX_PROFILE_WAIT, 0);
#if CONFIG_PCSX_RV32REC
                uint32_t code_used, code_size, code_flushes;
                rv32rec_code_usage(&code_used, &code_size, &code_flushes);
                pcsx_profile_code_cache(code_used, code_size, code_flushes);
#endif
                if (output_result == ESP_OK)
                    output_result = pcsx_profile_frame();
            }
            result = output_result;
            retro_unload_game();
        }
    }

    retro_deinit();
    core_options = NULL;
    ESP_LOGI("pcsx", "Core shutdown complete");
    return result;
}
