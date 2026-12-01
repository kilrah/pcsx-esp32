/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Models the IDF v6.1 gap between the done ISR's empty-queue check and engine
   release. The token must keep fill/blend submissions out of that gap.
   Scales can complete and hand off before their submission call returns. */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_nano_lcd.c"
#include "pcsx_board.h"
#include "p4_frames.c"

void pcsx_board_panel_info(struct pcsx_panel *panel)
{
    p4_lcd_panel(panel);
}

struct ppa_client
{
    ppa_event_callback_t done;
};

struct operation
{
    struct ppa_client *client;
};

struct mock_sem
{
    unsigned count, max;
};

static struct operation running, gap_ended;
static bool engine_free = true, gap;
/* Every operation ends with the gap; a stalled one does not end. */
static bool completion_gap, stalled;
/* The next call is refused. */
static bool refuse;
static int fills;
/* Autoload covers VRAM; whether it stops; pauses held */
static bool autoload_vram, autoload_stops = true;
static int pauses;
static struct ppa_client blend_client, fill_client, holder_client;

void mock_check(esp_err_t result, const char *expression)
{
    if (result != ESP_OK)
    {
        printf("FAIL %s returned %d\n", expression, result);
        exit(1);
    }
}

/* The running operation ends; the gap, if asked for, holds back the engine
   release and the callback. */
static void end_running(bool open_gap)
{
    struct operation o = running;

    if (o.client == &fill_client && autoload_vram && !pauses)
    {
        printf("FAIL autoload resumed before the fill ended\n");
        exit(1);
    }
    running.client = NULL;
    if (open_gap)
    {
        gap = true;
        gap_ended = o;
        return;
    }
    engine_free = true;
    if (o.client->done)
        o.client->done(o.client, NULL, NULL);
}

/* Time passes on the other core; false when nothing more happens. */
static bool advance(void)
{
    if (gap)
    {
        gap = false;
        engine_free = true;
        if (gap_ended.client->done)
            gap_ended.client->done(gap_ended.client, NULL, NULL);
        return true;
    }
    if (running.client && !stalled)
    {
        end_running(completion_gap);
        return true;
    }
    return false;
}

static void start(ppa_client_handle_t client, ppa_trans_mode_t mode)
{
    if (mode != PPA_TRANS_MODE_NON_BLOCKING)
    {
        printf("FAIL blocking call\n");
        exit(1);
    }
    if (!engine_free || gap || running.client)
    {
        printf("FAIL call while the engine is busy%s\n", gap ? " (in the gap)" : "");
        exit(1);
    }
    engine_free = false;
    running.client = client;
}

int ppa_do_blend(ppa_client_handle_t client, const ppa_blend_oper_config_t *config)
{
    if (refuse)
    {
        refuse = false;
        return ESP_FAIL;
    }
    start(client, config->mode);
    return ESP_OK;
}

int ppa_do_fill(ppa_client_handle_t client, const ppa_fill_oper_config_t *config)
{
    if (autoload_vram && !pauses)
    {
        printf("FAIL fill without an autoload pause\n");
        exit(1);
    }
    if (refuse)
    {
        refuse = false;
        return ESP_FAIL;
    }
    start(client, config->mode);
    fills++;
    return ESP_OK;
}

int ppa_register_client(const ppa_client_config_t *config, ppa_client_handle_t *client)
{
    if (config->oper_type != PPA_OPERATION_FILL)
        return ESP_FAIL;
    *client = &fill_client;
    return ESP_OK;
}

int ppa_client_register_event_callbacks(ppa_client_handle_t client,
        const ppa_event_callbacks_t *callbacks)
{
    client->done = callbacks->on_trans_done;
    return ESP_OK;
}

int64_t mock_now;
static int scales;
static bool scaling;
/* Runs on the other core before the next scale call returns. */
static void (*in_call)(void);
/* Runs on the other core as soon as scale_idle is given. */
static void (*idle_given)(void);
static uint32_t submits[4];
static int submit_count;
static int output_wakes;

/* One scale at a time: the idle token guards it. A call takes 100 us. */
int ppa_do_scale_rotate_mirror(ppa_client_handle_t client, const ppa_srm_oper_config_t *config)
{
    void (*during)(void) = in_call;

    if (scaling)
        abort();
    scaling = true;
    scales++;
    in_call = NULL;
    if (during)
        during();
    else
        mock_now += 100;
    return ESP_OK;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return xSemaphoreCreateCounting(1, 0);
}

