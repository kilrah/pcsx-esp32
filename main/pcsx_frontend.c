/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdkconfig.h"

/* Core compiler macros precede ESP-IDF's guarded definitions. */
#include "gpu.h"
#include "plugin_lib.h"
#if CONFIG_PCSX_GPU_THREAD
#include "gpu_async.h"
#endif

#include "pcsx_frontend.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_core_time.h"
#include "pcsx_frameskip.h"
#include "pcsx_map.h"
#include "pcsx_memcard.h"
#include "pcsx_pace.h"
#include "pcsx_pacing.h"
#include "pcsx_png.h"
#include "pcsx_preview.h"
#include "pcsx_vout.h"
#include "unai_fill.h"
#include "pcsx_profile.h"
#include "pcsx_sleep.h"
#include "pcsx_state.h"
#include "pcsx_threads.h"
#include "pcsx_vram.h"
#if CONFIG_PCSX_RV32REC
#include "rv32rec.h"
#endif
#ifdef PCSX_MDEC_RGB24
#include "mdec_rgb24.h"
#endif
#ifdef PCSX_SPU_MIX
#include "spu_mix.h"
#endif
#include "mdec_run.h"
#include "../plugins/dfsound/spu_config.h"
#if CONFIG_PCSX_MDEC_RUN_SPLIT
#include "mdec_split.h"
#endif

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_rom_crc.h"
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

#if CONFIG_PCSX_STATE_AUTO
#define STATE_AUTO_KCONFIG "on"
#else
#define STATE_AUTO_KCONFIG "off"
#endif

/* Each yield waits for the next tick. */
#define YIELD_INTERVAL_US 1000000

#if CONFIG_PCSX_FRAME_PACING
/* Shorter pacing waits are skipped; later deadlines absorb them. */
#define PACING_MIN_WAIT_US 200
#endif

