/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_control.h"
#include "pcsx_profile.h"
#include "pcsx_vram.h"
#include "plugin_lib.h"
#include "gpu.h"
#include "gpu_async.h"

struct rearmed_cbs pl_rearmed_cbs;
static uint32_t frame_count, output_clock, next_index;
static uint16_t buffers[2][640 * 512];
static uint16_t vram[1024 * 512 + 1024];
static struct { int index; unsigned width, height; size_t pitch; uint32_t frame; } submitted;
static uint32_t convert_age;
static uint32_t wait_us, vram_windows, vram_on, vram_changes, vram_trials, vram_kept;
static uint32_t prefetch_calls;
int64_t mock_time;
static bool prefetch_ok = true, prefetch_on;

bool pcsx_board_frame_output(void) { return true; }

uint32_t pcsx_threads_wait_us(void) { return wait_us; }

/* Rule pins of pcsx_control.c */
static int pins[2] = {-1, -1};
int pcsx_control_rule_pin(enum pcsx_control_rule rule) { return pins[rule]; }

/* Other hardware for 15-bit rows: the C convert, or a refusal that leaves
   the first row partly written. hw_frames counts the profile's 1s. */
void bgr555_to_rgb565(void *dst, const void *src, int pixels);
static uint32_t hw_calls, hw_outputs, hw_frames;
static bool hw_ok = true;
static struct { unsigned offset, stride; int w, h; size_t pitch; } hw_last;

bool pcsx_board_convert_bgr555(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    hw_calls++;
    hw_last.offset = offset;
    hw_last.stride = stride;
    hw_last.w = w;
    hw_last.h = h;
    hw_last.pitch = pitch;
    if (!hw_ok || (w & 1))
    {
        memset(dst, 0x5a, w);
        return false;
    }
    for (int y = 0; y < h; y++)
        bgr555_to_rgb565(dst + y * pitch, vram + (offset + y * stride) % PCSX_VRAM_BYTES, w);
    return true;
}

bool pcsx_board_prefetch_vram(bool on)
{
    prefetch_calls++;
    if (prefetch_ok)
        prefetch_on = on;
    return prefetch_ok;
}

int pcsx_board_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    /* Frames pass while waiting for a buffer. */
    output_clock += 3;
    *pixels = buffers[next_index];
    *pitch = width * 2;
    return next_index;
}

void pcsx_board_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame)
{
    submitted.index = index;
    submitted.width = width;
    submitted.height = height;
    submitted.pitch = pitch;
    submitted.frame = frame;
}

void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value)
{
    if (event == PCSX_PROFILE_OUT_CONVERT_AGE)
        convert_age = value;
    if (event == PCSX_PROFILE_OUT_VRAM_WINDOW)
    {
        vram_windows++;
        vram_on += value;
    }
    if (event == PCSX_PROFILE_OUT_VRAM_CHANGE)
        vram_changes++;
    if (event == PCSX_PROFILE_OUT_CONVERT_HW)
    {
        hw_outputs++;
        hw_frames += value;
    }
    if (event == PCSX_PROFILE_OUT_VRAM_TRIAL)
    {
        vram_trials++;
        vram_kept += value;
    }
}
void pcsx_profile_output_clock(uint32_t frame) { output_clock = frame; }
/* CPU1 idle time for the rule */
static uint32_t idle_total;
static int esp_cpu_get_core_id(void) { return 1; }
static uint32_t ulTaskGetIdleRunTimeCounterForCore(int core) { return idle_total; }
uint32_t pcsx_profile_output_age(uint32_t frame) { return output_clock - frame; }
bool pcsx_profile_quiet(void) { return false; }
void pcsx_profile_skip_log(void) {}

#include "pcsx_vout.c"

/* The real request path, with the queue replaced by a direct call. */
void gpu_async_flip(struct psx_gpu *gpu,
        void (*flip)(const struct pl_vout_frame *frame), const struct pl_vout_frame *frame)
{
    flip(frame);
}