SemaphoreHandle_t xSemaphoreCreateCounting(unsigned max, unsigned initial)
{
    struct mock_sem *s = calloc(1, sizeof(*s));

    s->max = max;
    s->count = initial;
    return s;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t wait)
{
    while (!s->count && wait && advance())
        ;
    if (!s->count && s == frame_freed && wait == portMAX_DELAY)
    {
        printf("FAIL the producer waits for a buffer nothing frees\n");
        exit(1);
    }
    if (!s->count)
        return pdFALSE;
    s->count--;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    if (s->count == s->max)
        return pdFALSE;
    s->count++;
    return pdTRUE;
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    void (*then)(void) = s == scale_idle ? idle_given : NULL;
    BaseType_t given = xSemaphoreGive(s);

    *woken = pdFALSE;
    if (then)
    {
        idle_given = NULL;
        then();
    }
    return given;
}

/* The LCD task takes a capture at once. */
void xTaskNotifyGive(TaskHandle_t t)
{
    if (t == output_task)
        output_wakes++;
    else if (t == task && capture_request)
    {
        capture_request->result = ESP_OK;
        xSemaphoreGive(capture_request->done);
        capture_request = NULL;
    }
}

int esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t panel, int x0, int y0, int x1, int y1,
        const void *data)
{
    return ESP_OK;
}

/* Console output of the screenshot check */
static char console_text[1 << 17];
static size_t console_used;

int p4_console_printf(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    int n = vsnprintf(console_text + console_used, sizeof(console_text) - console_used, format, args);
    va_end(args);
    if (n > 0 && console_used + n < sizeof(console_text))
        console_used += n;
    return n;
}

/* The lines p4_console_base64 prints (57 bytes each), as their bytes in hex */
void p4_console_base64(const char *tag, const uint8_t *data, size_t size)
{
    for (size_t offset = 0; offset < size; offset += 57)
    {
        p4_console_printf("%s ", tag);
        for (size_t i = offset; i < size && i < offset + 57; i++)
            p4_console_printf("%02x", data[i]);
        p4_console_printf("\n");
    }
}

enum { SHOT_W = 37, SHOT_H = 23 };
static uint8_t shot[SHOT_W * SHOT_H * 2];
static unsigned shot_row_calls;

static void shot_row(void *context, unsigned y, uint8_t *out)
{
    /* Other bytes in the row buffer between calls */
    memset(out, 0xa5, SHOT_W * 2);
    memcpy(out, (const uint8_t *)context + y * SHOT_W * 2, SHOT_W * 2);
    shot_row_calls++;
}

/* Rows send the same lines as one block; lines run across rows */
static void check_screen_rows(void)
{
    static char block[1 << 16];

    for (unsigned i = 0; i < sizeof(shot); i++)
        shot[i] = (uint8_t)(i * 31 + 7);
    console_used = 0;
    p4_screen_send(shot, SHOT_W, SHOT_H, false);
    if (console_used >= sizeof(block))
        exit(1);
    memcpy(block, console_text, console_used + 1);
    console_used = 0;
    if (!p4_screen_send_rows(shot_row, shot, SHOT_W, SHOT_H) || shot_row_calls != 2 * SHOT_H
            || strcmp(block, console_text) || !strstr(block, "SCREENSHOT_END"))
    {
        printf("screenshot rows differ (%u row calls):\n%s\n---\n%s\n", shot_row_calls, block,
                console_text);
        exit(1);
    }
    console_used = 0;
}

size_t p4_deflate(const uint8_t *data, size_t size, uint8_t *out)
{
    return 0;
}

uint32_t p4_rgb_crc(const uint16_t *pixels, unsigned width, unsigned y0, unsigned y1)
{
    return 0;
}

void p4_osd_init(int width, int scale) {}
bool p4_osd_update(uint32_t sent) { return false; }
void p4_osd_draw(uint16_t *top, uint16_t *bottom) {}
void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t duration_us) {}
void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value)
{
    if (event == PCSX_PROFILE_OUT_SUBMIT && submit_count < 4)
        submits[submit_count++] = value;
}
uint32_t pcsx_profile_output_age(uint32_t frame) { return 0; }
void pcsx_sleep_us(uint32_t us) { (void)us; }
esp_err_t p4_cache_settle(void *addr, size_t size) { return ESP_OK; }
bool p4_cache_covers(const void *addr, size_t size) { return autoload_vram; }

