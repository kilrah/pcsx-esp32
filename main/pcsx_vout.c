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
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "plugin_lib.h"

/* Layouts kept for this many board buffers; others are cleared each time. */
#define LAYOUTS 4

struct layout
{
    int x, y, w, h, out_w, out_h;
};

static bool enabled;
static uint32_t converted, seen, retired;
static unsigned last_width, last_height;
#if CONFIG_PCSX_GPU_THREAD_VOUT && CONFIG_PCSX_VIDEO_RGB565 && CONFIG_PCSX_VIDEO_OUTPUT
/* Area last drawn into each buffer; borders stay black until it changes. */
static struct layout drawn[LAYOUTS];
/* Output rows the last 480-line frame shown with half the lines wrote in
   each buffer: first and count; the others stay black. */
static struct { int first, count; } drawn_rows[LAYOUTS];
static struct pcsx_gpu_limit gpu_limit;
/* limit_reset: set by the frontend task, taken by the GPU thread */
static bool vram_prefetch, limit_reset;

/* Run time of the idle and board tasks on this core (the speaker task may
   run on the other one). Their counters are current while this task runs;
   interrupts are not separated. */
static uint32_t other_time(void)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_USE_TRACE_FACILITY
    TaskHandle_t tasks[] = {pcsx_board_frame_task(), pcsx_board_audio_task()};
    uint32_t time = ulTaskGetIdleRunTimeCounterForCore(esp_cpu_get_core_id());

    for (unsigned i = 0; i < sizeof(tasks) / sizeof(tasks[0]); i++)
        if (tasks[i] && xTaskGetCoreID(tasks[i]) == esp_cpu_get_core_id())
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
    uint8_t was_on, on;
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
        ESP_LOGI("pcsx", "VRAM_TRACE %u frame=%"PRIu32" was=%u on=%u wait=%"PRIu32" idle=%"
                PRIu32" frame_us=%"PRIu32, i, w->frame, w->was_on, w->on, w->wait, w->idle,
                w->frame_us);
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
        return;
    }
    /* window statistics belong to the state the window ran in */
    bool was_on = vram_prefetch;
    int limited = pcsx_gpu_limit_update(&gpu_limit, vram_prefetch, frame, pcsx_threads_wait_us(),
            idle, esp_timer_get_time());

#if CONFIG_PCSX_VRAM_PREFETCH_TRACE
    trace_log();
    if (limited >= 0)
    {
        if (trace_n < TRACE_WINDOWS)
            trace[trace_n++] = (struct trace_window){frame, gpu_limit.last_wait,
                gpu_limit.last_idle, gpu_limit.last_frame_us, vram_prefetch, limited};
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
    pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_WINDOW, was_on);
    if (!was_on)
        pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_OFF_WAIT, gpu_limit.last_wait);
}

/* Discard and Bob show one field of a 480-line frame. */
static bool one_field(const struct pl_vout_frame *frame)
{
    return frame->ilace && (frame->ilace_mode == PCSX_INTERLACE_DISCARD
            || frame->ilace_mode == PCSX_INTERLACE_BOB);
}

/* Output size of the libretro frontend with scale_hires (narrow panels);
   one field gives half the lines. */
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
    else if (one_field(frame) && *height > 256)
        *height /= 2;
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

/* The blit of one line: 15 or 24 bits, 512 and 640 wide modes shrunk to 320. */
static void (*pick_blit(const struct pl_vout_frame *frame, int out_w))(void *, const void *, int)
{
    if (out_w == 320 && frame->mode_w >= 640 - 4)
        return frame->bgr24 ? bgr888_to_rgb565_640_to_320 : bgr555_to_rgb565_640_to_320;
    if (out_w == 320 && frame->mode_w >= 512 - 4)
        return frame->bgr24 ? bgr888_to_rgb565_512_to_320 : bgr555_to_rgb565_512_to_320;
    return frame->bgr24 ? bgr888_to_rgb565 : bgr555_to_rgb565;
}