static const struct retro_core_option_v2_definition *core_options;
static struct pcsx_frameskip frameskip;
/* The stall choice the core last read */
static bool stalls = true;
static enum pcsx_interlace interlace;
/* The core's auto frameskip reads the speaker queue through this. */
static retro_audio_buffer_status_callback_t audio_status;
/* Flip requests and display starts for Auto */
static struct pcsx_frameskip_gpu fskip_gpu;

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
        unsigned threshold;
        uint32_t changes;
        int rate = pcsx_board_frame_rate(&threshold, &changes);

        variable->value = pcsx_frameskip_option(&frameskip, variable->key, rate, threshold,
                changes, pcsx_profile_quiet());
        if (variable->value)
            return true;
        if (strcmp(variable->key, "pcsx_rearmed_ilace_mode") == 0)
        {
            static const char *const modes[PCSX_INTERLACE_MODES] = {
                "progressive", "discard", "bob", "weave",
            };

            interlace = pcsx_board_interlace();
            variable->value = modes[interlace];
            return true;
        }
        if (strcmp(variable->key, "pcsx_rearmed_nostalls") == 0)
        {
            stalls = pcsx_board_stalls();
            variable->value = stalls ? "disabled" : "enabled";
            return true;
        }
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
        /* Reduce high-resolution frames for narrow panels. */
        if (strcmp(variable->key, "pcsx_rearmed_scale_hires") == 0)
        {
            unsigned width, height;

            pcsx_board_panel(&width, &height);
            variable->value = pcsx_frame_halved(width) ? "enabled" : "disabled";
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
    {
        unsigned threshold;
        uint32_t changes;

        int rate = pcsx_board_frame_rate(&threshold, &changes);
        *(bool *)data = pcsx_frameskip_update(&frameskip, rate, changes, pcsx_profile_quiet())
                || pcsx_board_stalls() != stalls || pcsx_board_interlace() != interlace;
        return true;
    }
    case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:
    {
        const struct retro_audio_buffer_status_callback *callback = data;
        /* Auto reads the speaker queue, or frame lateness without sound. */
        audio_status = callback ? callback->callback : NULL;
        return true;
    }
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

/* Set a target's force flag before gpulib decides at a display start,
   then count the skipped image that ended. */
void __real_GPUwriteStatus(uint32_t data);
void __wrap_GPUwriteStatus(uint32_t data)
{
    uint32_t last = gpu.frameskip.last_flip_frame;
    bool active = gpu.frameskip.active;

    if (frameskip.rate > 0 && gpu.frameskip.set && (data >> 24) == 0x05)
    {
        uint32_t gap = *gpu.state.frame_count - last;
        if (gap)
            pl_rearmed_cbs.fskip_force = pcsx_frameskip_target(&frameskip, gap,
                    retro_get_region() == RETRO_REGION_PAL ? 50 : 60);
    }
    __real_GPUwriteStatus(data);
    if (pcsx_frameskip_gpu_display(&fskip_gpu, gpu.frameskip.set, active, gpu.frameskip.active,
            last, gpu.frameskip.last_flip_frame))
        pcsx_profile_skipped_add(1);
}

#if CONFIG_PCSX_GPU_THREAD
/* Flip requests to the GPU thread, timed at entry; the call may wait. */
void __real_gpu_async_flip(struct psx_gpu *gpu,
        const struct pl_vout_async *ops, const struct pl_vout_frame *frame);
#if CONFIG_PCSX_PACE_GPU
/* CPU0's wait inside the flip requests (the queue of flips full): the wait
   the frame-boundary hold can move; frontend task only */
static uint32_t flip_wait_us;
#endif

void __wrap_gpu_async_flip(struct psx_gpu *gpu,
        const struct pl_vout_async *ops, const struct pl_vout_frame *frame)
{
    pcsx_frameskip_gpu_request(&fskip_gpu, esp_timer_get_time());
#if CONFIG_PCSX_PACE_GPU
    uint32_t start = pcsx_threads_wait_us();
#endif
    __real_gpu_async_flip(gpu, ops, frame);
#if CONFIG_PCSX_PACE_GPU
    flip_wait_us += pcsx_threads_wait_us() - start;
#endif
}
#endif

#if CONFIG_PCSX_PACE_GPU
/* Requires queued output and no target, skip in progress or 480-line Weave. */
static bool pace_gate(void)
{
    return pcsx_vout_async() && !gpu.frameskip.active && pcsx_board_frame_rate(NULL, NULL) <= 0
            && !(gpu_ilace_i480(&gpu) && interlace == PCSX_INTERLACE_WEAVE);
}
#endif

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
    pcsx_board_audio_write(data, frames);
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

#ifdef PCSX_MDEC_RGB24
static void rgb24_check(void *unused)
{
    ESP_LOGI("pcsx", "MDEC check on CPU%d", esp_cpu_get_core_id());
    mdec_rgb24_check();
}
#endif

static void drain_work(void)
{
#if CONFIG_PCSX_GPU_THREAD
    gpu_async_sync(&gpu);
#endif
    /* MDEC calls join their worker before returning to the frontend. */
}

/* The display as the GPU registers set it, as the core's vout_update()
   reads them: the picture of a saved state, with GPU work drained. */
static void state_picture(uint8_t *rgb)
{
    int x = gpu.screen.x, y = gpu.screen.y, w = gpu.screen.w, h = gpu.screen.h;
    int src_x = gpu.screen.src_x, src_y = gpu.screen.src_y, skip = 0;
    bool bgr24 = gpu.status & PSX_GPU_STATUS_RGB24;

    if (x < 0)
    {
        w += x;
        skip = -x;
        x = 0;
    }
    if (y < 0)
    {
        h += y;
        src_y -= y;
        y = 0;
    }
    bool ilace = gpu_ilace_i480(&gpu);
    /* The renderer draws only even rows of other hires frames. */
    if (h > 256 && gpu.state.downscale_enable && (src_y & 1) && !(ilace && pcsx_vout_async()))
        src_y++;
    const struct pcsx_preview_frame frame = {
        .blank = w <= 0 || h <= 0 || (gpu.status & PSX_GPU_STATUS_BLANKING),
        .vram_offset = pcsx_preview_offset(src_x, src_y, skip, bgr24, PCSX_VRAM_ROW * 2),
        .bgr24 = bgr24,
        .x = x, .y = y, .w = w, .h = h, .out_w = gpu.screen.hres, .out_h = gpu.screen.vres,
        .downscale = gpu.state.downscale_enable,
        .ilace = ilace,
        .ilace_mode = (enum pcsx_interlace)gpu_ilace_mode(&gpu),
        .field = ilace ? renderer_get_field() : 0,
    };

    pcsx_preview(&frame, (const uint8_t *)gpu.vram, PCSX_VRAM_ROW * 2, rgb);
}

static esp_err_t state_action(bool load, unsigned slot)
{
    esp_err_t result;

    /* A new series of frames for the LCD's choice of core */
    pcsx_board_gpu_wait(0, NULL, true);
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    /* Sound from before the save or load is not played after it. */
    pcsx_board_audio_flush();
    drain_work();
    if (load)
        result = pcsx_state_load(slot);
    else
    {
        /* Without memory the state has no picture. */
        uint8_t *rgb = heap_caps_malloc(PCSX_PNG_RGB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (rgb)
            state_picture(rgb);
        result = pcsx_state_save(slot, rgb);
        heap_caps_free(rgb);
    }
    if (load && result == ESP_OK)
    {
        pcsx_vout_reset();
        /* MDEC counts and the checksum cover the loaded scene. */
        mdec_run_reset();
    }
    if (result != ESP_OK)
        ESP_LOGW("pcsx", "State %s slot %u failed: %s", load ? "load" : "save",
                slot, esp_err_to_name(result));
    yield_us = esp_timer_get_time();
    pcsx_profile_reset_window();
    return result;
}

/* Video RAM once the GPU thread is idle, main RAM, and the MDEC output
   since the game start or the last state load. */
static void range_check(struct pcsx_profile_state *state)
{
    drain_work();
    /* the logical 1024 x 512 VRAM */
    state->vram_crc = 0;
    for (int y = 0; y < 512; y++)
        state->vram_crc = esp_rom_crc32_le(state->vram_crc,
                (const uint8_t *)(gpu.vram + y * PCSX_VRAM_ROW), 1024 * 2);
    state->ram_crc = esp_rom_crc32_le(0, retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM),
            retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM));
#if CONFIG_PCSX_MDEC_CHECKSUM
    state->mdec = true;
    state->mdec_sum = mdec_run_sum(&state->mdec_bytes);
#endif
}

