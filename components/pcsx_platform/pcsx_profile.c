/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_profile.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if !CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
#error "PCSX profiling requires ESP timer runtime statistics"
#endif

struct phase
{
    uint64_t total_us;
    uint32_t count, max_us;
};

static struct
{
    struct phase phase[PCSX_PROFILE_PHASES];
    uint32_t frames, video, duplicates, audio_frames;
    uint32_t read_calls, read_bytes, seek_calls, disc_errors;
} window;
static uint32_t total_frames, sequence, width, height, fps_millihz, sample_rate, region;
static int64_t start_us;
static pcsx_profile_sink report_sink;
static configRUN_TIME_COUNTER_TYPE idle[portNUM_PROCESSORS];

void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t duration_us)
{
    struct phase *p = &window.phase[phase];
    p->count++;
    p->total_us += duration_us;
    if (duration_us > p->max_us)
        p->max_us = duration_us;
}

uint64_t pcsx_profile_io_time(void)
{
    return window.phase[PCSX_PROFILE_COPY].total_us
         + window.phase[PCSX_PROFILE_SCALE_WAIT].total_us
         + window.phase[PCSX_PROFILE_VIDEO_RPC].total_us
         + window.phase[PCSX_PROFILE_INPUT_RPC].total_us
         + window.phase[PCSX_PROFILE_DISC_RPC].total_us;
}

void pcsx_profile_disc(enum pcsx_profile_disc_op op, int result)
{
    if (result < 0)
        window.disc_errors++;
    if (op == PCSX_PROFILE_FILE_READ)
    {
        window.read_calls++;
        if (result > 0)
            window.read_bytes += result;
    }
    if (op == PCSX_PROFILE_FILE_SEEK)
        window.seek_calls++;
}

void pcsx_profile_video(bool duplicate, unsigned w, unsigned h)
{
    if (duplicate)
        window.duplicates++;
    else
    {
        window.video++;
        width = w;
        height = h;
    }
}

void pcsx_profile_audio(unsigned frames)
{
    window.audio_frames += frames;
}

void pcsx_profile_av(double fps, double rate, unsigned video_region)
{
    fps_millihz = fps * 1000.0 + 0.5;
    sample_rate = rate + 0.5;
    region = video_region;
}