/* Mirrors the RGB565 path of the libretro frontend. */
static void convert(uint8_t *dest, size_t pitch, const struct pl_vout_frame *frame,
        int out_w, int out_h)
{
    void (*blit)(void *dst, const void *src, int pixels) = pick_blit(frame, out_w);
    const uint8_t *vram = frame->vram;
    int bytes = frame->bgr24 ? 3 : 2;
    /* rows PCSX_VRAM_ROW halfwords apart; offsets wrap at 512 rows */
    const int row = PCSX_VRAM_ROW * 2, size = PCSX_VRAM_BYTES;
    int offset = frame->vram_offset, stride = row, h = frame->h;
    int w = frame->w < out_w ? frame->w : out_w;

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

/* VRAM row y (any value, wrapping at 512) from x_bytes on, bytes long; x wraps at the right
   edge of VRAM. */
static const uint8_t *ilace_line(const uint8_t *vram, int y, int x_bytes, int bytes, int slot)
{
    static EXT_RAM_BSS_ATTR uint8_t lines[2][3 * 1024];
    const uint8_t *start = vram + (y & 511) * PCSX_VRAM_ROW * 2;
    int first = 2048 - x_bytes;

    if (bytes <= first)
        return start + x_bytes;
    if (bytes > (int)sizeof(lines[0]))
        bytes = sizeof(lines[0]);
    memcpy(lines[slot], start + x_bytes, first);
    memcpy(lines[slot] + first, start, bytes - first);
    return lines[slot];
}

/* Output rows a 480-line frame shown with half the lines writes: rows
   [*first, *first + *count) */
static void ilace_rows(const struct pl_vout_frame *frame, int out_h, int *first, int *count)
{
    int field = frame->ilace_mode == PCSX_INTERLACE_BOB ? frame->field : 0;
    int y0 = frame->vram_offset / (PCSX_VRAM_ROW * 2);
    int k0 = frame->ilace_mode == PCSX_INTERLACE_PROGRESSIVE ? 0 : (field ^ y0) & 1;
    /* The last crop row of the field (every row for Progressive) */
    int k1 = frame->h - 1;

    if (frame->ilace_mode != PCSX_INTERLACE_PROGRESSIVE)
        k1 -= (k1 - k0) & 1;
    int last = (frame->y + k1) / 2;
    *first = (frame->y + k0) / 2;
    if (last >= out_h)
        last = out_h - 1;
    *count = k0 < frame->h && last >= *first ? last - *first + 1 : 0;
}

/* Mode-width lines for cropped rows that are shrunk */
static EXT_RAM_BSS_ATTR uint8_t ilace_modes[2][640 * 3];

/* One display row: crop row k from VRAM, placed at the frame's x of a
   mode-width line and shrunk to the output with it (512 and 640 to 320), or
   at its x of the output. Columns outside the crop are black. */
static void ilace_put(uint16_t *out, const struct pl_vout_frame *frame, int k, int out_w,
        int slot)
{
    void (*blit)(void *dst, const void *src, int pixels) = pick_blit(frame, out_w);
    const int row = PCSX_VRAM_ROW * 2;
    int bytes = frame->bgr24 ? 3 : 2;
    int y0 = frame->vram_offset / row, x_bytes = frame->vram_offset % row;
    int mode_w = blit == bgr555_to_rgb565 || blit == bgr888_to_rgb565 ? 0
            : frame->mode_w >= 640 - 4 ? 640 : 512;
    int limit = mode_w ? mode_w : out_w;
    int x = frame->x < limit ? frame->x : limit, w = frame->w < limit - x ? frame->w : limit - x;
    const uint8_t *src = ilace_line(frame->vram, y0 + k, x_bytes, w * bytes, slot);

    if (!mode_w)
    {
        blit(out + x, src, w);
        return;
    }
    /* A full-width row is shrunk from VRAM (or its line copy) directly. */
    if (x == 0 && w == mode_w)
    {
        blit(out, src, out_w);
        return;
    }
    memset(ilace_modes[slot], 0, mode_w * bytes);
    memcpy(ilace_modes[slot] + x * bytes, src, w * bytes);
    blit(out, ilace_modes[slot], out_w);
}

/* A Bob field whose convert by other hardware goes on after flip() returns:
   the GPU thread draws the other field meanwhile and calls
   flip_finish(). The buffer stays acquired; the rows are kept for the CPU
   convert if the transfer fails. Times are those of convert_frame(). */
static struct
{
    bool on;
    struct pl_vout_frame frame;
    uint8_t *pixels;
    size_t pitch;
    int index, out_w, out_h, r0, rows, k0;
    unsigned phase;
    int64_t start, blit;
    uint32_t convert_us, blit_us, run_us;
    /* the start, the wait and the submit go to the helper on CPU0 */
    bool helper;
    uint8_t *dst;
    unsigned offset, stride;
    int w;
} pending;

/* The flip helper on CPU0, used while the GPU thread limits the frame (the
   flag of the VRAM prefetch rule): for a pending Bob field the GPU thread
   writes back the VRAM rows and posts the job; the helper invalidates the
   output rows, starts the convert, waits for its end, settles the output
   rows and submits the frame, while the GPU thread draws the other field.
   The VRAM write-back stays on the GPU thread: it covers one range with
   the other field's rows, which the GPU thread writes meanwhile.
   Order: the GPU thread fills pending and posts (job JOB_QUEUED, release);
   the helper sets JOB_OK or JOB_FAIL (release) after all its work and gives
   helper_end; the GPU thread reads results only after that (acquire). On
   JOB_FAIL the GPU thread converts the rows (its line buffers) and submits.
   Without the helper (one core, task not created) the GPU thread does it
   all. From the post to the end the helper is the only caller of the board
   convert. */
enum { JOB_NONE, JOB_QUEUED, JOB_OK, JOB_FAIL };
static TaskHandle_t helper;
static SemaphoreHandle_t helper_end;
static int job;
static uint32_t job_dma_us, job_busy_us;
static int64_t job_posted, job_done;

/* 480-line frames shown with half the lines: one field (Discard: the even
   VRAM rows; Bob: the rows of frame->field) or, for Progressive, each pair
   of display rows averaged. Crop row k (VRAM row y0 + k) is display row
   frame->y + k and goes to output row (frame->y + k) / 2; only the rows of
   ilace_rows() are written. Returns the display parity of the rows shown
   (one field only), for the board's placement. With overlap a Bob field
   for other hardware only starts its convert (pending.on is set then, with
   the rows for the CPU). */
static unsigned convert_ilace(uint8_t *dest, size_t pitch, const struct pl_vout_frame *frame,
        int out_w, int out_h, bool overlap)
{
    static EXT_RAM_BSS_ATTR uint16_t first[640], second[640];
    const int row = PCSX_VRAM_ROW * 2;
    int y0 = frame->vram_offset / row, x_bytes = frame->vram_offset % row;
    int r0, rows;

    ilace_rows(frame, out_h, &r0, &rows);
    if (frame->ilace_mode == PCSX_INTERLACE_PROGRESSIVE)
    {
        for (int r = r0; r < r0 + rows; r++)
        {
            /* Crop rows of display rows 2r and 2r + 1; one alone at an edge */
            int a = 2 * r - frame->y, b = a + 1;
            uint16_t *out = (uint16_t *)(dest + r * pitch);
            if (a < 0 || b >= frame->h)
            {
                ilace_put(out, frame, a < 0 ? b : a, out_w, 0);
                continue;
            }
            memset(first, 0, out_w * 2);
            memset(second, 0, out_w * 2);
            ilace_put(first, frame, a, out_w, 0);
            ilace_put(second, frame, b, out_w, 1);
            for (int x = 0; x < out_w; x++)
                out[x] = (first[x] & second[x]) + (((first[x] ^ second[x]) & 0xf7de) >> 1);
        }
        pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT_HW, 0);
        return 0;
    }
    int field = frame->ilace_mode == PCSX_INTERLACE_BOB ? frame->field : 0;
    int k0 = (field ^ y0) & 1;
    int x = frame->x < out_w ? frame->x : out_w;
    int w = frame->w < out_w - x ? frame->w : out_w - x;
    /* 15-bit rows that do not wrap at the right edge and need no shrink:
       other hardware first */
    bool fits = rows > 0 && pick_blit(frame, out_w) == bgr555_to_rgb565
            && x_bytes + w * 2 <= 2048;
    uint8_t *start = dest + r0 * pitch + x * 2;
    unsigned offset = ((y0 + k0) & 511) * row + x_bytes;
    bool hw;
    /* A start that fails leaves the rows to the CPU, as the one-step convert */
    if (fits && overlap && frame->ilace_mode == PCSX_INTERLACE_BOB)
    {
        pending.helper = helper && vram_prefetch
                && pcsx_board_convert_write_back(frame->vram, offset, 2 * row, w, rows);
        if (pending.helper)
        {
            pending.dst = start;
            pending.offset = offset;
            pending.stride = 2 * row;
            pending.w = w;
        }
        if (pending.helper
                || pcsx_board_convert_start(start, pitch, frame->vram, offset, 2 * row, w, rows))
        {
            pending.on = true;
            pending.r0 = r0;
            pending.rows = rows;
            pending.k0 = k0;
            return (frame->y + k0) & 1;
        }
        hw = false;
    }
    else
        hw = fits && pcsx_board_convert_bgr555(start, pitch, frame->vram, offset, 2 * row, w,
                rows);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT_HW, hw);
    for (int i = 0; !hw && i < rows; i++)
        ilace_put((uint16_t *)(dest + (r0 + i) * pitch), frame, k0 + 2 * i, out_w, 0);
    return (frame->y + k0) & 1;
}