/* The core resets at the start of the next frame, with no GPU work queued;
   pcsx_control logs it after that frame. */
static void reset_action(void)
{
    pcsx_board_gpu_wait(0, NULL, true);
    pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
    pcsx_board_audio_flush();
    drain_work();
    retro_reset();
    yield_us = esp_timer_get_time();
    pcsx_profile_reset_window();
}

static void quiesce(void)
{
    pcsx_board_gpu_wait(0, NULL, true);
    /* Stopped games are silent. */
    pcsx_board_audio_flush();
    drain_work();
#ifdef PCSX_MDEC_RGB24
    uint32_t fast, fallback;

    mdec_rgb24_counts(&fast, &fallback);
    ESP_LOGI("pcsx", "MDEC RGB24 blocks: %"PRIu32" vector, %"PRIu32" C", fast, fallback);
#endif
    uint32_t worker, direct;
    uint64_t wait;

    mdec_run_stats(&worker, &direct, &wait);
    ESP_LOGI("pcsx", "MDEC decoding: %"PRIu32" worker jobs, %"PRIu32" direct jobs, "
            "wait %"PRIu64" cycles, worker stack free %"PRIu32" bytes", worker, direct, wait,
            mdec_run_stack_free());
#if CONFIG_PCSX_MDEC_RUN_SPLIT
    struct mdec_split_stats split;

    mdec_split_stats(&split);
    ESP_LOGI("pcsx", "MDEC split: %"PRIu32" split, fallback %"PRIu32" small, %"PRIu32" core, "
            "%"PRIu32" align, %"PRIu32" size, %"PRIu32" scan, %"PRIu32" overlap; "
            "blocks %"PRIu32" caller, %"PRIu32" worker",
            split.calls[MDEC_SPLIT_DONE], split.calls[MDEC_SPLIT_SMALL],
            split.calls[MDEC_SPLIT_CORE], split.calls[MDEC_SPLIT_ALIGN],
            split.calls[MDEC_SPLIT_SIZE], split.calls[MDEC_SPLIT_SCAN],
            split.calls[MDEC_SPLIT_OVERLAP], split.caller_blocks, split.worker_blocks);
#endif
#if CONFIG_PCSX_MDEC_CHECKSUM
    uint64_t bytes;
    uint32_t sum = mdec_run_sum(&bytes);

    ESP_LOGI("pcsx", "MDEC output: %"PRIu64" bytes, sum %08"PRIx32, bytes, sum);
#endif
}

