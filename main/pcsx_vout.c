/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Frames converted on the GPU thread, in order with its drawing. The frame
   buffer of the frontend task is not used then. */

#include "pcsx_vout.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_gpu_limit.h"
#include "pcsx_profile.h"
#include "pcsx_threads.h"
#include "pcsx_vram.h"
#include "sdkconfig.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include "cspace.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "plugin_lib.h"

/* Layouts kept for this many board buffers; others are cleared each time. */
#define LAYOUTS 4

struct layout
{
    int x, y, w, h, out_w, out_h;
};

static bool enabled;
static uint32_t converted, seen;
static unsigned last_width, last_height;
#if CONFIG_PCSX_GPU_THREAD_VOUT && CONFIG_PCSX_VIDEO_RGB565 && CONFIG_PCSX_VIDEO_OUTPUT
/* Area last drawn into each buffer; borders stay black until it changes. */
static struct layout drawn[LAYOUTS];
static struct pcsx_gpu_limit gpu_limit;
/* limit_reset: set by the frontend task, taken by the GPU thread */
static bool vram_prefetch, limit_reset;

/* Run time of the idle and board tasks on this core. Their counters are
   current while this task runs; interrupts are not separated. */
static uint32_t other_time(void)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_USE_TRACE_FACILITY
    TaskHandle_t tasks[] = {pcsx_board_frame_task(), pcsx_board_audio_task()};
    uint32_t time = ulTaskGetIdleRunTimeCounterForCore(esp_cpu_get_core_id());

    for (unsigned i = 0; i < sizeof(tasks) / sizeof(tasks[0]); i++)
        if (tasks[i])
        {
            TaskStatus_t status;
            vTaskGetInfo(tasks[i], &status, pdFALSE, eReady);
            time += status.ulRunTimeCounter;
        }
    return time;
#else
    return 0;
#endif
}

#if CONFIG_PCSX_VRAM_PREFETCH_TRACE
/* Debug: windows of the rule, logged after a quiet range */
#define TRACE_WINDOWS 256
struct trace_window
{
    uint32_t frame, wait, idle, frame_us;
    uint8_t was_on, on, trying;
    int8_t trial;
};
static EXT_RAM_BSS_ATTR struct trace_window trace[TRACE_WINDOWS];
static EXT_RAM_BSS_ATTR unsigned trace_n, trace_lost;

static void trace_log(void)
{
    if (!trace_n || pcsx_profile_quiet())
        return;
    for (unsigned i = 0; i < trace_n; i++)
    {
        const struct trace_window *w = &trace[i];
        ESP_LOGI("pcsx", "VRAM_TRACE %u frame=%"PRIu32" was=%u on=%u trying=%u trial=%d wait=%"
                PRIu32" idle=%"PRIu32" frame_us=%"PRIu32, i, w->frame, w->was_on, w->on,
                w->trying, w->trial, w->wait, w->idle, w->frame_us);
    }
    if (trace_lost)
        ESP_LOGI("pcsx", "VRAM_TRACE %u windows not kept", trace_lost);
    trace_n = trace_lost = 0;
}
#endif

/* VRAM prefetch while the GPU limits the frame rate. This thread also runs
   the VRAM fills. */
static void check_gpu_limit(uint32_t frame)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    uint32_t idle = ulTaskGetIdleRunTimeCounterForCore(esp_cpu_get_core_id());
#else
    uint32_t idle = 0;
#endif
    if (__atomic_exchange_n(&limit_reset, false, __ATOMIC_ACQUIRE))
        pcsx_gpu_limit_reset(&gpu_limit);
    /* pinned for a measurement: the rule waits */
    int pin = pcsx_control_rule_pin(PCSX_RULE_PREFETCH);
    if (pin >= 0)
    {
        if (pin != vram_prefetch && pcsx_board_prefetch_vram(pin))
            vram_prefetch = pin;
        pcsx_gpu_limit_reset(&gpu_limit);
        gpu_limit.trying = false;
        return;
    }
    int limited = pcsx_gpu_limit_update(&gpu_limit, vram_prefetch, frame, pcsx_threads_wait_us(),
            idle, esp_timer_get_time());

#if CONFIG_PCSX_VRAM_PREFETCH_TRACE
    trace_log();
    if (limited >= 0)
    {
        if (trace_n < TRACE_WINDOWS)
            trace[trace_n++] = (struct trace_window){frame, gpu_limit.last_wait,
                gpu_limit.last_idle, gpu_limit.last_frame_us, vram_prefetch, limited,
                gpu_limit.trying, gpu_limit.trial};
        else
            trace_lost++;
    }