static void set_mode(int w, int h, int raw_w, int raw_h, int bpp) {}

struct psx_gpu gpu;

#include "vout_pl.c"

static uint16_t pixel(int x, int y)
{
    return (x * 7 + y * 13) & 0x7fff;
}

static uint16_t rgb565(uint16_t p)
{
    return (p & 0x1f) << 11 | (p & 0x3e0) << 1 | (p & 0x7c00) >> 10;
}

static uint16_t out(int index, int x, int y)
{
    return buffers[index][y * submitted.pitch / 2 + x];
}

static void show(int index, int w, int h, int src_y)
{
    gpu.screen.hres = gpu.screen.w = w;
    gpu.screen.vres = gpu.screen.h = h;
    next_index = index;
    vout_update(&gpu, 0, src_y);
}

static int dims_changed;

static void flip_frame(int index, const void *source, int offset, int bgr24,
        int x, int y, int w, int h, int out_w, int out_h)
{
    struct pl_vout_frame frame = {source, offset, bgr24, x, y, w, h, dims_changed,
        out_w, out_h, w, 0, frame_count};
    next_index = index;
    pl_rearmed_cbs.pl_vout_flip_async(&frame);
}

/* frames per window of pcsx_gpu_limit.c */
#define WINDOW 16

/* Frames of 10 ms with this CPU0 wait and CPU1 idle time each */
static void run_frames(int frames, uint32_t wait, uint32_t idle)
{
    for (int i = 0; i < frames; i++, frame_count++)
    {
        wait_us += wait;
        idle_total += idle;
        mock_time += 10000;
        flip_frame(0, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    }
}

/* Windows until the next trial has started, at most 64 */
static void run_until_trial(uint32_t wait, uint32_t idle)
{
    for (int i = 0; i < 64 && !gpu_limit.trying; i++)
        run_frames(WINDOW, wait, idle);
    assert(gpu_limit.trying);
}

int main(void)
{
    unsigned width, height;
    uint8_t *vram8 = (uint8_t *)vram;

    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 1024; x++)
            vram[y * 1024 + x] = pixel(x, y);
    pl_rearmed_cbs.gpu_frame_count = &frame_count;
    pl_rearmed_cbs.pl_vout_set_mode = set_mode;
    pcsx_vout_init();
    assert(pcsx_vout_async() && pl_rearmed_cbs.pl_vout_flip_async);
    vout_set_config(&pl_rearmed_cbs);
    gpu.vram = vram;
    gpu.async = (struct psx_gpu_async *)&gpu;
    gpu.state.frame_count = &frame_count;

    /* The request keeps its frame; ages use frames finished since then. */
    frame_count = 998;
    output_clock = 998;
    show(0, 320, 240, 0);
    assert(submitted.frame == 998 && convert_age == 0);
    assert(submitted.width == 320 && submitted.height == 240 && submitted.pitch == 640);
    assert(out(0, 5, 7) == rgb565(pixel(5, 7)));
    assert(!pcsx_vout_frames(&width, &height) || (width == 320 && height == 240));
    assert(output_clock == 998);
    output_clock = 1000;
    /* 15-bit rows go to other hardware */
    assert(hw_calls == 1 && hw_last.offset == 0 && hw_last.stride == 2048);
    assert(hw_last.w == 320 && hw_last.h == 240 && hw_last.pitch == 640);
    assert(hw_outputs == 1 && hw_frames == 1);

    /* Downscaled 640x480 halves both sizes and reads the drawn even lines. */
    gpu.state.downscale_enable = 1;
    show(0, 640, 480, 1);
    assert(submitted.width == 320 && submitted.height == 240 && convert_age == 2);
    for (int y = 0; y < 240; y += 47)
        for (int x = 0; x < 320; x += 31)
            assert(out(0, x, y) == rgb565(pixel(x * 2, 2 + y * 2)));
    assert(pcsx_vout_frames(&width, &height) && width == 320 && height == 240);
    assert(hw_calls == 1 && hw_outputs == 2 && hw_frames == 1);

    /* 512 pixels pick the nearest source pixels. */
    static const int picks[10] = {0, 2, 4, 5, 7, 8, 10, 12, 13, 15};
    show(1, 512, 480, 0);
    assert(submitted.width == 320 && submitted.height == 240);
    for (int i = 0; i < 20; i++)
        assert(out(1, i, 3) == rgb565(pixel(i / 10 * 16 + picks[i % 10], 6)));
    assert(hw_calls == 1);

    /* Narrower frames keep their width and halve their height. */
    show(1, 368, 480, 0);
    assert(submitted.width == 368 && submitted.height == 240);
    assert(out(1, 367, 239) == rgb565(pixel(367, 478)));
    assert(hw_calls == 2 && hw_last.w == 368 && hw_last.h == 240 && hw_last.stride == 4096);

    /* Downscaled 24-bit frames pick every other pixel of the drawn lines. */
    gpu.status = PSX_GPU_STATUS_RGB24;
    show(1, 640, 480, 0);
    assert(submitted.width == 320 && submitted.height == 240);
    for (int y = 0; y < 240; y += 59)
        for (int x = 0; x < 320; x += 37)
        {
            const uint8_t *p = vram8 + y * 2 * 2048 + x * 2 * 3;
            assert(out(1, x, y) == ((p[0] & 0xf8) << 8 | (p[1] & 0xfc) << 3 | p[2] >> 3));
        }
    gpu.status = 0;
    assert(hw_calls == 2);

    /* Without downscaling the full frame is read. */
    gpu.state.downscale_enable = 0;
    show(0, 640, 480, 1);
    assert(submitted.width == 640 && submitted.height == 480);
    assert(out(0, 639, 1) == rgb565(pixel(639, 2)));
    assert(out(0, 0, 479) == rgb565(pixel(0, 480)));
    assert(hw_calls == 3 && hw_last.w == 640 && hw_last.h == 480 && hw_last.stride == 2048);

    /* A new layout clears the buffer. */
    memset(buffers, 0xaa, sizeof(buffers));
    flip_frame(0, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    assert(out(0, 8, 4) == rgb565(pixel(32, 0)));
    assert(out(0, 0, 0) == 0 && out(0, 319, 239) == 0);

    /* The same layout keeps the borders, even with dims_changed; the other
       buffer is cleared once. */
    buffers[0][0] = 0xaaaa;
    dims_changed = 1;
    flip_frame(0, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    dims_changed = 0;
    assert(buffers[0][0] == 0xaaaa);
    pcsx_vout_reset();
    assert(!pcsx_vout_frames(&width, &height));
    flip_frame(0, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    assert(buffers[0][0] == 0);
    flip_frame(1, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    assert(buffers[1][0] == 0);

    /* Interlaced lines skip every other VRAM line. */
    flip_frame(1, vram, 0, 0, 0, 0, 640, 480, 640, 240);
    assert(out(1, 3, 1) == rgb565(pixel(3, 2)));

    /* Lines that wrap at the right edge get a second blit at the left, on
       the CPU. */
    uint32_t calls = hw_calls;
    flip_frame(1, vram, 1000 * 2, 0, 0, 0, 320, 2, 320, 240);
    assert(out(1, 10, 1) == rgb565(pixel(1010, 1)));
    assert(out(1, 30, 1) == rgb565(pixel(6, 1)));
    assert(hw_calls == calls);

    /* Rows that other hardware refuses are converted by the CPU. */
    hw_ok = false;
    flip_frame(1, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    assert(hw_calls == calls + 1 && out(1, 8, 4) == rgb565(pixel(32, 0)));
    assert(out(1, 311, 227) == rgb565(pixel(32 + 303, 223)));
    hw_ok = true;

    /* 24-bit lines count 3 bytes per pixel. */
    memcpy(vram8, (const uint8_t[]){0xf8, 0xfc, 0xf8, 0x08, 0x04, 0x10}, 6);
    flip_frame(1, vram, 0, 1, 0, 0, 320, 1, 320, 240);
    assert(out(1, 0, 0) == 0xffff && out(1, 1, 0) == (1 << 11 | 1 << 5 | 2));
    vram[0] = pixel(0, 0);
    vram[1] = pixel(1, 0);
    vram[2] = pixel(2, 0);

    /* A blank clears and forgets the layout, so the next frame clears too. */
    memset(buffers[0], 0xaa, sizeof(buffers[0]));
    flip_frame(0, NULL, 0, 0, 0, 0, 320, 240, 320, 240);
    assert(out(0, 0, 0) == 0 && out(0, 100, 100) == 0);
    buffers[0][0] = 0xaaaa;
    flip_frame(0, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    assert(buffers[0][0] == 0);

    /* A window of frames with CPU0 waits asks for VRAM prefetch; the trial
       runs on, off, off, on window by window, and the state with the
       shorter frames stays (here all frames take 10 ms: off). */
    assert(!prefetch_calls && !vram_on);
    pcsx_vout_reset();
    run_frames(5 * WINDOW + 1, 2000, 0);
    assert(prefetch_calls == 4 && !prefetch_on && vram_changes == 4);
    assert(vram_windows == 5 && vram_on == 2 && vram_trials == 1 && vram_kept == 0);

    /* A refused change ends the trial: the next window starts in the state
       VRAM has, and no window counts for a state it did not have. */
    run_until_trial(2000, 0);
    assert(gpu_limit.on && prefetch_on);
    prefetch_ok = false;
    run_frames(WINDOW, 2000, 0);
    assert(prefetch_on && !gpu_limit.on && gpu_limit.trying);
    run_frames(WINDOW, 2000, 0);
    assert(gpu_limit.on && prefetch_on && !gpu_limit.trying);
    assert(!gpu_limit.sum_off && !gpu_limit.wait_off);
    prefetch_ok = true;

    /* A reset from the frontend task during a trial: the GPU thread starts
       the next window in the state VRAM has. Here CPU1 idles, so the trial
       asks for prefetch off. */
    run_until_trial(0, 3000);
    assert(!gpu_limit.on && !prefetch_on);
    pcsx_vout_reset();
    run_frames(1, 0, 3000);
    assert(gpu_limit.on == prefetch_on && !gpu_limit.trying);

    /* A refused change at the end of a trial: no trial result counts, and
       the next window starts in the state VRAM has. Equal frames end the
       trial off; going off from its last window is refused. */
    run_until_trial(2000, 0);
    assert(gpu_limit.on && prefetch_on);
    uint32_t trials = vram_trials;
    run_frames(3 * WINDOW, 2000, 0);
    assert(gpu_limit.trying && gpu_limit.on && prefetch_on);
    prefetch_ok = false;
    run_frames(WINDOW, 2000, 0);
    assert(!gpu_limit.trying && !gpu_limit.on && prefetch_on && vram_trials == trials);
    run_frames(WINDOW, 2000, 0);
    assert(gpu_limit.on && prefetch_on && vram_trials == trials);
    prefetch_ok = true;

    /* Pinned VRAM prefetch: no trials, the state as pinned; auto gives the
       decision back */
    pcsx_vout_reset();
    pins[PCSX_RULE_PREFETCH] = 1;
    uint32_t pin_calls, changes = vram_changes;
    run_frames(20 * WINDOW, 0, 3000);
    assert(prefetch_on && !gpu_limit.trying && vram_changes - changes <= 1);
    pin_calls = prefetch_calls;
    pins[PCSX_RULE_PREFETCH] = 0;
    run_frames(20 * WINDOW, 2000, 0);
    assert(!prefetch_on && !gpu_limit.trying && prefetch_calls == pin_calls + 1);
    pins[PCSX_RULE_PREFETCH] = -1;
    for (int i = 0; i < 256 && !gpu_limit.trying; i++)
        run_frames(WINDOW, 2000, 0);
    assert(gpu_limit.trying);

    puts("vout OK");
    return 0;
}