esp_err_t pcsx_frontend_run(const char *path)
{
    struct retro_system_info info = {0};
    esp_err_t result = ESP_OK;

    if (retro_api_version() != RETRO_API_VERSION)
        return ESP_ERR_NOT_SUPPORTED;

    core_options = NULL;
    audio_status = NULL;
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

    pcsx_map_init();
    retro_init();
    /* Loud mixes clip at full scale; the speaker's DAC volume makes up the
       6 dB. Without a speaker the mix stays as the core sets it. */
    if (pcsx_board_audio())
        spu_config.iVolume = 512;
    mdec_run_init();
#ifdef PCSX_MDEC_RGB24
    /* Where MDEC decoding runs, before any MDEC output; the vector code
       stays off if it fails. */
    mdec_run(rgb24_check, NULL);
#if CONFIG_PCSX_MDEC_RUN_SPLIT
    /* The split worker converts too: checked there after the caller. */
    if (mdec_run_can_fork())
    {
        mdec_run_fork(rgb24_check, NULL);
        mdec_run_join();
    }
#endif
#endif
#ifdef PCSX_SPU_MIX
    /* Check on the task that mixes SPU channels; failure keeps C mixing. */
    spu_mix_check();
#endif
    /* The counts cover the game only. */
    mdec_run_reset();
#if CONFIG_PCSX_MDEC_RUN_SPLIT
    mdec_split_reset();
#endif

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
        unai_fill = pcsx_board_vram_fill;
        if (!retro_load_game(&game))
        {
            ESP_LOGE("pcsx", "Game load failed");
            result = ESP_FAIL;
        }
        else
        {
            struct retro_system_av_info av;
            char state_path[PCSX_STATE_PATH_BYTES], card_path[PCSX_STATE_PATH_BYTES];

            pcsx_board_prefetch(ram, ram_size, gpu.vram, PCSX_VRAM_BYTES);
            /* The card file before any state load; states do not hold it. */
            esp_err_t card_result = pcsx_board_card_path(path, card_path, sizeof(card_path));
            if (card_result == ESP_OK)
                pcsx_memcard_start(card_path, retro_get_memory_data(RETRO_MEMORY_SAVE_RAM),
                        retro_get_memory_size(RETRO_MEMORY_SAVE_RAM));
            else if (card_result == ESP_ERR_INVALID_STATE)
                pcsx_memcard_refuse();
            esp_err_t state_result = pcsx_board_state_path(path, state_path, sizeof(state_path));
            pcsx_state_init(path, state_result == ESP_OK ? state_path : NULL);
            /* The configured slot, else the auto slot when chosen. A boot
               load that restarted the board is not tried again at once. */
            bool auto_save, auto_load;
            pcsx_board_state_auto(&auto_save, &auto_load);
            ESP_LOGI("pcsx", "State auto: save %s, load %s (Kconfig " STATE_AUTO_KCONFIG ")",
                    auto_save ? "on" : "off", auto_load ? "on" : "off");
            int load_slot = CONFIG_PCSX_STATE_LOAD_SLOT >= 0 ? CONFIG_PCSX_STATE_LOAD_SLOT
                    : auto_load ? PCSX_STATE_AUTO_SLOT : -1;
            const char *restarted = pcsx_state_restarted();
            if (load_slot >= 0 && restarted)
                ESP_LOGW("pcsx", "Boot state load skipped after a failed load: %s", restarted);
            else if (load_slot >= 0)
            {
                drain_work();
                state_result = pcsx_state_load(load_slot);
                if (state_result == ESP_OK)
                    pcsx_vout_reset();
                else if (load_slot == PCSX_STATE_AUTO_SLOT && state_result == ESP_ERR_NOT_FOUND)
                    ESP_LOGI("pcsx", "No auto state to load");
                else
                    ESP_LOGW("pcsx", "Boot state load failed: %s", esp_err_to_name(state_result));
            }
            retro_get_system_av_info(&av);
            retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
            ESP_LOGI("pcsx", "Game loaded: %ux%u, %.2f Hz",
                    av.geometry.base_width, av.geometry.base_height, av.timing.fps);
            pcsx_profile_av(av.timing.fps, av.timing.sample_rate, retro_get_region());
            pcsx_core_time_hook();
            pcsx_profile_set_check(range_check);
#if CONFIG_PCSX_FRAME_PACING
            struct pcsx_pacing pacing;
            pcsx_pacing_init(&pacing, av.timing.fps, esp_timer_get_time());
#endif
            double period_us = 1000000.0 / av.timing.fps;
#if CONFIG_PCSX_PACE_GPU
            struct pcsx_pace pace;
            pcsx_pace_reset(&pace);
#endif
            pcsx_frameskip_gpu_reset(&fskip_gpu);
            pcsx_frameskip_target_reset(&frameskip);
            pcsx_board_gpu_wait(0, NULL, true);
            output_result = pcsx_profile_start(pcsx_board_profile, pcsx_board_drain_output);
            while (output_result == ESP_OK)
            {
                if (pcsx_control_wait(quiesce, state_action, reset_action))
                {
                    pcsx_profile_reset_window();
                    /* Sound restarts muted once enough is queued. */
                    pcsx_board_audio_flush();
#if CONFIG_PCSX_FRAME_PACING
                    pcsx_pacing_restart(&pacing, esp_timer_get_time());
#endif
                    pcsx_frameskip_gpu_reset(&fskip_gpu);
                    pcsx_frameskip_target_reset(&frameskip);
#if CONFIG_PCSX_PACE_GPU
                    pcsx_pace_reset(&pace);
#endif
                    pcsx_board_gpu_wait(0, NULL, true);
                }
                if (audio_status && frameskip.rate == PCSX_FRAME_RATE_AUTO)
                {
                    unsigned threshold, occupancy = 100;

                    if (pcsx_board_audio_on())
                        occupancy = pcsx_frameskip_occupancy(pcsx_board_audio_fill(),
                                pcsx_board_audio_stretch());
#if CONFIG_PCSX_FRAME_PACING
                    else
                        occupancy = pcsx_frameskip_late_occupancy(
                                pcsx_pacing_late(&pacing, esp_timer_get_time()),
                                pacing.period_us);
#endif
                    /* GPU pressure: off for Weave of 480 lines, which would keep an
                       old field; samples from before a change are not used. */
                    bool signals = pcsx_vout_async() && !((gpu.status & PSX_GPU_STATUS_INTERLACE)
                            && interlace == PCSX_INTERLACE_WEAVE);
                    occupancy = pcsx_frameskip_gpu_level(&fskip_gpu, occupancy, signals,
                            pcsx_vout_retired(), esp_timer_get_time(), period_us);

                    pcsx_board_frame_rate(&threshold, NULL);
                    audio_status(true, occupancy, occupancy < threshold);
                }
                uint64_t io_start = pcsx_profile_io_time();
#if CONFIG_PCSX_GPU_THREAD
                uint32_t wait_start = pcsx_threads_wait_us();
                pcsx_board_gpu_wait_begin();
#if CONFIG_PCSX_PACE_GPU
                /* While the GPU limits: the wait moved before the frame. It
                   counts in the wait total, so the readers of frame_wait and
                   the GPU-limit rule see the same slack as without it. */
                /* the time first: the clamp's span then covers the snapshot's */
                uint32_t idle_at = esp_timer_get_time(), idle_start = pcsx_threads_gpu_idle_us();
                /* Check for a rate or mode change since the rule ran. */
                uint32_t hold = pace_gate() ? pace.hold : 0, held = hold ? pcsx_threads_hold_us(hold) : 0;
                /* the GPU thread's wait during the hold, for the log */
                uint32_t idle_mid = pcsx_threads_gpu_idle_us();
                uint32_t idle_mid_span = (uint32_t)esp_timer_get_time() - idle_at;
                uint32_t flip_start = flip_wait_us;
#endif
#endif
                uint32_t wait_epoch = fskip_gpu.epoch;
                int64_t start = esp_timer_get_time();
                retro_run();
                uint32_t run_us = esp_timer_get_time() - start;
#if CONFIG_PCSX_PACE_GPU
                /* the ends of W and the GPU thread's idle, with frame_wait's */
                uint32_t idle_end = pcsx_threads_gpu_idle_us(), flip_end = flip_wait_us;
                uint32_t idle_span = (uint32_t)esp_timer_get_time() - idle_at;
#endif
#if CONFIG_PCSX_GPU_THREAD
                uint32_t frame_wait = pcsx_threads_wait_us() - wait_start;
                pcsx_frameskip_gpu_wait(&fskip_gpu, frame_wait, wait_epoch);
                pcsx_board_gpu_wait(frame_wait, pcsx_threads_gpu_task(), false);
#if CONFIG_PCSX_PACE_GPU
                {
                    /* W: the wait in the flip requests; all of retro_run's
                       (frame_wait less the hold, the same counter) for the log */
                    uint32_t flip_wait = flip_end - flip_start;
                    uint32_t raw_wait = frame_wait > held ? frame_wait - held : 0;
                    /* within the time between the two reads, whatever the totals did */
                    int32_t idle_delta = (int32_t)(idle_end - idle_start);
                    int32_t hold_delta = (int32_t)(idle_mid - idle_start);
                    uint32_t idle = idle_delta < 0 ? 0 : (uint32_t)idle_delta > idle_span ? idle_span
                            : (uint32_t)idle_delta;
                    uint32_t hold_idle = !held || hold_delta < 0 ? 0
                            : (uint32_t)hold_delta > idle_mid_span ? idle_mid_span : (uint32_t)hold_delta;
                    bool gate = pace_gate();
                    struct pcsx_pace_params params;

#if CONFIG_PCSX_PACE_GPU_TUNE
                    pcsx_control_pace(&params.margin_us, &params.cap_us);
#else
                    params = (struct pcsx_pace_params){PCSX_PACE_MARGIN_US, PCSX_PACE_CAP_US};
#endif
                    /* the GPU thread's wait for commands in the hold and the
                       frame: a hold too long shows in either (the first commands
                       come late); stray short waits are under the rule's threshold */
                    pcsx_pace_next(&pace, &params, hold, held, flip_wait, idle, gate);
                    if (gate)
                    {
                        const uint32_t none = PCSX_PROFILE_OUTPUT_NONE;
                        uint32_t v[] = {hold, flip_wait, flip_wait < params.margin_us / 2 ? 1 : none,
                                hold && hold == params.cap_us ? 1 : none, !flip_wait ? 1 : none,
                                idle ? idle : none, raw_wait, held > hold ? held - hold : none,
                                pace.ceiled ? 1 : none, hold_idle ? hold_idle : none};
                        pcsx_profile_outputs(PCSX_PROFILE_OUT_PACE_HOLD, v, sizeof(v) / sizeof(v[0]));
                    }
                }
#endif
#else
                pcsx_frameskip_gpu_wait(&fskip_gpu, 0, wait_epoch);
#endif
                uint64_t io_us = pcsx_profile_io_time() - io_start;
                pcsx_profile_record(PCSX_PROFILE_RUN, run_us);
                uint32_t core_us = io_us < run_us ? run_us - io_us : 0;
                pcsx_profile_record(PCSX_PROFILE_CORE, core_us);
                pcsx_core_time_frame(core_us);
                struct pcsx_board_audio_stats speaker;
                if (pcsx_board_audio_stats(&speaker))
                    pcsx_profile_speaker(&speaker);
                pcsx_board_frame_end();
                start = esp_timer_get_time();
#if CONFIG_PCSX_FRAME_PACING
                /* Waits for the frame's start time; the deadlines add whole
                   periods, so the mean rate stays exact. The idle task runs
                   meanwhile. */
                int64_t wait_us = pcsx_pacing_next(&pacing, start, pcsx_board_audio_balance(),
                        pcsx_board_audio_fill());
                if (wait_us >= PACING_MIN_WAIT_US)
                {
                    pcsx_sleep_us(wait_us);
                    yield_us = esp_timer_get_time();
                }
#endif
                /* The task watchdog needs the idle task to run. */
                if (start - yield_us >= YIELD_INTERVAL_US)
                {
                    vTaskDelay(1);
                    yield_us = esp_timer_get_time();
                }
                pcsx_profile_record(PCSX_PROFILE_WAIT, yield_us > start ? yield_us - start : 0);
#if CONFIG_PCSX_RV32REC
                uint32_t code_used, code_size, code_flushes, code_drops, code_compiles;
                rv32rec_code_usage(&code_used, &code_size, &code_flushes, &code_drops,
                        &code_compiles);
                pcsx_profile_code_cache(code_used, code_size, code_flushes, code_drops,
                        code_compiles);
#endif
                if (output_result == ESP_OK)
                    output_result = pcsx_profile_frame();
            }
            result = output_result;
            pcsx_memcard_stop();
            pcsx_board_gpu_wait(0, NULL, true);
            retro_unload_game();
        }
    }

    retro_deinit();
    core_options = NULL;
    audio_status = NULL;
    ESP_LOGI("pcsx", "Core shutdown complete");
    return result;
}