/* A Discard frame at the top left that convert() shows alike: *even starts
   at its first even VRAM row and holds the rows of that field. */
static bool discard_even(const struct pl_vout_frame *frame, int out_w, int out_h,
        struct pl_vout_frame *even)
{
    const int row = PCSX_VRAM_ROW * 2;
    void (*blit)(void *dst, const void *src, int pixels) = pick_blit(frame, out_w);
    bool shrink = blit != bgr555_to_rgb565 && blit != bgr888_to_rgb565;
    int mode_w = frame->mode_w >= 640 - 4 ? 640 : 512;
    int k0 = (frame->vram_offset / row) & 1;

    /* no crop offset, no wrap at the right edge, a shrink of whole mode lines */
    if (frame->ilace_mode != PCSX_INTERLACE_DISCARD || frame->x || frame->y
            || frame->vram_offset % row + frame->w * (frame->bgr24 ? 3 : 2) > 2048
            || (shrink && frame->w < mode_w))
        return false;
    *even = *frame;
    even->vram_offset = (frame->vram_offset + k0 * row) % PCSX_VRAM_BYTES;
    even->h = (frame->h - k0 + 1) & ~1;
    return even->h >= out_h * 3 / 2;
}

/* The end of a frame: the log of a size change, the submit and the count */
static void frame_end(const struct pl_vout_frame *frame, int index, int out_w, int out_h,
        size_t pitch, unsigned phase)
{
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
    /* Bob: odd display rows are placed one panel row lower. */
    pcsx_board_frame_submit(index, out_w, out_h, pitch, frame->frame,
            frame->ilace_mode == PCSX_INTERLACE_BOB ? phase : 0);
    __atomic_fetch_add(&converted, 1, __ATOMIC_RELAXED);
}

