/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdlib.h>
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

/* FreeRTOS on pthreads: a task, its notification and binary semaphores */
#include "freertos/semphr.h"
#include "freertos/task.h"
struct mock_task { pthread_t thread; sem_t notify; void (*fn)(void *); void *arg; };
static void *mock_task_main(void *arg)
{
    struct mock_task *t = arg;
    t->fn(t->arg);
    return NULL;
}
BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack,
        void *arg, UBaseType_t prio, TaskHandle_t *out, BaseType_t core)
{
#ifdef VOUT_TEST_NO_HELPER
    return pdFALSE;
#endif
    struct mock_task *t = calloc(1, sizeof(*t));
    assert(t && core == 0);
    sem_init(&t->notify, 0, 0);
    t->fn = fn;
    t->arg = arg;
    *out = t;
    assert(!pthread_create(&t->thread, NULL, mock_task_main, t));
    pthread_detach(t->thread);
    return pdPASS;
}
static _Thread_local struct mock_task *self_task;
void xTaskNotifyGive(TaskHandle_t t)
{
    sem_post(&((struct mock_task *)t)->notify);
}
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    /* only the helper waits for notifications */
    extern TaskHandle_t helper_for_test(void);
    if (!self_task)
        self_task = helper_for_test();
    sem_wait(&self_task->notify);
    while (clear && !sem_trywait(&self_task->notify)) {}
    return 1;
}
SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    sem_t *s = malloc(sizeof(*s));
    sem_init(s, 0, 0);
    return s;
}
/* gate_start: the helper's start waits until the GPU thread's finish waits
   for the helper (finish before the helper ran) */
static bool gate_start, finish_waits;
static unsigned early_finishes;
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    if (__atomic_load_n(&gate_start, __ATOMIC_ACQUIRE))
    {
        early_finishes++;
        __atomic_store_n(&finish_waits, true, __ATOMIC_RELEASE);
    }
    sem_wait(s);
    return pdTRUE;
}
void vSemaphoreDelete(SemaphoreHandle_t s)
{
    sem_destroy(s);
    free(s);
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    int v;
    sem_getvalue(s, &v);
    if (!v)
        sem_post(s);
    return pdTRUE;
}
static uint32_t frame_count, output_clock, next_index;
static uint16_t buffers[2][640 * 512];
static uint16_t vram[1024 * 512 + 1024];
static struct { int index; unsigned width, height; size_t pitch; uint32_t frame, field; } submitted;
static uint32_t convert_age;
static uint32_t wait_us, vram_windows, vram_on, vram_changes, off_waits, off_wait_total;
static uint32_t prefetch_calls, helper_jobs;
int64_t mock_time;
static bool prefetch_ok = true, prefetch_on;

bool pcsx_board_frame_output(void) { return true; }

uint32_t pcsx_threads_wait_us(void) { return wait_us; }

/* Rule pins of pcsx_control.c */
static int pins[PCSX_RULES] = {-1};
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

/* The convert in two steps: the rows at the start (the mock has no
   transfer), a finish that fails with hw_finish_ok false (the rows partly
   written then) */
static bool hw_finish_ok = true, hw_start_ok = true, hw_running;
static uint32_t hw_starts, hw_finishes;
static uint8_t *hw_dst;

bool pcsx_board_convert_start(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    assert(!hw_running);
    while (__atomic_load_n(&gate_start, __ATOMIC_ACQUIRE)
            && !__atomic_load_n(&finish_waits, __ATOMIC_ACQUIRE))
        sched_yield();
    if (!hw_start_ok)
    {
        /* partly written, as a start that fails after the channels ran */
        memset(dst, 0x5a, w);
        return false;
    }
    if (!pcsx_board_convert_bgr555(dst, pitch, vram, offset, stride, w, h))
        return false;
    hw_starts++;
    hw_running = true;
    hw_dst = dst;
    return true;
}

/* The start in two parts: the write-back on the GPU thread, the start on
   the helper */