bool p4_cache_pause(void)
{
    pauses++;
    return autoload_stops;
}

void p4_cache_resume(void)
{
    pauses--;
}

static void check(bool ok, const char *what)
{
    if (!ok)
    {
        printf("FAIL %s\n", what);
        exit(1);
    }
}

static SemaphoreHandle_t holder_ready;
/* The holder asks for the token again as soon as its fill ends. */
static bool retake, retaken;

static bool holder_done(ppa_client_handle_t client, ppa_event_data_t *event, void *context)
{
    bool woken = p4_ppa_blend_give_from_isr();

    if (retake)
        retaken = p4_ppa_blend_take(holder_ready, 0);
    return woken;
}

/* A fill of the other core, running with the token */
static void hold_engine(void)
{
    if (!holder_ready)
        holder_ready = xSemaphoreCreateBinary();
    holder_client.done = holder_done;
    check(p4_ppa_blend_take(holder_ready, 0), "idle engine: the token is free");
    start(&holder_client, PPA_TRANS_MODE_NON_BLOCKING);
}

static bool idle(void)
{
    return engine_free && !gap && !running.client;
}

static uint16_t frame[LCD_WIDTH * LCD_HEIGHT];
static uint16_t vram[1024 * 512] __attribute__((aligned(64)));

static bool fill(void)
{
    return pcsx_board_vram_fill(vram, 0, 0, 512, 256, 0x1234, 1);
}

/* Blends over buffer 0, set to frame. */
static int blend_frame(void)
{
    buffers[0] = frame;
    return start_blends(0);
}

static void blend_bars(const char *name)
{
    int started = blend_frame();

    if (started != 2)
    {
        printf("FAIL %s: %d blends started\n", name, started);
        exit(1);
    }
    join_blends(started);
    if (!idle())
    {
        printf("FAIL %s: engine not idle after the blends\n", name);
        exit(1);
    }
    printf("ok %s\n", name);
}

static void fill_behind_blend(const char *name)
{
    int started = blend_frame(), before = fills;

    /* The second blend runs: the fill waits for its callback. */
    check(started == 2 && running.client == &blend_client, name);
    check(fill() && fills == before + 1, name);
    join_blends(started);
    check(idle(), name);
    printf("ok %s\n", name);
}

/* A refused call gives the token back. */
static void refused_calls(void)
{
    int before = fills;

    refuse = true;
    check(blend_frame() == 0 && idle(), "refused blend");
    blend_bars("blends after a refused blend");
    refuse = true;
    check(!fill() && fills == before && idle(), "refused fill");
    check(fill() && fills == before + 1, "fill after a refused fill");
    blend_bars("blends after a refused fill");
    printf("ok refused calls\n");
}

/* Autoload over VRAM pauses for the fill; when it does not stop, the fill
   gives the token back and stays on the CPU. */
static void autoload_pause(void)
{
    int before = fills;

    autoload_vram = true;
    check(fill() && fills == before + 1 && !pauses, "fill with autoload over VRAM");
    autoload_stops = false;
    check(!fill() && fills == before + 1 && !pauses && idle(), "autoload does not stop");
    blend_bars("blends after autoload did not stop");
    autoload_vram = false;
    autoload_stops = true;
    printf("ok autoload pause\n");
}

static void stuck_engine(void)
{
    int before = fills;

    hold_engine();
    stalled = true;
    check(blend_frame() == 0, "stuck engine: no blend starts");
    check(!fill() && fills == before, "stuck engine: the fill stays on the CPU");
    stalled = false;
    /* The token goes to no waiter that left. */
    check(advance() && idle(), "stuck engine ends");
    blend_bars("blends after a stuck engine");
    check(!fill() && fills == before, "fills stay on the CPU");
    printf("ok stuck engine\n");
}

/* The running scale ends: its done interrupt */
static void end_scale(void)
{
    scaling = false;
    scale_done(ppa, NULL, NULL);
}