/* Returns 0 when the frame is done, else 1 + the parity of the VRAM rows
   its convert still reads (pending). */
static int convert_frame(const struct pl_vout_frame *frame)
{
    int64_t start = esp_timer_get_time();
    int out_w, out_h;
    unsigned phase = 0;
    void *pixels;
    size_t pitch;

    check_gpu_limit(frame->frame);
    output_size(frame, &out_w, &out_h);
    const struct layout layout = {frame->x, frame->y, frame->w, frame->h, out_w, out_h};
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT_AGE, pcsx_profile_output_age(frame->frame));
    int index = pcsx_board_frame_acquire(out_w, out_h, &pixels, &pitch);
    if (index < 0)
        return 0;
    pcsx_profile_output(PCSX_PROFILE_OUT_WAIT, esp_timer_get_time() - start);
    /* dims_changed is set whenever the game writes the display range, often
       every frame; the layout of each buffer shows real changes. */
    if (!frame->vram || index >= LAYOUTS || memcmp(&drawn[index], &layout, sizeof(layout)) != 0)
    {
        int64_t clear = esp_timer_get_time();
        memset(pixels, 0, pitch * out_h);
        if (index < LAYOUTS)
        {
            drawn[index] = layout;
            drawn_rows[index].first = 0;
            drawn_rows[index].count = 0;
        }
        pcsx_profile_output(PCSX_PROFILE_OUT_CLEAR, esp_timer_get_time() - clear);
    }
    /* The other field or mode on the same layout: rows it does not write
       are cleared. */
    bool halved = frame->vram && frame->ilace && out_h < frame->out_h;
    struct pl_vout_frame even;
    bool discard = halved && discard_even(frame, out_w, out_h, &even);
    if (halved && index < LAYOUTS)
    {
        int first = 0, count;
        if (discard)
            count = even.h / 2 < out_h ? even.h / 2 : out_h;
        else
            ilace_rows(frame, out_h, &first, &count);
        if (first != drawn_rows[index].first || count != drawn_rows[index].count)
            for (int r = drawn_rows[index].first; r < drawn_rows[index].first
                    + drawn_rows[index].count; r++)
                if (r < first || r >= first + count)
                    memset((uint8_t *)pixels + r * pitch, 0, pitch);
        drawn_rows[index].first = first;
        drawn_rows[index].count = count;
    }
    if (frame->vram)
    {
        uint32_t others = other_time();
        int64_t blit = esp_timer_get_time();
        /* one convert() call, inlined as before */
        if (halved && !discard)
            phase = convert_ilace(pixels, pitch, frame, out_w, out_h, true);
        else
            convert(pixels, pitch, discard ? &even : frame, out_w, out_h);
        int64_t now = esp_timer_get_time();
        uint32_t elapsed = now - blit;
        others = other_time() - others;
        uint32_t run = elapsed > others ? elapsed - others : 0;
        if (pending.on)
        {
            /* the rest at flip_finish() */
            pending.frame = *frame;
            pending.pixels = pixels;
            pending.pitch = pitch;
            pending.index = index;
            pending.out_w = out_w;
            pending.out_h = out_h;
            pending.phase = phase;
            pending.start = start;
            pending.blit = blit;
            pending.convert_us = now - start;
            pending.blit_us = elapsed;
            pending.run_us = run;
            if (pending.helper)
            {
                job_posted = esp_timer_get_time();
                __atomic_store_n(&job, JOB_QUEUED, __ATOMIC_RELEASE);
                xTaskNotifyGive(helper);
            }
            return 1 + ((frame->vram_offset / (PCSX_VRAM_ROW * 2) + pending.k0) & 1);
        }
        pcsx_profile_output(PCSX_PROFILE_OUT_BLIT, elapsed);
        pcsx_profile_output(PCSX_PROFILE_OUT_BLIT_RUN, run);
    }
    else if (index < LAYOUTS)
        memset(&drawn[index], 0xff, sizeof(drawn[index]));

    frame_end(frame, index, out_w, out_h, pitch, phase);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, esp_timer_get_time() - start);
    return 0;
}