static esp_err_t report(int64_t now)
{
    static const char *names[] = {
        "run", "core", "cpu", "gte", "gpu", "spu", "mdec", "cd", "vout", "hw",
        "rcnt", "wait", "copy",
        "scale", "scale_wait", "video_rpc", "input_rpc", "disc_rpc", "report"
    };
    char json[3072];
    uint32_t elapsed = now - start_us;
    unsigned cpu[2] = {0, 0};

    for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
    {
        configRUN_TIME_COUNTER_TYPE current = ulTaskGetIdleRunTimeCounterForCore(core);
        uint32_t idle_us = current - idle[core];
        idle[core] = current;
        if (elapsed && idle_us < elapsed)
            cpu[core] = 100 - (uint64_t)idle_us * 100 / elapsed;
    }

    int length = snprintf(json, sizeof(json),
        "{\"version\":1,\"sequence\":%"PRIu32",\"guest_us\":%"PRId64","
        "\"interval_us\":%"PRIu32",\"frames\":%"PRIu32",\"total_frames\":%"PRIu32","
        "\"video\":%"PRIu32",\"duplicates\":%"PRIu32",\"audio_frames\":%"PRIu32","
        "\"read_calls\":%"PRIu32",\"read_bytes\":%"PRIu32",\"seek_calls\":%"PRIu32","
        "\"disc_errors\":%"PRIu32",\"width\":%"PRIu32",\"height\":%"PRIu32","
        "\"fps_millihz\":%"PRIu32",\"sample_rate\":%"PRIu32",\"region\":%"PRIu32","
        "\"video_output\":%u,\"cpu0\":%u,\"cpu1\":%u,"
        "\"sram_free\":%zu,\"sram_min\":%zu,\"sram_block\":%zu,"
        "\"psram_free\":%zu,\"psram_min\":%zu,\"psram_total\":%zu,"
        "\"stack_free\":%u",
        sequence++, now, elapsed, window.frames, total_frames,
        window.video, window.duplicates, window.audio_frames,
        window.read_calls, window.read_bytes, window.seek_calls, window.disc_errors,
        width, height, fps_millihz, sample_rate, region,
#if CONFIG_PCSX_VIDEO_OUTPUT
        1u,
#else
        0u,
#endif
        cpu[0], cpu[1],
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM), esp_psram_get_size(),
        (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (length < 0 || length >= sizeof(json))
        return ESP_ERR_INVALID_SIZE;
    for (unsigned i = 0; i < PCSX_PROFILE_PHASES; i++)
    {
        struct phase *p = &window.phase[i];
        int added = snprintf(json + length, sizeof(json) - length,
                ",\"%s\":{\"count\":%"PRIu32",\"total_us\":%"PRIu64",\"max_us\":%"PRIu32"}",
                names[i], p->count, p->total_us, p->max_us);
        if (added < 0 || added >= sizeof(json) - length)
            return ESP_ERR_INVALID_SIZE;
        length += added;
    }
    if (length + 1 >= sizeof(json))
        return ESP_ERR_INVALID_SIZE;
    json[length++] = '}';

    char disc[16] = "N/A";
#if !CONFIG_PCSX_PROFILE_NO_DISC
    snprintf(disc, sizeof(disc), "%"PRIu32"B", window.read_bytes);
#endif
    const struct phase *copy = &window.phase[PCSX_PROFILE_COPY];
    const struct phase *scale = &window.phase[PCSX_PROFILE_SCALE];
    const struct phase *scale_wait = &window.phase[PCSX_PROFILE_SCALE_WAIT];
    if (elapsed)
        ESP_LOGI("pcsx_profile", "STAT guest_fps=%.2f speed=%.1f%% cpu0=%u%% cpu1=%u%% "
                "frames=%"PRIu32" video=%"PRIu32" dupe=%"PRIu32" cd=%s "
                "copy=%"PRIu64"/%"PRIu32"us scale=%"PRIu64"/%"PRIu32"us "
                "scale_wait=%"PRIu64"/%"PRIu32"us",
                window.frames * 1000000.0 / elapsed,
                window.frames * 100000000000.0 / elapsed / fps_millihz,
                cpu[0], cpu[1], window.frames, window.video, window.duplicates, disc,
                copy->count ? copy->total_us / copy->count : 0, copy->max_us,
                scale->count ? scale->total_us / scale->count : 0, scale->max_us,
                scale_wait->count ? scale_wait->total_us / scale_wait->count : 0,
                scale_wait->max_us);
    if (window.frames)
    {
        /* Milliseconds per executed frame. */
        double ms[PCSX_PROFILE_PHASES];
        for (unsigned i = 0; i < PCSX_PROFILE_PHASES; i++)
            ms[i] = window.phase[i].total_us / 1000.0 / window.frames;
        ESP_LOGI("pcsx_profile", "SPLIT run=%.1f core=%.1f cpu=%.1f gte=%.1f gpu=%.1f "
                "spu=%.1f mdec=%.1f cd=%.1f vout=%.1f hw=%.1f rcnt=%.1f io=%.1f "
                "wait=%.1f ms/frame",
                ms[PCSX_PROFILE_RUN], ms[PCSX_PROFILE_CORE], ms[PCSX_PROFILE_CPU],
                ms[PCSX_PROFILE_GTE], ms[PCSX_PROFILE_GPU], ms[PCSX_PROFILE_SPU],
                ms[PCSX_PROFILE_MDEC], ms[PCSX_PROFILE_CD], ms[PCSX_PROFILE_VOUT],
                ms[PCSX_PROFILE_HW], ms[PCSX_PROFILE_RCNT],
                ms[PCSX_PROFILE_RUN] - ms[PCSX_PROFILE_CORE], ms[PCSX_PROFILE_WAIT]);
    }
    memset(&window, 0, sizeof(window));
    start_us = now;
    esp_err_t result = report_sink(json, length);
    /* Includes sampling, logging and transport; charged to the next window. */
    pcsx_profile_record(PCSX_PROFILE_REPORT, esp_timer_get_time() - now);
    return result;
}

void pcsx_profile_reset_window(void)
{
    memset(&window, 0, sizeof(window));
    start_us = esp_timer_get_time();
    for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
        idle[core] = ulTaskGetIdleRunTimeCounterForCore(core);
}

esp_err_t pcsx_profile_start(pcsx_profile_sink sink)
{
    report_sink = sink;
    total_frames = sequence = width = height = 0;
    pcsx_profile_reset_window();
    return report(start_us);
}

uint32_t pcsx_profile_frame_count(void)
{
    return __atomic_load_n(&total_frames, __ATOMIC_RELAXED);
}

uint32_t pcsx_profile_rate_millihz(void)
{
    return __atomic_load_n(&fps_millihz, __ATOMIC_RELAXED);
}

esp_err_t pcsx_profile_frame(void)
{
    window.frames++;
    __atomic_store_n(&total_frames, total_frames + 1, __ATOMIC_RELAXED);
    int64_t now = esp_timer_get_time();
    return now - start_us >= 2000000 ? report(now) : ESP_OK;
}