/* The LCD task sends the ready buffers. Without drops a frame waits for it. */
static void panel_sends(void)
{
    for (int i = 0; i < LCD_BUFFERS; i++)
        if (state[i] == BUFFER_READY)
            state[i] = BUFFER_FREE;
}

static void frame_scales(void)
{
    static struct ppa_client srm_client;
    void *pixels;
    size_t pitch;

    for (int i = 0; i < P4_FRAMES; i++)
        sources[i] = calloc(1, source_bytes());
    for (int i = 0; i < LCD_BUFFERS; i++)
        buffers[i] = calloc(1, LCD_BYTES);
    ppa = &srm_client;
    scale_idle = xSemaphoreCreateBinary();
    frame_freed = xSemaphoreCreateBinary();
    xSemaphoreGive(scale_idle);
    output_task = (TaskHandle_t)1;

    int first = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    p4_lcd_frame_submit(first, 320, 240, pitch, 1, 0);
    check(scales == 1, "idle PPA: the submit starts the scale");
    int second = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    p4_lcd_frame_submit(second, 320, 240, pitch, 2, 0);
    check(scales == 1, "running scale: the next frame waits");
    end_scale();
    panel_sends();
    check(start_ready() && scales == 2, "the output task starts the waiting scale");
    end_scale();
    check(!start_ready() && scales == 2, "no ready frame: no scale");
    printf("ok frame scales\n");
}

static int next_source;

/* A ends at 200 us and is sent; B is submitted on CPU1 at 300 and its call
   returns at 400; A's call returns at 500. */
static void scale_in_call(void)
{
    mock_now = 200;
    end_scale();
    panel_sends();
    mock_now = 300;
    p4_lcd_frame_submit(next_source, 320, 240, 640, 4, 0);
    mock_now = 500;
}

/* A scale from the frontend task starts at once. */
static void overwrite_job(void)
{
    job.source = -1;
}

static void scale_handoff(void)
{
    void *pixels;
    size_t pitch;
    int first = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);

    panel_sends();
    next_source = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    mock_now = 100;
    submit_count = 0;
    in_call = scale_in_call;
    p4_lcd_frame_submit(first, 320, 240, pitch, 3, 0);
    check(scales == 4 && submit_count == 2, "the next frame scales during the call");
    check(submits[0] == 100 && submits[1] == 400,
            "submit time of a scale that ends before its call returns");
    xSemaphoreTake(frame_freed, 0);
    idle_given = overwrite_job;
    end_scale();
    check(frame_freed->count == 1, "the done callback reads job before giving the token");
    printf("ok scale handoff\n");
}

static int ready_buffers(void)
{
    int count = 0;

    for (int i = 0; i < LCD_BUFFERS; i++)
        count += state[i] == BUFFER_READY;
    return count;
}

static bool both_ready;

/* Two converted frames come in while a menu picture scales. */
static void frames_in_call(void)
{
    void *pixels;
    size_t pitch;

    for (int i = 0; i < P4_FRAMES; i++)
    {
        int index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
        p4_lcd_frame_submit(index, 320, 240, pitch, 20 + i, 0);
    }
    both_ready = frames.state[0] == P4_FRAME_READY
            && frames.state[1] == P4_FRAME_READY;
    end_scale();
}

/* In menu mode only menu pictures scale. Frames from the frontend and the
   GPU thread are dropped, also those waiting, so the GPU thread gets its
   buffers back. */