static int flip(const struct pl_vout_frame *frame)
{
    int ret = convert_frame(frame);

    if (!ret)
        __atomic_fetch_add(&retired, 1, __ATOMIC_RELEASE);
    return ret;
}

static int flip_done(void)
{
    if (pending.helper)
        return __atomic_load_n(&job, __ATOMIC_ACQUIRE) >= JOB_OK;
    return pcsx_board_convert_done();
}

/* The helper's part of a pending field (see helper): its busy time leaves
   out the wait for the transfer. */
static void helper_main(void *arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (__atomic_load_n(&job, __ATOMIC_ACQUIRE) != JOB_QUEUED)
            continue;
        int64_t start = esp_timer_get_time();
        uint32_t dma_us = 0;
        bool hw = pcsx_board_convert_start_clean(pending.dst, pending.pitch, pending.frame.vram,
                pending.offset, pending.stride, pending.w, pending.rows);
        int64_t started = esp_timer_get_time();
        if (hw)
            hw = pcsx_board_convert_finish(&dma_us);
        int64_t settled = esp_timer_get_time();
        if (hw)
            frame_end(&pending.frame, pending.index, pending.out_w, pending.out_h, pending.pitch,
                    pending.phase);
        job_dma_us = dma_us;
        job_done = esp_timer_get_time();
        job_busy_us = (started - start) + (job_done - settled);
        __atomic_store_n(&job, hw ? JOB_OK : JOB_FAIL, __ATOMIC_RELEASE);
        xSemaphoreGive(helper_end);
    }
}

/* The end of a pending frame: the transfer, else the CPU convert of its rows,
   then as convert_frame(). Times exclude the drawing meanwhile. */