#endif
    if (limited < 0)
        return;
    if (limited != vram_prefetch)
    {
        int64_t start = esp_timer_get_time();
        if (pcsx_board_prefetch_vram(limited))
        {
            vram_prefetch = limited;
            pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_CHANGE, esp_timer_get_time() - start);
        }
    }
    pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_WINDOW, vram_prefetch);
    if (!vram_prefetch && !gpu_limit.trying)
        pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_OFF_WAIT, gpu_limit.last_wait);
    /* A trial result counts once its state is in place. */
    if (gpu_limit.trial < 0 || limited != vram_prefetch)
        return;
    pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_TRIAL, gpu_limit.trial);
    if (pcsx_profile_quiet())
        pcsx_profile_skip_log();
    else
        ESP_LOGI("pcsx", "VRAM prefetch %s after a trial at frame %"PRIu32": %"PRIu32" us per "
                "frame with it, %"PRIu32" without", vram_prefetch ? "on" : "off", frame,
                gpu_limit.trial_on_us, gpu_limit.trial_off_us);
}

/* Output size of the libretro frontend with scale_hires (narrow panels). */
static void output_size(const struct pl_vout_frame *frame, int *width, int *height)
{
    *width = frame->out_w;
    *height = frame->out_h;
    if (frame->downscale)
    {
        if (frame->mode_w >= 512 - 4 && *width > 320)
            *width = 320;
        if (*height > 256)
            *height /= 2;
    }
}

/* Source bytes of one line from offset. Past the end of its row the line goes
   on at the start of the next row, as in unpadded VRAM (gpulib allocates rows
   past 512). */
static const uint8_t *vram_line(const uint8_t *vram, int offset, int bytes)
{
    static EXT_RAM_BSS_ATTR uint8_t line[3 * 1024];
    const int row = PCSX_VRAM_ROW * 2;
    int first = 2048 - offset % row;

    if (row == 2048 || first >= bytes)
        return vram + offset;
    if (bytes > (int)sizeof(line))
        bytes = sizeof(line);
    memcpy(line, vram + offset, first);
    memcpy(line + first, vram + offset - offset % row + row, bytes - first);
    return line;
}

/* Mirrors the RGB565 path of the libretro frontend. */
static void convert(uint8_t *dest, size_t pitch, const struct pl_vout_frame *frame,
        int out_w, int out_h)
{
    void (*blit)(void *dst, const void *src, int pixels) =
            frame->bgr24 ? bgr888_to_rgb565 : bgr555_to_rgb565;
    const uint8_t *vram = frame->vram;
    int bytes = frame->bgr24 ? 3 : 2;
    /* rows PCSX_VRAM_ROW halfwords apart; offsets wrap at 512 rows */
    const int row = PCSX_VRAM_ROW * 2, size = PCSX_VRAM_BYTES;
    int offset = frame->vram_offset, stride = row, h = frame->h;
    int w = frame->w < out_w ? frame->w : out_w;

    if (out_w == 320 && frame->mode_w >= 640 - 4)
        blit = frame->bgr24 ? bgr888_to_rgb565_640_to_320 : bgr555_to_rgb565_640_to_320;
    else if (out_w == 320 && frame->mode_w >= 512 - 4)
        blit = frame->bgr24 ? bgr888_to_rgb565_512_to_320 : bgr555_to_rgb565_512_to_320;
    /* Interlaced or downscaled frames read every other line. */
    if (h >= out_h * 3 / 2)
    {
        stride = 2 * row;
        h /= 2;
    }
    if (h > out_h)
        h = out_h;
    dest += frame->x * 2 + frame->y * pitch;
    /* 15-bit rows that do not wrap at the right edge: other hardware first */
    bool hw = blit == bgr555_to_rgb565 && offset % row + frame->w * 2 <= 2048 &&
            pcsx_board_convert_bgr555(dest, pitch, vram, offset, stride, w, h);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT_HW, hw);
    if (hw)
        return;
    for (int i = 0; i < h; i++, dest += pitch)
    {
        blit(dest, vram_line(vram, offset, frame->w * bytes), w);
        offset = (offset + stride) % size;
    }

    /* Lines that wrap at the right edge of VRAM. */
    int wrapped = offset % row + frame->w * bytes - 2048;
    if (wrapped > 0)
    {
        w = wrapped / bytes;
        offset = (offset + size - h * stride % size) % size;
        offset -= offset % row;
        dest -= pitch * h;
        dest += (frame->w - w) * 2;
        for (int i = 0; i < h; i++, dest += pitch)
        {
            blit(dest, vram + offset, w);
            offset = (offset + stride) % size;
        }
    }
}

