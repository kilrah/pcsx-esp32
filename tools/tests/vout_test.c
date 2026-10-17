/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pcsx_profile.h"
#include "plugin_lib.h"
#include "gpu.h"
#include "gpu_async.h"

struct rearmed_cbs pl_rearmed_cbs;
static uint32_t frame_count, output_clock, next_index;
static uint16_t buffers[2][640 * 512];
static uint16_t vram[1024 * 512 + 1024];
static struct { int index; unsigned width, height; size_t pitch; uint32_t frame; } submitted;
static uint32_t convert_age;

bool pcsx_board_frame_output(void) { return true; }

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
}
void pcsx_profile_output_clock(uint32_t frame) { output_clock = frame; }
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

    /* Downscaled 640x480 halves both sizes and reads the drawn even lines. */
    gpu.state.downscale_enable = 1;
    show(0, 640, 480, 1);
    assert(submitted.width == 320 && submitted.height == 240 && convert_age == 2);
    for (int y = 0; y < 240; y += 47)
        for (int x = 0; x < 320; x += 31)
            assert(out(0, x, y) == rgb565(pixel(x * 2, 2 + y * 2)));
    assert(pcsx_vout_frames(&width, &height) && width == 320 && height == 240);

    /* 512 pixels pick the nearest source pixels. */
    static const int picks[10] = {0, 2, 4, 5, 7, 8, 10, 12, 13, 15};
    show(1, 512, 480, 0);
    assert(submitted.width == 320 && submitted.height == 240);
    for (int i = 0; i < 20; i++)
        assert(out(1, i, 3) == rgb565(pixel(i / 10 * 16 + picks[i % 10], 6)));

    /* Narrower frames keep their width and halve their height. */
    show(1, 368, 480, 0);
    assert(submitted.width == 368 && submitted.height == 240);
    assert(out(1, 367, 239) == rgb565(pixel(367, 478)));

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

    /* Without downscaling the full frame is read. */
    gpu.state.downscale_enable = 0;
    show(0, 640, 480, 1);
    assert(submitted.width == 640 && submitted.height == 480);
    assert(out(0, 639, 1) == rgb565(pixel(639, 2)));
    assert(out(0, 0, 479) == rgb565(pixel(0, 480)));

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

    /* Lines that wrap at the right edge get a second blit at the left. */
    flip_frame(1, vram, 1000 * 2, 0, 0, 0, 320, 2, 320, 240);
    assert(out(1, 10, 1) == rgb565(pixel(1010, 1)));
    assert(out(1, 30, 1) == rgb565(pixel(6, 1)));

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

    puts("vout OK");
    return 0;
}