static void flip_finish(enum pl_vout_end end, unsigned cmds, unsigned words)
{
    const struct pl_vout_frame *frame = &pending.frame;
    uint32_t others = other_time(), dma_us;
    int64_t start = esp_timer_get_time(), called = start;
    bool hw;
    if (pending.helper)
    {
        xSemaphoreTake(helper_end, portMAX_DELAY);
        hw = __atomic_load_n(&job, __ATOMIC_ACQUIRE) == JOB_OK;
        dma_us = job_dma_us;
        int64_t got = esp_timer_get_time();
        pcsx_profile_output(PCSX_PROFILE_OUT_FLIP_HELPER, job_busy_us);
        pcsx_profile_output(PCSX_PROFILE_OUT_FLIP_HELPER_SPAN, job_done - job_posted);
        pcsx_profile_output(PCSX_PROFILE_OUT_FLIP_HELPER_WAIT, got - called);
        __atomic_store_n(&job, JOB_NONE, __ATOMIC_RELAXED);
        /* the wait for the helper is not convert time */
        start = esp_timer_get_time();
        others = other_time();
    }
    else
        hw = pcsx_board_convert_finish(&dma_us);

    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT_HW, hw);
    for (int i = 0; !hw && i < pending.rows; i++)
        ilace_put((uint16_t *)(pending.pixels + (pending.r0 + i) * pending.pitch), frame,
                pending.k0 + 2 * i, pending.out_w, 0);
    int64_t now = esp_timer_get_time();
    uint32_t elapsed = now - start;
    others = other_time() - others;
    pcsx_profile_output(PCSX_PROFILE_OUT_BLIT, pending.blit_us + elapsed);
    pcsx_profile_output(PCSX_PROFILE_OUT_BLIT_RUN,
            pending.run_us + (elapsed > others ? elapsed - others : 0));
    pcsx_profile_output(PCSX_PROFILE_OUT_OVERLAP, called - pending.blit - pending.blit_us);
    pcsx_profile_output(PCSX_PROFILE_OUT_OVERLAP_END + end, 1);
    pcsx_profile_output(PCSX_PROFILE_OUT_OVERLAP_CMDS, cmds);
    pcsx_profile_output(PCSX_PROFILE_OUT_OVERLAP_WORDS, words);
    if (hw)
        pcsx_profile_output(PCSX_PROFILE_OUT_OVERLAP_DMA, dma_us);
    pending.on = false;
    /* the helper submitted the frame it converted */
    if (!pending.helper || !hw)
        frame_end(frame, pending.index, pending.out_w, pending.out_h, pending.pitch, pending.phase);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, pending.convert_us + (esp_timer_get_time() - start));
    __atomic_fetch_add(&retired, 1, __ATOMIC_RELEASE);
}

_Static_assert(PL_VOUT_ENDS == PCSX_PROFILE_OVERLAP_ENDS, "one profile output per end");
static const struct pl_vout_async async_ops = {flip, flip_done, flip_finish};

#endif

void pcsx_vout_init(void)
{
#if CONFIG_PCSX_GPU_THREAD_VOUT && CONFIG_PCSX_VIDEO_RGB565 && CONFIG_PCSX_VIDEO_OUTPUT
    /* Crosshairs are not drawn; the frontend keeps them disabled. */
    enabled = pcsx_board_frame_output();
    pl_rearmed_cbs.pl_vout_async = enabled ? &async_ops : NULL;
#if !CONFIG_FREERTOS_UNICORE
    /* Above the LCD workers' CPU0 task (4), with the output task (5); the
       stack is internal, as the task runs cache maintenance. */
    if (enabled && !helper)
    {
        helper_end = xSemaphoreCreateBinary();
        if (!helper_end || xTaskCreatePinnedToCore(helper_main, "pcsx_flip", 3072, NULL,
                tskIDLE_PRIORITY + 5, &helper, 0) != pdPASS)
        {
            if (helper_end)
                vSemaphoreDelete(helper_end);
            helper_end = NULL;
            helper = NULL;
            ESP_LOGW("pcsx", "No flip helper on CPU0: fields convert on the GPU thread");
        }
    }
#endif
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

uint32_t pcsx_vout_retired(void)
{
    return __atomic_load_n(&retired, __ATOMIC_ACQUIRE);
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