static void flip(const struct pl_vout_frame *frame)
{
    int64_t start = esp_timer_get_time();
    int out_w, out_h;
    void *pixels;
    size_t pitch;

    check_gpu_limit(frame->frame);
    output_size(frame, &out_w, &out_h);
    const struct layout layout = {frame->x, frame->y, frame->w, frame->h, out_w, out_h};
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT_AGE, pcsx_profile_output_age(frame->frame));
    int index = pcsx_board_frame_acquire(out_w, out_h, &pixels, &pitch);
    if (index < 0)
        return;
    pcsx_profile_output(PCSX_PROFILE_OUT_WAIT, esp_timer_get_time() - start);
    /* dims_changed is set whenever the game writes the display range, often
       every frame; the layout of each buffer shows real changes. */
    if (!frame->vram || index >= LAYOUTS || memcmp(&drawn[index], &layout, sizeof(layout)) != 0)
    {
        int64_t clear = esp_timer_get_time();
        memset(pixels, 0, pitch * out_h);
        if (index < LAYOUTS)
            drawn[index] = layout;
        pcsx_profile_output(PCSX_PROFILE_OUT_CLEAR, esp_timer_get_time() - clear);
    }
    if (frame->vram)
    {
        uint32_t others = other_time();
        int64_t blit = esp_timer_get_time();
        convert(pixels, pitch, frame, out_w, out_h);
        uint32_t elapsed = esp_timer_get_time() - blit;
        others = other_time() - others;
        pcsx_profile_output(PCSX_PROFILE_OUT_BLIT, elapsed);
        pcsx_profile_output(PCSX_PROFILE_OUT_BLIT_RUN, elapsed > others ? elapsed - others : 0);
    }
    else if (index < LAYOUTS)
        memset(&drawn[index], 0xff, sizeof(drawn[index]));

    unsigned width = __atomic_load_n(&last_width, __ATOMIC_RELAXED);
    unsigned height = __atomic_load_n(&last_height, __ATOMIC_RELAXED);
    if (width != (unsigned)out_w || height != (unsigned)out_h)
    {
        if (pcsx_profile_quiet())
            pcsx_profile_skip_log();
        else
            ESP_LOGI("pcsx", "Video: %dx%d RGB565 on the GPU thread", out_w, out_h);
        __atomic_store_n(&last_width, out_w, __ATOMIC_RELAXED);
        __atomic_store_n(&last_height, out_h, __ATOMIC_RELAXED);
    }
    pcsx_board_frame_submit(index, out_w, out_h, pitch, frame->frame);
    __atomic_fetch_add(&converted, 1, __ATOMIC_RELAXED);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, esp_timer_get_time() - start);
}

#endif

void pcsx_vout_init(void)
{
#if CONFIG_PCSX_GPU_THREAD_VOUT && CONFIG_PCSX_VIDEO_RGB565 && CONFIG_PCSX_VIDEO_OUTPUT
    /* Crosshairs are not drawn; the frontend keeps them disabled. */
    enabled = pcsx_board_frame_output();
    pl_rearmed_cbs.pl_vout_flip_async = enabled ? flip : NULL;
#endif
}

bool pcsx_vout_async(void)
{
    return enabled;
}

void pcsx_vout_reset(void)
{
#if CONFIG_PCSX_GPU_THREAD_VOUT && CONFIG_PCSX_VIDEO_RGB565 && CONFIG_PCSX_VIDEO_OUTPUT
    memset(drawn, 0xff, sizeof(drawn));
    __atomic_store_n(&limit_reset, true, __ATOMIC_RELEASE);
#endif
    seen = __atomic_load_n(&converted, __ATOMIC_RELAXED);
}

bool pcsx_vout_frames(unsigned *width, unsigned *height)
{
    uint32_t count = __atomic_load_n(&converted, __ATOMIC_RELAXED);
    bool fresh = count != seen;

    seen = count;
    if (enabled)
        pcsx_profile_output_clock(*pl_rearmed_cbs.gpu_frame_count);
    *width = __atomic_load_n(&last_width, __ATOMIC_RELAXED);
    *height = __atomic_load_n(&last_height, __ATOMIC_RELAXED);
    return fresh;
}