static void menu_mode_scales(void)
{
    static uint16_t picture[320 * 240], saved[320 * 240];
    void *pixels;
    size_t pitch;

    for (int i = 0; i < LCD_BUFFERS; i++)
        state[i] = BUFFER_FREE;
    task = (TaskHandle_t)2;
    int before = scales;
    int first = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    p4_lcd_frame_submit(first, 320, 240, pitch, 7, 0);
    int second = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    p4_lcd_frame_submit(second, 320, 240, pitch, 8, 0);
    check(scales == before + 1 && frames.state[second] == P4_FRAME_READY,
            "before the menu: a frame waits behind a scale");
    int wakes = output_wakes;
    check(p4_lcd_menu_open(saved) == ESP_OK && atomic_load(&menu_mode)
            && output_wakes == wakes + 1, "menu open: the output task wakes");
    end_scale();
    xSemaphoreTake(frame_freed, 0);
    check(!start_ready() && scales == before + 1 && scale_idle->count == 1
            && frames.state[second] == P4_FRAME_FREE && frame_freed->count == 1,
            "menu open: the waiting frame is dropped");
    check(p4_lcd_present(sources[0], 320, 240, 640) == ESP_OK && scales == before + 1
            && scale_idle->count == 1, "menu mode: a frontend frame is dropped");
    int index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    xSemaphoreTake(frame_freed, 0);
    p4_lcd_frame_submit(index, 320, 240, pitch, 9, 0);
    check(scales == before + 1 && scale_idle->count == 1
            && frames.state[index] == P4_FRAME_FREE && frame_freed->count == 1,
            "menu mode: a converted frame is dropped");
    in_call = frames_in_call;
    check(p4_lcd_menu_present(picture) == ESP_OK && scales == before + 2 && both_ready
            && ready_buffers() == 1 && scale_idle->count == 1,
            "menu mode: the picture scales while two frames come in");
    check(!start_ready() && frames.state[0] == P4_FRAME_FREE
            && frames.state[1] == P4_FRAME_FREE, "menu mode: both waiting frames are dropped");
    index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    p4_lcd_frame_submit(index, 320, 240, pitch, 22, 0);
    check(scales == before + 2 && frames.state[index] == P4_FRAME_FREE,
            "menu mode: the producer gets a buffer without waiting");
    in_call = end_scale;
    p4_lcd_menu_close(saved);
    check(scales == before + 3 && !atomic_load(&menu_mode) && ready_buffers() == 1,
            "menu close: the saved picture scales and the mode ends");
    check(!start_ready() && scales == before + 3, "after the menu: no frame is left");
    panel_sends();
    index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
    p4_lcd_frame_submit(index, 320, 240, pitch, 10, 0);
    check(scales == before + 4, "after the menu: a new frame scales");
    end_scale();
    printf("ok menu mode\n");
}

int main(void)
{
    check_screen_rows();
    /* The panel as the board reports it */
    struct pcsx_panel panel;
    p4_lcd_panel(&panel);
    unsigned panel_w, panel_h;
    pcsx_board_panel(&panel_w, &panel_h);
    if (panel.width != LCD_WIDTH || panel.height != LCD_HEIGHT || panel.rotation != 180
            || panel.format != PCSX_PANEL_RGB565 || panel.align != LCD_ALIGN || panel.scanout
            || panel_w != LCD_WIDTH || panel_h != LCD_HEIGHT)
    {
        printf("panel %ux%u rotation %u format %d align %u scanout %d\n", panel.width,
                panel.height, panel.rotation, panel.format, panel.align, panel.scanout);
        exit(1);
    }
    /* The allocation ends on an LCD_ALIGN boundary past the largest frame. */
    if (source_alloc_bytes() % LCD_ALIGN || source_alloc_bytes() < source_bytes()
            || source_alloc_bytes() - source_bytes() >= LCD_ALIGN)
    {
        printf("source allocation %zu for %zu bytes\n", source_alloc_bytes(), source_bytes());
        exit(1);
    }
    bars = calloc(2, BAR_BYTES);
    blended = xSemaphoreCreateCounting(2, 0);
    blend_ready = xSemaphoreCreateBinary();
    blend = &blend_client;
    blend_client.done = blend_done;

    check(fill() && fills == 1 && idle(), "fill on an idle engine");
    blend_bars("idle engine");
    hold_engine();
    blend_bars("behind a fill");
    /* The token goes to the waiting blend, not back to the fill */
    retake = true;
    hold_engine();
    blend_bars("behind a fill that asks again at once");
    retake = false;
    check(!retaken, "the fill asking again waits behind the blend");
    /* The fill ends while the blends are called */
    hold_engine();
    end_running(true);
    blend_bars("in the gap after a fill");
    fill_behind_blend("fill behind the second blend");
    completion_gap = true;
    blend_bars("every end with the gap");
    hold_engine();
    blend_bars("behind a fill, with the gap");
    fill_behind_blend("fill behind the second blend, with the gap");
    completion_gap = false;
    refused_calls();
    autoload_pause();
    stuck_engine();
    frame_scales();
    scale_handoff();
    menu_mode_scales();
    printf("PASS status bar blends and frame scales\n");
    return 0;
}