static uint32_t hw_write_backs;
static bool helper_owns;
bool pcsx_board_convert_write_back(const uint8_t *vram, unsigned offset, unsigned stride, int w,
        int h)
{
    assert(!hw_running);
    hw_write_backs++;
    return hw_ok && !(w & 1);
}

bool pcsx_board_convert_start_clean(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    bool ok = pcsx_board_convert_start(dst, pitch, vram, offset, stride, w, h);
    __atomic_store_n(&helper_owns, ok, __ATOMIC_RELEASE);
    return ok;
}

bool pcsx_board_convert_done(void)
{
    /* never asked while the helper owns the convert */
    assert(!__atomic_load_n(&helper_owns, __ATOMIC_ACQUIRE));
    return true;
}

bool pcsx_board_convert_finish(uint32_t *dma_us)
{
    assert(hw_running);
    hw_running = false;
    __atomic_store_n(&helper_owns, false, __ATOMIC_RELEASE);
    hw_finishes++;
    *dma_us = 900;
    if (!hw_finish_ok)
        memset(hw_dst, 0x5a, 8);
    return hw_finish_ok;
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
        uint32_t frame, unsigned field)
{
    submitted.index = index;
    submitted.width = width;
    submitted.height = height;
    submitted.pitch = pitch;
    submitted.frame = frame;
    submitted.field = field;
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
    if (event == PCSX_PROFILE_OUT_VRAM_OFF_WAIT)
    {
        off_waits++;
        off_wait_total += value;
    }
    if (event == PCSX_PROFILE_OUT_FLIP_HELPER)
        helper_jobs++;
    if (event == PCSX_PROFILE_OUT_CONVERT_HW)
    {
        hw_outputs++;
        hw_frames += value;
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

TaskHandle_t helper_for_test(void) { return helper; }
/* pending Bob fields go to the helper now (GPU-limited, pinned) */
static bool pending_helper_expected(void) { return pins[PCSX_RULE_PREFETCH] == 1; }

/* The real request path, with the queue replaced by a direct call; a
   pending frame ends at once (nothing more queued). */
static uint32_t pending_flips;

static void async_flip(const struct pl_vout_frame *frame)
{
    const struct pl_vout_async *ops = pl_rearmed_cbs.pl_vout_async;
    int ret = ops->flip(frame);

    if (ret)
    {
        /* the helper (another thread) ends it; else the start ended it */
        if (__atomic_load_n(&gate_start, __ATOMIC_ACQUIRE))
            assert(!ops->done());
        else
            while (!ops->done())
                sched_yield();
        pending_flips++;
        ops->finish(PL_VOUT_END_EMPTY, 0, 0);
        assert(!__atomic_load_n(&hw_running, __ATOMIC_ACQUIRE));
    }
}

void gpu_async_flip(struct psx_gpu *gpu,
        const struct pl_vout_async *ops, const struct pl_vout_frame *frame)
{
    assert(ops == pl_rearmed_cbs.pl_vout_async);
    async_flip(frame);
}

void gpu_async_sync_flips(struct psx_gpu *gpu) {}

static void set_mode(int w, int h, int raw_w, int raw_h, int bpp) {}

struct psx_gpu gpu;

int gpu_ilace_i480(const struct psx_gpu *g) { return 0; }
int gpu_ilace_mode(const struct psx_gpu *g) { return GPU_ILACE_AUTO; }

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
    struct pl_vout_frame frame = {
        .vram = source, .vram_offset = offset, .bgr24 = bgr24, .x = x, .y = y, .w = w,
        .h = h, .dims_changed = dims_changed, .out_w = out_w, .out_h = out_h, .mode_w = w,
        .frame = frame_count,
    };
    next_index = index;
    async_flip(&frame);
}

/* A 480-line (interlaced) frame of a mode_w-wide mode: crop start VRAM
   (x, y0), destination (dx, y), w x h shown */
struct ilace_case
{
    int y0, x, y, h, out_w, out_h;
    bool downscale, bgr24;
    enum pcsx_interlace mode;
    int field, dx, w, mode_w;
};

static void flip_ilace(int index, const struct ilace_case *c)
{
    struct pl_vout_frame frame = {
        .vram = vram, .vram_offset = c->y0 * 2048 + c->x * (c->bgr24 ? 3 : 2), .bgr24 = c->bgr24,
        .x = c->dx, .y = c->y, .w = c->w, .h = c->h, .out_w = c->out_w, .out_h = c->out_h,
        .mode_w = c->mode_w, .downscale = c->downscale, .frame = frame_count, .ilace = 1,
        .ilace_mode = c->mode, .field = c->field,
    };
    next_index = index;
    async_flip(&frame);
}

/* VRAM row y (wrapping at 512) from byte x on, wrapping at the right edge */
static void vram_row(uint8_t *line, int y, int x_bytes, int bytes)
{
    const uint8_t *start = (const uint8_t *)vram + (y & 511) * 2048;
    for (int i = 0; i < bytes; i++)
        line[i] = start[(x_bytes + i) % 2048];
}

/* Display row k of a case as an output row: the crop row at dx of a
   mode-width line, shrunk with it to 320 on a 240-line panel; columns
   outside the crop black. */
static void want_row(uint16_t *out, const struct ilace_case *c, int k, int out_w)
{
    static uint8_t line[2048], mode[640 * 3];
    int bytes = c->bgr24 ? 3 : 2;

    memset(out, 0, out_w * 2);
    vram_row(line, c->y0 + k, c->x * bytes, c->w * bytes);
    if (c->downscale)
    {
        void (*blit)(void *, const void *, int) = c->mode_w == 640
                ? (c->bgr24 ? bgr888_to_rgb565_640_to_320 : bgr555_to_rgb565_640_to_320)
                : (c->bgr24 ? bgr888_to_rgb565_512_to_320 : bgr555_to_rgb565_512_to_320);
        int w = c->w < c->mode_w - c->dx ? c->w : c->mode_w - c->dx;
        memset(mode, 0, sizeof(mode));
        memcpy(mode + c->dx * bytes, line, w * bytes);
        blit(out, mode, out_w);
        return;
    }
    int w = c->w < out_w - c->dx ? c->w : out_w - c->dx;
    (c->bgr24 ? bgr888_to_rgb565 : bgr555_to_rgb565)(out + c->dx, line, w);
}

/* The output of one case from first principles: crop row k is VRAM row
   y0 + k and display row y + k; output row r shows display rows 2r and
   2r + 1 (Progressive: their average; one field: the one of its parity).
   Other rows black, nothing past the output, the board phase. fresh: the
   buffer gets a new layout first; else it keeps the last case's. */
static unsigned ilace_cases;
/* Shrunk full-width cases by [640-wide][24-bit] */
static unsigned ilace_full[2][2];

static void check_ilace(const struct ilace_case *c, bool fresh)
{
    static uint16_t want[640], a[640], b[640];
    int out_w = c->downscale ? 320 : c->out_w, out_h = c->out_h / 2;
    int index = 1;

    if (fresh)
    {
        for (unsigned i = 0; i < 640 * 512; i++)
            buffers[index][i] = 0xa5a5;
        memset(&drawn[index], 0xff, sizeof(drawn[index]));
    }
    memset(ilace_modes, 0x5a, sizeof(ilace_modes));
    flip_ilace(index, c);
    ilace_cases++;
    assert(submitted.width == (unsigned)out_w && submitted.height == (unsigned)out_h);
    for (unsigned i = out_w * out_h; i < 640 * 512; i++)
        assert(buffers[index][i] == 0xa5a5);
    int f = c->mode == PCSX_INTERLACE_BOB ? c->field : 0;
    unsigned phase = (c->y + ((f ^ c->y0) & 1)) & 1;
    assert(submitted.field == (c->mode == PCSX_INTERLACE_BOB ? phase : 0));
    bool written = false;
    for (int r = 0; r < out_h; r++)
    {
        int ka = 2 * r - c->y, kb = ka + 1;
        bool va = ka >= 0 && ka < c->h, vb = kb >= 0 && kb < c->h;
        memset(want, 0, sizeof(want));
        if (c->mode == PCSX_INTERLACE_PROGRESSIVE && (va || vb))
        {
            written = true;
            want_row(want, c, va ? ka : kb, out_w);
            if (va && vb)
            {
                memcpy(a, want, sizeof(a));
                want_row(b, c, kb, out_w);
                for (int x = 0; x < out_w; x++)
                    want[x] = (a[x] & b[x]) + (((a[x] ^ b[x]) & 0xf7de) >> 1);
            }
        }
        else if (c->mode != PCSX_INTERLACE_PROGRESSIVE)
        {
            /* the crop row of this output row with the field's parity */
            int k = va && ((c->y0 + ka) & 1) == f ? ka : vb && ((c->y0 + kb) & 1) == f ? kb : -1;
            if (k >= 0)
            {
                /* row ID: display row y + k is output row r at the phase */
                assert(c->y + k == 2 * r + (int)phase);
                want_row(want, c, k, out_w);
                written = true;
            }
        }
        if (memcmp(&buffers[index][r * out_w], want, out_w * 2))
        {
            printf("case y0=%d x=%d dx=%d y=%d w=%d h=%d mode_w=%d d=%d bgr24=%d mode=%d "
                    "field=%d fresh=%d row %d\n", c->y0, c->x, c->dx, c->y, c->w, c->h,
                    c->mode_w, c->downscale, c->bgr24, c->mode, c->field, fresh, r);
            assert(0);
        }
    }
    /* Shrunk crops use the mode-width lines; full-width rows do not. */
    bool kept = true;
    for (unsigned i = 0; i < sizeof(ilace_modes); i++)
        kept &= ((const uint8_t *)ilace_modes)[i] == 0x5a;
    bool full = c->dx == 0 && c->w >= c->mode_w;
    assert(kept == (!c->downscale || full || !written));
    if (c->downscale && full && written)
        ilace_full[c->mode_w == 640][c->bgr24]++;
}

/* Every mode of 480-line frames: heights, crop rows, starts near 0 and 511,
   both fields, 15 and 24 bits, a start near the right edge of VRAM, both
   panel sizes; destination x and width crops of 640- and 512-wide modes;
   the same buffer again with the other field or mode. */
static void check_interlace(void)
{
    static const int heights[] = {300, 358, 360, 448, 480, 512};
    static const int starts[] = {0, 1, 300, 301, 510, 511};
    static const int ys[] = {0, 1, 16, 32};
    static const struct { int dx, w, mode_w; } spans[] = {
        {0, 640, 640}, {8, 624, 640}, {5, 600, 640}, {8, 496, 512}, {0, 512, 512},
        {0, 496, 512},
    };
    enum pcsx_interlace modes[] = {PCSX_INTERLACE_DISCARD, PCSX_INTERLACE_BOB,
        PCSX_INTERLACE_PROGRESSIVE};

    for (int d = 0; d < 2; d++)
        for (int m = 0; m < 3; m++)
        {
            /* A 480-line panel shows Progressive at full height. */
            if (!d && modes[m] == PCSX_INTERLACE_PROGRESSIVE)
                continue;
            for (unsigned hi = 0; hi < 6; hi++)
                for (unsigned si = 0; si < 6; si++)
                    for (unsigned yi = 0; yi < 4; yi++)
                        for (int field = 0; field < 2; field++)
                        {
                            unsigned sp = (hi + si + yi) % 6;
                            struct ilace_case c = {starts[si], 0, ys[yi], heights[hi], 640,
                                480, d, (hi + si) & 1, modes[m], field, spans[sp].dx,
                                spans[sp].w, spans[sp].mode_w};
                            /* The core gives even x; odd x only tests the shrink phase. */
                            if (!d)
                            {
                                c.mode_w = 640;
                                c.dx &= ~1;
                            }
                            if (c.y + c.h > 512)
                                c.h = 512 - c.y;
                            if (si == 2 && yi == 1)
                                c.x = 600;
                            check_ilace(&c, true);
                        }
        }
    /* The same buffer again: the other field, then other modes, with odd
       destination rows and heights (written rows change). */
    for (int d = 0; d < 2; d++)
        for (int y = 0; y < 2; y++)
        {
            static const struct { enum pcsx_interlace mode; int field; } seq[] = {
                {PCSX_INTERLACE_BOB, 0}, {PCSX_INTERLACE_BOB, 1}, {PCSX_INTERLACE_BOB, 0},
                {PCSX_INTERLACE_PROGRESSIVE, 0}, {PCSX_INTERLACE_DISCARD, 0},
                {PCSX_INTERLACE_PROGRESSIVE, 0}, {PCSX_INTERLACE_BOB, 1},
            };
            for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
            {
                if (!d && seq[i].mode == PCSX_INTERLACE_PROGRESSIVE)
                    continue;
                struct ilace_case c = {0, 0, y, 301, 640, 480, d, false, seq[i].mode,
                    seq[i].field, 0, 640, 640};
                check_ilace(&c, i == 0);
            }
        }
    printf("interlace cases %u\n", ilace_cases);
    /* Bob fields that other hardware converts end after flip() returns
       (pending); a finish that fails leaves the rows to the CPU, with the
       same picture. */
    assert(pending_flips > 0 && hw_starts == pending_flips && hw_finishes == hw_starts);
    uint32_t pendings = pending_flips;
    hw_finish_ok = false;
    for (int d = 0; d < 2; d++)
        for (int y = 0; y < 2; y++)
            for (int field = 0; field < 2; field++)
                for (unsigned si = 0; si < 6; si++)
                {
                    static const int starts[] = {0, 1, 300, 301, 510, 511};
                    struct ilace_case c = {starts[si], 0, y, 301, 640, 480, d, false,
                        PCSX_INTERLACE_BOB, field, 0, 640, 640};
                    check_ilace(&c, true);
                }
    hw_finish_ok = true;
    assert(pending_flips > pendings && hw_finishes == hw_starts && !hw_running);
    /* A start that fails: the CPU converts, no second transfer. 368 wide, so
       the rows reach the start (no shrink). With the helper the GPU thread's
       finish comes before the helper ran and waits for it. */
    uint32_t calls = hw_calls, started = hw_starts;
    unsigned early = early_finishes;
    pendings = pending_flips;
    hw_start_ok = false;
    for (int field = 0; field < 2; field++)
    {
        bool gated = helper && pending_helper_expected();
        __atomic_store_n(&finish_waits, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gate_start, gated, __ATOMIC_RELEASE);
        struct ilace_case c = {0, 0, 0, 301, 368, 480, false, false, PCSX_INTERLACE_BOB, field,
            0, 368, 368};
        check_ilace(&c, true);
        __atomic_store_n(&gate_start, false, __ATOMIC_RELEASE);
    }
    hw_start_ok = true;
    bool gated = helper && pending_helper_expected();
    assert(early_finishes == early + (gated ? 2 : 0));
    assert(hw_starts == started && (gated ? pending_flips == pendings + 2 : 1));
    assert(hw_calls == calls);

    printf("pending Bob fields %u, %u with a failed finish\n", pending_flips,
            pending_flips - pendings);
    /* The full-width shrink of both widths and depths */
    for (int i = 0; i < 4; i++)
        assert(ilace_full[i >> 1][i & 1]);
    printf("full-width shrink cases 512/15 %u 512/24 %u 640/15 %u 640/24 %u\n",
            ilace_full[0][0], ilace_full[0][1], ilace_full[1][0], ilace_full[1][1]);

    /* 480-line panel, Progressive and Weave: all rows as before */
    for (int mode = PCSX_INTERLACE_PROGRESSIVE; mode <= PCSX_INTERLACE_WEAVE;
            mode += PCSX_INTERLACE_WEAVE)
    {
        struct ilace_case c = {0, 0, 0, 480, 640, 480, false, false, mode, 1, 0, 640, 640};
        flip_ilace(0, &c);
        assert(submitted.height == 480 && !submitted.field);
    }
    /* Not interlaced: the field is never passed. */
    flip_frame(0, vram, 64, 0, 8, 4, 304, 224, 320, 240);
    assert(!submitted.field);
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
    assert(pcsx_vout_async() && pl_rearmed_cbs.pl_vout_async);
    printf("flip helper %s\n", helper ? "on" : "off");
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

    /* A window of frames with CPU0 waits turns VRAM prefetch on. It stays
       on while CPU0 waits, and goes off once CPU0 does not wait and CPU1
       idles. */
    assert(!prefetch_calls && !vram_on);
    pcsx_vout_reset();
    run_frames(WINDOW + 1, 2000, 0);
    assert(prefetch_calls == 1 && prefetch_on && vram_changes == 1);
    /* the window that turned it on ran with it off */
    assert(vram_windows == 1 && vram_on == 0);
    assert(off_waits == 1 && off_wait_total == 2000);
    run_frames(8 * WINDOW, 500, 0);
    assert(prefetch_on && vram_changes == 1);
    assert(vram_windows == 9 && vram_on == 8 && off_waits == 1);
    run_frames(4 * WINDOW, 0, 1000);
    assert(prefetch_on && vram_changes == 1);
    run_frames(WINDOW, 0, 3000);
    assert(!prefetch_on && vram_changes == 2);
    /* A change stays 4 windows although CPU0 waits. */
    run_frames(3 * WINDOW, 2000, 0);
    assert(!prefetch_on);
    run_frames(WINDOW, 2000, 0);
    assert(prefetch_on && vram_changes == 3);

    /* A refused change: the next window starts in the state VRAM has, and
       the hold counts from there. */
    prefetch_ok = false;
    uint32_t windows = vram_windows, on = vram_on, offs = off_waits;
    run_frames(4 * WINDOW + 1, 0, 3000);
    assert(prefetch_on && gpu_limit.on && gpu_limit.since == 0 && vram_changes == 3);
    /* windows of a refused change ran with it on */
    assert(vram_windows - windows == vram_on - on && off_waits == offs);
    prefetch_ok = true;
    run_frames(3 * WINDOW, 0, 3000);
    assert(prefetch_on);
    run_frames(WINDOW, 0, 3000);
    assert(!prefetch_on && vram_changes == 4);

    /* A reset from the frontend task (a state load): the first window may
       decide at once. */
    pcsx_vout_reset();
    run_frames(WINDOW + 1, 2000, 0);
    assert(prefetch_on && vram_changes == 5);

    /* Pinned VRAM prefetch: the state as pinned; auto gives the decision
       back */
    pcsx_vout_reset();
    pins[PCSX_RULE_PREFETCH] = 0;
    uint32_t pin_calls = prefetch_calls, changes = vram_changes;
    run_frames(20 * WINDOW, 2000, 0);
    assert(!prefetch_on && prefetch_calls == pin_calls + 1 && vram_changes == changes);
    pins[PCSX_RULE_PREFETCH] = 1;
    run_frames(20 * WINDOW, 0, 3000);
    assert(prefetch_on && prefetch_calls == pin_calls + 2);
    pins[PCSX_RULE_PREFETCH] = -1;
    run_frames(WINDOW + 1, 0, 3000);
    assert(!prefetch_on);

    /* Not GPU-limited: no helper job */
    check_interlace();
    assert(!helper_jobs);
    /* GPU-limited (the prefetch flag, pinned): pending Bob fields go to the
       helper when there is one */
    pins[PCSX_RULE_PREFETCH] = 1;
    uint32_t backs = hw_write_backs;
    check_interlace();
    assert(helper ? helper_jobs > 0 && hw_write_backs > backs : !helper_jobs);
    printf("helper jobs %u\n", helper_jobs);
    pins[PCSX_RULE_PREFETCH] = -1;
    puts("vout OK");
    return 0;
}
