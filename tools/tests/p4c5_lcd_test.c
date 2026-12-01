/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_dsi/p4_dsi_lcd.c with the PPA and the DPI panel modeled:
   where each frame size lands in the native buffer at 90 or 270 degrees,
   that no write reaches a buffer scanout can still read, the status strips
   and the turned-back captures; the virtual pad and the menu layers over
   modeled scale and blend pixels. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_dsi_lcd.c"
/* The native panel: 480x800 turned by 90 or 270, or 800x480 at 0 or 180 */
#define NW NATIVE_WIDTH
#define NH NATIVE_HEIGHT
#define TURNED (ROTATION == 90 || ROTATION == 270)
#include "p4_lcd_workers.c"
#include "p4_frames.c"
#include "pcsx_serial_protocol.h"

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); exit(1); } while (0)

static esp_err_t panel_power(void) { return ESP_OK; }
static esp_err_t panel_backlight(bool on) { return ESP_OK; }
static void panel_shutdown(void) {}
/* TIMING_ROWS_SHORT: a timing that does not match the Kconfig size */
#ifndef TIMING_ROWS_SHORT
#define TIMING_ROWS_SHORT 0
#endif
const struct p4_dsi_panel p4_dsi_panel = {
    .name = "test", .lane_mbps = 820, .clock_mhz = 37.8f,
    .timing = { .h_size = NATIVE_WIDTH, .v_size = NATIVE_HEIGHT - TIMING_ROWS_SHORT },
    .power = panel_power, .backlight = panel_backlight, .shutdown = panel_shutdown,
};

void pcsx_board_panel_info(struct pcsx_panel *info)
{
    p4_lcd_panel(info);
}

void mock_check(esp_err_t result, const char *expression)
{
    if (result != ESP_OK)
        FAIL("%s returned %d", expression, result);
}

struct mock_sem
{
    unsigned count, max;
};

struct ppa_client
{
    ppa_event_callback_t done;
    int registered;
};

static struct ppa_client srm_client, blend_client, pad_client, source_client;
/* Pad strip scales (the pad's own SRM client, blocking) */
static unsigned pad_scales;
int64_t mock_now;
/* A done callback that comes right after the wait for it timed out */
static bool late_after_timeout;

/* The DPI model, as the IDF driver's frame ISR: it takes the selected
   buffer (snapshot), restarts the DMA on it, then calls back (give).
   Modes place these steps around the selection in draw_bitmap:
   - IN_CALL: all three after the selection, inside the call, then the
     next refresh when the task waits;
   - ON_WAIT: all three when the task waits;
   - EARLY_GIVE: a whole refresh just before the selection (its give comes
     before the selection), then one when the task waits;
   - SPLIT: snapshot and restart just before the selection, the give when
     the task waits (the callback belongs to the old buffer);
   - LATE_RESTART: snapshot just before the selection, restart and give
     when the task waits;
   - NEVER: no refresh. */
enum refresh_mode { REFRESH_IN_CALL, REFRESH_ON_WAIT, REFRESH_EARLY_GIVE, REFRESH_SPLIT,
    REFRESH_LATE_RESTART, REFRESH_NEVER };
static enum refresh_mode refresh_mode = REFRESH_IN_CALL;
static int scanned, selected;
/* A snapshot not yet restarted on, or -1; a give still to come */
static int snapshot = -1;
static bool give_pending, restart_pending;
/* Gives since the last selection: a present must wait for one. */
static unsigned gives_since_select;
static uint16_t *fbs[3];

static int buffer_of(const void *p)
{
    for (int i = 0; i < 3; i++)
        if (p == fbs[i])
            return i;
    FAIL("unknown buffer %p", p);
}

/* A write must not reach a buffer scanout reads or may read next: the
   scanned, the selected and a taken snapshot. */
static void check_write(const void *buffer, const char *what)
{
    int index = buffer_of(buffer);

    if (index == scanned || index == selected || index == snapshot)
        FAIL("%s writes buffer %d (scanned %d, selected %d, snapshot %d)", what, index, scanned,
                selected, snapshot);
}

static void isr_snapshot(void)
{
    snapshot = selected;
    restart_pending = true;
}

static void isr_restart(void)
{
    scanned = snapshot;
    snapshot = -1;
    restart_pending = false;
    give_pending = true;
}

static void isr_give(void)
{
    BaseType_t woken;

    give_pending = false;
    gives_since_select++;
    xSemaphoreGiveFromISR(refreshed, &woken);
}

static void refresh(void)
{
    isr_snapshot();
    isr_restart();
    isr_give();
}

/* The steps that wait for the task to block */
static bool waiting_steps;

/* PPA calls finish when time passes; scale_done may start the next. */
static const ppa_srm_oper_config_t *last_srm;
static ppa_srm_oper_config_t srm;
static bool srm_running;
static int srm_count, blend_count, blends_running;
static ppa_blend_oper_config_t blends[2];

static bool advance(void)
{
    if (srm_running)
    {
        srm_running = false;
        srm_client.done(&srm_client, NULL, NULL);
        return true;
    }
    if (blends_running)
    {
        blends_running--;
        blend_client.done(&blend_client, NULL, NULL);
        return true;
    }
    return false;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return xSemaphoreCreateCounting(1, 0);
}

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return xSemaphoreCreateCounting(1, 1);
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
    if (!s->count && wait && s == refreshed && waiting_steps)
    {
        waiting_steps = false;
        if (restart_pending)
            isr_restart();
        if (give_pending)
            isr_give();
        else if (refresh_mode != REFRESH_NEVER)
            refresh();
    }
    while (!s->count && wait && advance())
        ;
    if (!s->count)
    {
        if (late_after_timeout && s == blended)
        {
            late_after_timeout = false;
            blend_client.done(&blend_client, NULL, NULL);
        }
        return pdFALSE;
    }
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
    *woken = pdFALSE;
    return xSemaphoreGive(s);
}

/* The LCD worker serves a capture at once. */
void xTaskNotifyGive(TaskHandle_t t)
{
    if (t == w1 && capture_request)
        serve();
}

/* The core the code runs on; a task pinned to a core runs there at once
   when it is the PPA setup, other tasks do not run. */
static int core;
static int register_cores[2];

int xPortGetCoreID(void)
{
    return core;
}

BaseType_t xTaskCreatePinnedToCore(void (*f)(void *), const char *n, uint32_t s, void *a,
        unsigned p, TaskHandle_t *h, int c)
{
    if (!strcmp(n, "p4_dsi_ppa"))
    {
        int caller = core;

        core = c;
        f(a);
        core = caller;
    }
    return pdPASS;
}

int ppa_register_client(const ppa_client_config_t *config, ppa_client_handle_t *client)
{
    register_cores[config->oper_type == PPA_OPERATION_SRM ? 0 : 1] = core + 10;
    /* The second SRM client is the pad's */
    /* The second SRM client is the pad's; the third blend client (after the
       fill) blends into source frames */
    if (config->oper_type == PPA_OPERATION_SRM)
        *client = srm_client.registered ? &pad_client : &srm_client;
    else
        *client = blend_client.registered >= 2 ? &source_client : &blend_client;
    if (config->oper_type == PPA_OPERATION_SRM)
        srm_client.registered = true;
    else
        blend_client.registered++;
    return ESP_OK;
}

int ppa_client_register_event_callbacks(ppa_client_handle_t client,
        const ppa_event_callbacks_t *callbacks)
{
    client->done = callbacks->on_trans_done;
    return ESP_OK;
}

/* The scale writes its output block with the first input pixel. */
static const void *srm_input;

int ppa_do_scale_rotate_mirror(ppa_client_handle_t client, const ppa_srm_oper_config_t *config)
{
    if (client == &pad_client)
    {
        if (config->mode != PPA_TRANS_MODE_BLOCKING || config->scale_x != 2.0f ||
                P4_DSI_PAD_BYTES(config->out.pic_w * config->out.pic_h * 4) != config->out.buffer_size ||
                config->out.buffer_size % P4_DSI_PAD_ALIGN ||
                config->in.block_w * 2 != (TURNED ? config->out.pic_h : config->out.pic_w) ||
                config->in.block_h * 2 != (TURNED ? config->out.pic_w : config->out.pic_h))
            FAIL("pad scale %ux%u -> %ux%u", (unsigned)config->in.block_w, (unsigned)config->in.block_h,
                    (unsigned)config->out.pic_w, (unsigned)config->out.pic_h);
        /* 2x nearest, turned as the frame scale: shown x runs up the strip at 90 */
        const uint32_t *in = config->in.buffer;
        uint32_t *out = config->out.buffer;
        unsigned w = config->out.pic_w, h = config->out.pic_h;
        for (unsigned row = 0; row < h; row++)
            for (unsigned col = 0; col < w; col++)
            {
                unsigned sx, sy;
                switch (config->rotation_angle)
                {
                case PPA_SRM_ROTATION_ANGLE_90: sx = h - 1 - row; sy = col; break;
                case PPA_SRM_ROTATION_ANGLE_270: sx = row; sy = w - 1 - col; break;
                case PPA_SRM_ROTATION_ANGLE_180: sx = w - 1 - col; sy = h - 1 - row; break;
                default: sx = col; sy = row; break;
                }
                out[row * w + col] = in[(config->in.block_offset_y + sy / 2) * config->in.pic_w
                        + config->in.block_offset_x + sx / 2];
            }
        pad_scales++;
        return ESP_OK;
    }
    if (srm_running)
        FAIL("two scales at once");
    check_write(config->out.buffer, "scale");
    if (config->out.pic_w != NW || config->out.pic_h != NH)
        FAIL("scale output picture %ux%u", (unsigned)config->out.pic_w,
                (unsigned)config->out.pic_h);
    uint16_t value = ((const uint16_t *)config->in.buffer)[config->in.block_offset_y
            * config->in.pic_w + config->in.block_offset_x];
    unsigned shown_w = (unsigned)(config->in.block_w * config->scale_x + 0.5f);
    unsigned shown_h = (unsigned)(config->in.block_h * config->scale_y + 0.5f);
    unsigned w = TURNED ? shown_h : shown_w, h = TURNED ? shown_w : shown_h;
    uint16_t *out = config->out.buffer;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            out[(config->out.block_offset_y + y) * NW + config->out.block_offset_x + x] = value;
    srm_input = config->in.buffer;
    srm = *config;
    last_srm = &srm;
    srm_running = true;
    srm_count++;
    return ESP_OK;
}

/* One channel of two RGB565 colors mixed by alpha */
static unsigned mix(unsigned fg, unsigned bg, unsigned alpha, int shift, unsigned max)
{
    unsigned f = fg >> shift & max, b = bg >> shift & max;
    return ((f * alpha + b * (255 - alpha) + 127) / 255) << shift;
}

/* The blend's pixels: background RGB565, foreground RGB565 at a fixed
   alpha or ARGB8888 with its alpha (scaled), background color key. */
static bool blend_fails;
/* A blend the driver takes that never finishes; with hang_on set, only
   blends of that foreground. fail_on: refused before it starts. */
static bool blend_hangs;
static int hung_blends;
static const void *hang_on, *fail_on;
static const void *blend_order[64];
static unsigned blend_orders;
static unsigned pad_rows_min, pad_rows_max;

static void model_blend(const ppa_blend_oper_config_t *c)
{
    const ppa_in_pic_blk_config_t *bg = &c->in_bg, *fg = &c->in_fg;
    uint16_t *out = c->out.buffer;
    bool argb = fg->blend_cm == PPA_BLEND_COLOR_MODE_ARGB8888;

    if (fg->block_offset_x + fg->block_w > fg->pic_w || fg->block_offset_y + fg->block_h > fg->pic_h
            || bg->block_offset_x + bg->block_w > bg->pic_w
            || bg->block_offset_y + bg->block_h > bg->pic_h
            || c->out.block_offset_x + bg->block_w > c->out.pic_w
            || c->out.block_offset_y + bg->block_h > c->out.pic_h)
        FAIL("blend block outside its picture");
    if (argb && out == bg->buffer)
    {
        if (c->out.block_offset_y < pad_rows_min)
            pad_rows_min = c->out.block_offset_y;
        if (c->out.block_offset_y + bg->block_h > pad_rows_max)
            pad_rows_max = c->out.block_offset_y + bg->block_h;
    }
    for (unsigned y = 0; y < bg->block_h; y++)
        for (unsigned x = 0; x < bg->block_w; x++)
        {
            uint16_t b = ((const uint16_t *)bg->buffer)[(bg->block_offset_y + y) * bg->pic_w
                    + bg->block_offset_x + x];
            size_t fi = (fg->block_offset_y + y) * fg->pic_w + fg->block_offset_x + x;
            unsigned alpha, f;
            if (argb)
            {
                uint32_t color = ((const uint32_t *)fg->buffer)[fi];
                alpha = color >> 24;
                if (c->fg_alpha_update_mode == PPA_ALPHA_SCALE)
                    alpha = (unsigned)(alpha * c->fg_alpha_scale_ratio + 0.5f);
                f = (color >> 19 & 31) << 11 | (color >> 10 & 63) << 5 | (color >> 3 & 31);
            }
            else
            {
                alpha = c->fg_alpha_fix_val;
                f = ((const uint16_t *)fg->buffer)[fi];
            }
            uint16_t v = mix(f, b, alpha, 11, 31) | mix(f, b, alpha, 5, 63) | mix(f, b, alpha, 0, 31);
            if (c->bg_ck_en && (b >> 11) << 3 >= c->bg_ck_rgb_low_thres.r)
                v = b;
            out[(c->out.block_offset_y + y) * c->out.pic_w + c->out.block_offset_x + x] = v;
        }
}

/* Blends into source frames (pad and status bars over the game): checked
   against the source picture and finished at once */
static unsigned source_blend_count;

int ppa_do_blend(ppa_client_handle_t client, const ppa_blend_oper_config_t *config)
{
    if (client == &source_client)
    {
        if (config->out.block_offset_x + config->in_fg.block_w > config->out.pic_w
                || config->out.block_offset_y + config->in_fg.block_h > config->out.pic_h
                || (size_t)config->out.pic_w * config->out.pic_h * 2 > config->out.buffer_size)
            FAIL("source blend outside its picture");
        source_blend_count++;
        source_client.done(&source_client, NULL, NULL);
        return ESP_OK;
    }
    check_write(config->out.buffer, "blend");
    if (blend_fails && config->in_fg.blend_cm == PPA_BLEND_COLOR_MODE_ARGB8888)
        return ESP_FAIL;
    if (fail_on && config->in_fg.buffer == fail_on)
        return ESP_FAIL;
    if (blend_hangs && (!hang_on || config->in_fg.buffer == hang_on))
    {
        hung_blends++;
        return ESP_OK;
    }
    model_blend(config);
    if (blend_orders < 64)
        blend_order[blend_orders++] = config->in_fg.blend_cm == PPA_BLEND_COLOR_MODE_ARGB8888
                ? config->in_fg.buffer : NULL;
    if (blend_count < 2)
        blends[blend_count] = *config;
    blend_count++;
    blends_running++;
    return ESP_OK;
}

/* Fills black (the only color used) on the blend engine. fill_fails: refused
   before it starts. */
static int fill_count, fill_calls;
static bool fill_fails;

static struct rect fills_done[2];

int ppa_do_fill(ppa_client_handle_t client, const ppa_fill_oper_config_t *config)
{
    uint16_t *out = config->out.buffer;

    check_write(out, "fill");
    fill_calls++;
    if (fill_fails)
        return ESP_FAIL;
    if (blend_hangs)
    {
        hung_blends++;
        return ESP_OK;
    }
    if (config->out.block_offset_x + config->fill_block_w > config->out.pic_w
            || config->out.block_offset_y + config->fill_block_h > config->out.pic_h)
        FAIL("fill outside the picture");
    for (unsigned y = 0; y < config->fill_block_h; y++)
        for (unsigned x = 0; x < config->fill_block_w; x++)
            out[(config->out.block_offset_y + y) * config->out.pic_w
                    + config->out.block_offset_x + x] = 0;
    fills_done[fill_count++ % 2] = (struct rect){config->out.block_offset_x,
        config->out.block_offset_y, config->fill_block_w, config->fill_block_h};
    blends_running++;
    return ESP_OK;
}

int esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, int y1,
        const void *data)
{
    if (x0 || y0 || x1 != NW || y1 != NH)
        FAIL("partial draw");
    int index = buffer_of(data);

    if (refresh_mode == REFRESH_EARLY_GIVE)
        refresh();
    else if (refresh_mode == REFRESH_SPLIT)
    {
        isr_snapshot();
        isr_restart();
    }
    else if (refresh_mode == REFRESH_LATE_RESTART)
        isr_snapshot();
    selected = index;
    gives_since_select = 0;
    /* Later refreshes come while the task waits. */
    waiting_steps = true;
    if (refresh_mode == REFRESH_IN_CALL)
        refresh();
    return ESP_OK;
}

int esp_lcd_dpi_panel_get_frame_buffer(esp_lcd_panel_handle_t p, uint32_t n, void **fb0,
        void **fb1, void **fb2)
{
    for (int i = 0; i < 3; i++)
        fbs[i] = aligned_alloc(128, NW * NH * 2);
    *fb0 = fbs[0];
    *fb1 = fbs[1];
    *fb2 = fbs[2];
    return ESP_OK;
}

int esp_lcd_dpi_panel_register_event_callbacks(esp_lcd_panel_handle_t p,
        const esp_lcd_dpi_panel_event_callbacks_t *c, void *arg)
{
    return ESP_OK;
}

/* Status text: each pixel of the drawn bars gets its own value. */
static bool osd_changed;
static unsigned osd_width_seen, osd_scale_seen;

void p4_osd_init(int width, int scale)
{
    osd_width_seen = width;
    osd_scale_seen = scale;
}

bool p4_osd_update(uint32_t sent)
{
    bool changed = osd_changed;

    osd_changed = false;
    return changed;
}

void p4_osd_draw(uint16_t *top, uint16_t *bottom)
{
    for (unsigned i = 0; i < 30 * LCD_WIDTH; i++)
    {
        top[i] = i;
        bottom[i] = 30000 + i;
    }
}

static uint8_t sent_pixels[LCD_WIDTH * LCD_HEIGHT * 2];
static unsigned sent_w, sent_h;
static bool sent_rows;
size_t heap_fail_from = SIZE_MAX;
/* Called halfway through a transfer in place */
static void (*rows_halfway)(void);

void p4_screen_send(const uint8_t *pixels, unsigned width, unsigned height, bool deflate)
{
    memcpy(sent_pixels, pixels, sizeof(sent_pixels));
    sent_w = width;
    sent_h = height;
    sent_rows = false;
}

bool p4_screen_send_rows(void (*row)(void *context, unsigned y, uint8_t *out), void *context,
        unsigned width, unsigned height)
{
    for (unsigned y = 0; y < height; y++)
    {
        if (y == height / 2 && rows_halfway)
            rows_halfway();
        row(context, y, sent_pixels + (size_t)y * width * 2);
    }
    sent_w = width;
    sent_h = height;
    sent_rows = true;
    return true;
}

uint32_t p4_rgb_crc(const uint16_t *pixels, unsigned width, unsigned y0, unsigned y1)
{
    return 0;
}

int p4_console_printf(const char *format, ...)
{
    return 0;
}

void p4_console_base64(const char *tag, const uint8_t *data, size_t size)
{
}

/* The touch snapshot the LCD task reads */
static uint32_t touch_state;
static unsigned touch_disables;

/* After this many more reads, the pad shows (as the touch task would set it
   and call back right after a snapshot) */
static int show_after_reads;

uint32_t p4_dsi_touch_read(void)
{
    uint32_t state = touch_state;

    if (show_after_reads && !--show_after_reads)
    {
        touch_state |= P4_VIRTUAL_PAD_VISIBLE;
        p4_dsi_lcd_pad_changed();
    }
    return state;
}

bool p4_dsi_touch_available(void)
{
    return true;
}

void p4_dsi_touch_set_enabled(bool enabled)
{
    if (enabled)
        touch_state |= P4_VIRTUAL_PAD_VISIBLE;
    else
    {
        touch_state = 0;
        touch_disables++;
    }
}

void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t duration_us) {}
void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value) {}
uint32_t pcsx_profile_output_age(uint32_t frame) { return 0; }
esp_err_t p4_cache_settle(void *addr, size_t size) { return ESP_OK; }

/* The native rectangle of a shown one, written out for each rotation. */
static struct rect expect_native(unsigned x, unsigned y, unsigned w, unsigned h)
{
#if ROTATION == 270
    return (struct rect){NW - y - h, x, h, w};
#elif ROTATION == 90
    return (struct rect){y, NH - x - w, h, w};
#elif ROTATION == 180
    return (struct rect){NW - x - w, NH - y - h, w, h};
#else
    return (struct rect){x, y, w, h};
#endif
}

/* Today's fit on 640x480 at x 80 (the P4 Nano rule), per frame size:
   in_x, in_w, out_x, scale_x, in_y, in_h, out_y, scale_y. */
static const struct
{
    unsigned w, h, in_x, in_w, out_x, sx, in_y, in_h, out_y, sy;
} sizes[] = {
    {256, 240, 0, 256, 80, 40, 0, 240, 0, 32}, {256, 256, 0, 256, 80, 40, 0, 256, 0, 30},
    {256, 480, 0, 256, 80, 40, 0, 480, 0, 16}, {256, 512, 0, 256, 80, 40, 16, 480, 0, 16},
    {320, 240, 0, 320, 80, 32, 0, 240, 0, 32}, {320, 256, 0, 320, 80, 32, 0, 256, 0, 30},
    {320, 480, 0, 320, 80, 32, 0, 480, 0, 16}, {320, 512, 0, 320, 80, 32, 16, 480, 0, 16},
    {368, 240, 1, 365, 81, 28, 0, 240, 0, 32}, {368, 256, 1, 365, 81, 28, 0, 256, 0, 30},
    {368, 480, 1, 365, 81, 28, 0, 480, 0, 16}, {368, 512, 1, 365, 81, 28, 16, 480, 0, 16},
    {512, 240, 0, 512, 80, 20, 0, 240, 0, 32}, {512, 256, 0, 512, 80, 20, 0, 256, 0, 30},
    {512, 480, 0, 512, 80, 20, 0, 480, 0, 16}, {512, 512, 0, 512, 80, 20, 16, 480, 0, 16},
    {640, 240, 0, 640, 80, 16, 0, 240, 0, 32}, {640, 256, 0, 640, 80, 16, 0, 256, 0, 30},
    {640, 480, 0, 640, 80, 16, 0, 480, 0, 16}, {640, 512, 0, 640, 80, 16, 16, 480, 0, 16},
};

static void check_srm(unsigned w, unsigned h, unsigned in_x, unsigned in_w, unsigned out_x,
        unsigned sx, unsigned in_y, unsigned in_h, unsigned out_y, unsigned sy)
{
    const ppa_srm_oper_config_t *c = last_srm;
    unsigned shown_w = in_w * sx / 16, shown_h = in_h * sy / 16;
    struct rect n = expect_native(out_x, out_y, shown_w, shown_h);

    if (c->in.block_offset_x != in_x || c->in.block_w != in_w || c->in.block_offset_y != in_y
            || c->in.block_h != in_h)
        FAIL("%ux%u input block %u+%u %u+%u", w, h, (unsigned)c->in.block_offset_x,
                (unsigned)c->in.block_w, (unsigned)c->in.block_offset_y,
                (unsigned)c->in.block_h);
    if ((unsigned)(c->scale_x * 16 + 0.5f) != sx || (unsigned)(c->scale_y * 16 + 0.5f) != sy)
        FAIL("%ux%u scale %f %f", w, h, c->scale_x, c->scale_y);
    if (c->out.block_offset_x != n.x || c->out.block_offset_y != n.y)
        FAIL("%ux%u output at %u,%u, not %u,%u", w, h, (unsigned)c->out.block_offset_x,
                (unsigned)c->out.block_offset_y, n.x, n.y);
    /* Turned, the shown height runs across the native buffer. */
    if (n.x + n.w > NW || n.y + n.h > NH || n.w != (TURNED ? shown_h : shown_w)
            || n.h != (TURNED ? shown_w : shown_h))
        FAIL("%ux%u output %u+%u %u+%u outside the buffer", w, h, n.x, n.w, n.y, n.h);
    static const int angles[] = {PPA_SRM_ROTATION_ANGLE_0,
        PPA_SRM_ROTATION_ANGLE_90, PPA_SRM_ROTATION_ANGLE_180, PPA_SRM_ROTATION_ANGLE_270};
    if (c->rotation_angle != angles[ROTATION / 90])
        FAIL("rotation");
}

static uint16_t *frame_pixels;

/* One frame from the frontend task, then one pass of the LCD task. */
static void frame(unsigned w, unsigned h)
{
    if (p4_lcd_present(frame_pixels, w, h, w * 2) != ESP_OK)
        FAIL("present %ux%u", w, h);
    serve();
}

static void check_geometry(void)
{
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
    {
        int before = srm_count;

        frame(sizes[i].w, sizes[i].h);
        if (srm_count != before + 1)
            FAIL("%ux%u not scaled", sizes[i].w, sizes[i].h);
        check_srm(sizes[i].w, sizes[i].h, sizes[i].in_x, sizes[i].in_w, sizes[i].out_x,
                sizes[i].sx, sizes[i].in_y, sizes[i].in_h, sizes[i].out_y, sizes[i].sy);
    }
    /* Shown corners and the whole panel */
    struct rect corner = native_rect((struct rect){0, 0, 1, 1});
    struct rect expect = expect_native(0, 0, 1, 1);
    struct rect whole = native_rect((struct rect){0, 0, 800, 480});

    if (corner.x != expect.x || corner.y != expect.y)
        FAIL("corner");
    if (whole.x || whole.y || whole.w != NW || whole.h != NH)
        FAIL("whole panel %u,%u %ux%u", whole.x, whole.y, whole.w, whole.h);
}

static void check_menu(void)
{
    uint16_t *picture = calloc(400 * 240, 2);

    p4_ui_set_size(400, 240);
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    serve();
    check_srm(400, 240, 0, 400, 0, 32, 0, 240, 0, 32);
    p4_lcd_menu_close(picture);
    serve();
    free(picture);
}

/* Writes stay off the buffers scanout reads or may read in every mode,
   after a stale give, with several frames and none; the buffer a capture
   reads is the last selected. */
static void check_buffers(void)
{
    enum refresh_mode modes[] = {REFRESH_IN_CALL, REFRESH_ON_WAIT, REFRESH_EARLY_GIVE,
        REFRESH_SPLIT, REFRESH_LATE_RESTART};

    for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++)
    {
        refresh_mode = modes[m];
        for (unsigned i = 0; i < 12; i++)
        {
            BaseType_t woken;

            if (i % 3 == 1)
                /* A give left from an earlier refresh */
                xSemaphoreGiveFromISR(refreshed, &woken);
            if (i % 4 == 2)
            {
                /* Several frames before the LCD task runs: one is written. */
                int before = srm_count;

                p4_lcd_present(frame_pixels, 320, 240, 640);
                p4_lcd_present(frame_pixels, 320, 240, 640);
                if (srm_count != before + 1)
                    FAIL("a second frame was written before the first was shown");
                serve();
            }
            else
                frame(320, 240);
            if (last_submitted != selected)
                FAIL("submitted %d, selected %d", last_submitted, selected);
            if (!gives_since_select)
                FAIL("present returned without a refresh callback after its selection");
            /* A pass without a new frame writes nothing. */
            int before = srm_count;
            serve();
            if (srm_count != before)
                FAIL("pass without a frame scaled");
        }
    }
    refresh_mode = REFRESH_IN_CALL;
}

#if CONFIG_PCSX_P4_OSD
static void check_osd(void)
{
    osd_changed = true;
    blend_count = 0;
    frame(320, 240);
    if (osd_width_seen != LCD_WIDTH || osd_scale_seen != 2)
        FAIL("osd init %u %u", osd_width_seen, osd_scale_seen);
    if (blend_count != 2)
        FAIL("%d blends", blend_count);
    for (int bar = 0; bar < 2; bar++)
    {
        struct rect strip = expect_native(0, bar ? LCD_HEIGHT - 30 : 0, LCD_WIDTH, 30);
        const uint16_t *pixels = strips + (size_t)bar * 30 * LCD_WIDTH;

        if (blends[bar].in_fg.block_offset_x != strip.x
                || blends[bar].in_fg.block_offset_y != strip.y
                || blends[bar].in_fg.block_w != strip.w || blends[bar].in_fg.block_h != strip.h
                || blends[bar].in_bg.pic_w != strip.w || blends[bar].in_bg.pic_h != strip.h)
            FAIL("bar %d blend block", bar);
        for (unsigned y = 0; y < 30; y++)
            for (unsigned x = 0; x < LCD_WIDTH; x++)
            {
                struct rect p = expect_native(x, (bar ? LCD_HEIGHT - 30 : 0) + y, 1, 1);
                uint16_t want = (bar ? 30000 : 0) + y * LCD_WIDTH + x;

                if (pixels[(p.y - strip.y) * strip.w + p.x - strip.x] != want)
                    FAIL("bar %d pixel %u,%u", bar, x, y);
            }
    }
}

#endif

static int held_shown;

/* A new frame during a transfer in place is not presented */
static void frame_while_held(void)
{
    held_shown = last_submitted;
    if (p4_lcd_present(frame_pixels, 320, 240, 640) != ESP_OK)
        FAIL("present while held");
    serve();
    if (last_submitted != held_shown)
        FAIL("presented while a screenshot held buffer %d", held_shown);
}

static void check_capture(void)
{
    frame(320, 240);
    uint16_t *shown = fbs[last_submitted];

    if (last_submitted != selected)
        FAIL("capture buffer %d is not the selected %d", last_submitted, selected);
    for (unsigned i = 0; i < NW * NH; i++)
        shown[i] = i * 7;
    /* A copy; then, without a free block of a whole picture, in place */
    for (int pass = 0; pass < 2; pass++)
    {
        heap_fail_from = pass ? LCD_BYTES : SIZE_MAX;
        rows_halfway = pass ? frame_while_held : NULL;
        memset(sent_pixels, 0, sizeof(sent_pixels));
        esp_err_t result = p4_lcd_screenshot(false);
        heap_fail_from = SIZE_MAX;
        rows_halfway = NULL;
        if (result != ESP_OK || sent_w != LCD_WIDTH || sent_h != LCD_HEIGHT
                || sent_rows != (pass == 1))
            FAIL("screenshot pass %d: %d", pass, result);
        const uint16_t *pixels = (const uint16_t *)sent_pixels;
        for (unsigned y = 0; y < LCD_HEIGHT; y++)
            for (unsigned x = 0; x < LCD_WIDTH; x++)
            {
                struct rect p = expect_native(x, y, 1, 1);

                if (pixels[y * LCD_WIDTH + x] != (uint16_t)((p.y * NW + p.x) * 7))
                    FAIL("capture pixel %u,%u (pass %d)", x, y, pass);
            }
    }
    /* The hold ends: the waiting frame is presented */
    serve();
    if (last_submitted == held_shown || held != -1)
        FAIL("no present after the hold");
}

/* The native pixel of shown (x, y) in buffer index */
static uint16_t shown_pixel(int index, unsigned x, unsigned y)
{
    struct rect p = expect_native(x, y, 1, 1);
    return fbs[index][p.y * NW + p.x];
}

/* Three frames: one into each buffer */
static void frames3(void)
{
    for (int i = 0; i < 3; i++)
        frame(320, 240);
}

/* In the left border: a fill pixel of the D-pad's left arm and one of its
   edge; the corner of Select under the top bar */
#define ARM_X 40
#define ARM_Y 340
#define EDGE_X 1
#define SELECT_X 1
#define SELECT_Y 1

static uint16_t *copies[3];

static void keep_buffers(void)
{
    for (int i = 0; i < 3; i++)
    {
        if (!copies[i])
            copies[i] = malloc(480 * 800 * 2);
        memcpy(copies[i], fbs[i], 480 * 800 * 2);
    }
}

static void same_buffers(const char *what)
{
    for (int i = 0; i < 3; i++)
        if (memcmp(copies[i], fbs[i], 480 * 800 * 2))
            FAIL("%s: buffer %d changed", what, i);
}

/* Game frames: the pad stays the same frame after frame (no blend adds up
   in the borders, also under the bars); later frames blend only the game
   rows; state, opacity and bar text changes come out as when drawn fresh;
   hiding it clears the borders. */
static void check_pad_game(void)
{
    struct rect game = expect_native(80, 0, 640, 480);

    frame_pixels[0] = 0x4208;
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    frames3();
    frames3();
    keep_buffers();
    if (shown_pixel(last_submitted, EDGE_X, ARM_Y) == 0
            || shown_pixel(last_submitted, SELECT_X, SELECT_Y) == 0)
        FAIL("pad not drawn in the borders");
    pad_rows_min = 800;
    pad_rows_max = 0;
    frames3();
    same_buffers("same pad");
    if (pad_rows_min < game.y || pad_rows_max > game.y + game.h)
        FAIL("pad blended rows %u-%u outside the game %u-%u", pad_rows_min, pad_rows_max,
                game.y, game.y + game.h);

    uint16_t arm = shown_pixel(last_submitted, ARM_X, ARM_Y);
    touch_state |= PCSX_SERIAL_LEFT;
    frames3();
    if (shown_pixel(last_submitted, ARM_X, ARM_Y) == arm)
        FAIL("pressed arm not shown");
    touch_state &= ~PCSX_SERIAL_LEFT;
    frames3();
    same_buffers("released");

    uint16_t edge = shown_pixel(last_submitted, EDGE_X, ARM_Y);
    p4_dsi_pad_set_opacity(50, p4_dsi_lcd_pad_changed);
    frames3();
    if (shown_pixel(last_submitted, EDGE_X, ARM_Y) == edge)
        FAIL("opacity not shown");
    p4_dsi_pad_set_opacity(25, p4_dsi_lcd_pad_changed);
    frames3();
    same_buffers("opacity back");

    /* Circle changes only its circle, also inside the box of Triangle's */
    uint16_t triangle = shown_pixel(last_submitted, 709, 311);
    touch_state |= PCSX_SERIAL_A;
    frames3();
    if (shown_pixel(last_submitted, 709, 311) != triangle)
        FAIL("Circle changed Triangle");
    if (!shown_pixel(last_submitted, 768, 351))
        FAIL("pressed Circle not shown");
    touch_state &= ~PCSX_SERIAL_A;
    frames3();
    same_buffers("face released");

    osd_changed = true;
    frames3();
    same_buffers("bar text again");

    /* A pad change without a game frame waits for the next frame. */
    int before = srm_count;
    touch_state |= PCSX_SERIAL_UP;
    p4_dsi_lcd_pad_changed();
    serve();
    if (srm_count != before)
        FAIL("game picture scaled for a pad change");
    touch_state &= ~PCSX_SERIAL_UP;

    touch_state = 0;
    frames3();
    for (int i = 0; i < 3; i++)
        if (shown_pixel(i, EDGE_X, ARM_Y))
            FAIL("hidden pad left in buffer %d", i);
}

/* The menu with the pad: the background is scaled, the pad blended over
   it and the menu layer last, before the bars; a pad change draws the menu
   again from the kept copies; closing shows the saved screen without the
   layer. A failed pad blend turns the pad off. */
static void check_pad_menu(void)
{
    size_t pixels = 400 * 240;
    uint16_t *picture = calloc(pixels, 2), *saved = calloc(pixels, 2), *background;

    p4_ui_set_size(400, 240);
    touch_state = 0;
    if (p4_lcd_menu_open(saved) != ESP_OK)
        FAIL("menu open");
    /* Without the pad no layers are allocated. */
    if (p4_lcd_menu_layer(&background) || background)
        FAIL("menu layers without the pad");
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    uint32_t *layer = p4_lcd_menu_layer(&background);
    if (!layer || !background)
        FAIL("no menu layers");
    for (size_t i = 0; i < pixels; i++)
    {
        background[i] = 0xffff;
        picture[i] = 0x7bef;
        layer[i] = 0;
    }
    /* An opaque mark of the menu over the D-pad arm */
    layer[(ARM_Y / 2) * 400 + ARM_X / 2] = 0xffff0000u;
    blend_orders = 0;
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    serve();
    if (srm_input != background_cached)
        FAIL("menu: scaled the picture, not the background");
    if (shown_pixel(last_submitted, ARM_X, ARM_Y) != 0xf800)
        FAIL("menu layer not above the pad: %04x", shown_pixel(last_submitted, ARM_X, ARM_Y));
    uint16_t near = shown_pixel(last_submitted, ARM_X + 2, ARM_Y);
    if (near == 0xffff)
        FAIL("pad not over the background");
#if CONFIG_PCSX_P4_OSD
    if (blend_orders < 3 || blend_order[blend_orders - 3] != layer_native
            || blend_order[blend_orders - 2] || blend_order[blend_orders - 1])
        FAIL("order: the layer comes after the pad and before the bars");
#else
    if (!blend_orders || blend_order[blend_orders - 1] != layer_native)
        FAIL("order: the layer comes after the pad");
#endif

    /* A pad change: drawn again from the kept background */
    int before = srm_count;
    touch_state |= PCSX_SERIAL_LEFT;
    p4_dsi_lcd_pad_changed();
    serve();
    /* The scale ends; the next pass presents it. */
    advance();
    serve();
    if (srm_count != before + 1 || srm_input != background_cached)
        FAIL("menu not drawn again for the pad");
    if (shown_pixel(last_submitted, ARM_X + 2, ARM_Y) == near)
        FAIL("pressed arm not shown in the menu");
    /* Hidden from the menu: drawn from the picture */
    touch_state = 0;
    p4_dsi_lcd_pad_changed();
    serve();
    /* The scale ends; the next pass presents it. */
    advance();
    serve();
    if (srm_input != picture_cached || shown_pixel(last_submitted, ARM_X + 2, ARM_Y) != 0x7bef)
        FAIL("menu without the pad");

    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    p4_lcd_menu_close(saved);
    serve();
    if (srm_input != saved || shown_pixel(last_submitted, ARM_X, ARM_Y) == 0xf800)
        FAIL("closed menu shows the layer");

    blend_fails = true;
    frame(320, 240);
    blend_fails = false;
    if (!touch_disables || touch_state)
        FAIL("failed pad blend did not turn the pad off");
    free(picture);
    free(saved);
    p4_ui_set_size(400, 240);
}

/* The pad stays the same over frames for short and tall pictures too: the
   pad and the bars refresh only the scaled game picture on both axes (a
   320x224 picture leaves border rows above and below it). */
static void check_pad_sizes(void)
{
    static const unsigned sizes[][2] = {
        {320, 224}, {256, 240}, {368, 480}, {640, 480}, {512, 256}, {320, 200}, {320, 208},
        {320, 210}, {320, 240},
    };

    /* Pictures shorter than 210 lines miss a bar strip: nothing to blend there,
       and frames still count as complete (captures work). Pad hidden first. */
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
    {
        touch_state = 0;
        for (int f = 0; f < 6; f++)
            frame(sizes[i][0], sizes[i][1]);
        keep_buffers();
        for (int f = 0; f < 3; f++)
            frame(sizes[i][0], sizes[i][1]);
        same_buffers("pad hidden");
        if (p4_lcd_screenshot(false) != ESP_OK)
            FAIL("%ux%u: capture refused", sizes[i][0], sizes[i][1]);
    }
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
    {
        for (int f = 0; f < 6; f++)
            frame(sizes[i][0], sizes[i][1]);
        keep_buffers();
        for (int f = 0; f < 3; f++)
            frame(sizes[i][0], sizes[i][1]);
        char what[32];
        snprintf(what, sizeof(what), "%ux%u", sizes[i][0], sizes[i][1]);
        same_buffers(what);
        /* Menu (shown 358,5) lies in the border of a 224-line picture. */
        if (!shown_pixel(last_submitted, 359, 1))
            FAIL("%s: Menu not drawn", what);
        if (p4_lcd_screenshot(false) != ESP_OK)
            FAIL("%s: capture refused", what);
    }
    touch_state = 0;
    frames3();
}

/* The menu with the layer when the pad shows or hides right after a touch
   snapshot or while the picture scales: the menu stays above the pad, and
   the change is drawn again. A layer blend refused before it starts shows
   the menu from its picture with the pad off. */
static void check_menu_races(void)
{
    size_t pixels = 400 * 240;
    uint16_t *picture = calloc(pixels, 2), *saved = calloc(pixels, 2), *background;

    p4_ui_set_size(400, 240);
    touch_state = 0;
    if (p4_lcd_menu_open(saved) != ESP_OK)
        FAIL("menu open");
    uint32_t *layer = p4_lcd_menu_layer(&background);
    for (size_t i = 0; i < pixels; i++)
    {
        background[i] = 0xffff;
        picture[i] = 0x7bef;
        layer[i] = 0;
    }
    /* An opaque mark of the menu on the D-pad arm */
    layer[(ARM_Y / 2) * 400 + ARM_X / 2] = 0xffff0000u;

    /* Hidden at the snapshot of menu_show, shown right after it */
    show_after_reads = 1;
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    if (show_after_reads || srm_input == background_cached)
        FAIL("race not set up");
    serve();
    /* The scale model writes one value: the picture's, with no pad on it */
    if (shown_pixel(last_submitted, ARM_X, ARM_Y) != 0x7bef
            || shown_pixel(last_submitted, ARM_X + 2, ARM_Y) != 0x7bef)
        FAIL("pad drawn over a menu picture without the layer");
    advance();
    serve();
    if (srm_input != background_cached || shown_pixel(last_submitted, ARM_X, ARM_Y) != 0xf800
            || shown_pixel(last_submitted, ARM_X + 2, ARM_Y) == 0xffff)
        FAIL("pad change not drawn again under the menu");

    /* Hidden again, then shown while the picture scales */
    touch_state = 0;
    p4_dsi_lcd_pad_changed();
    serve();
    advance();
    serve();
    if (srm_input != picture_cached)
        FAIL("hidden pad: not drawn from the picture");
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    p4_dsi_lcd_pad_changed();
    serve();
    if (shown_pixel(last_submitted, ARM_X + 2, ARM_Y) != 0x7bef)
        FAIL("pad drawn over the scaling menu picture");
    advance();
    serve();
    if (srm_input != background_cached || shown_pixel(last_submitted, ARM_X, ARM_Y) != 0xf800)
        FAIL("shown pad not drawn again under the menu");

    /* The layer blend refused: that buffer is not shown; the menu comes
       again from its picture and the pad turns off. */
    int submitted = last_submitted;
    unsigned disables = touch_disables;
    fail_on = layer_native;
    p4_dsi_lcd_pad_changed();
    serve();
    advance();
    serve();
    fail_on = NULL;
    if (touch_disables != disables + 1 || touch_state)
        FAIL("refused layer: pad not turned off");
    serve();
    advance();
    serve();
    if (last_submitted == submitted || srm_input != picture_cached
            || shown_pixel(last_submitted, ARM_X + 2, ARM_Y) != 0x7bef)
        FAIL("refused layer: menu not shown from its picture");
    p4_lcd_menu_close(saved);
    serve();
    atomic_store(&layer_broken, false);
    free(picture);
    free(saved);
}

/* A pad blend taken by the driver that does not finish stops output: the
   buffer is not presented, later frames and menu pictures write nothing,
   captures fail and the menu copies stay as they are. */
static void check_blend_hang(void)
{
    uint16_t *picture = calloc(400 * 240, 2), *background;

    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    frames3();
    uint32_t *layer = p4_lcd_menu_layer(&background);
    int submitted = last_submitted;
    unsigned sent = sent_frames;
    uint32_t native = layer_native[1234];
    blend_hangs = true;
    frame(320, 240);
    blend_hangs = false;
    if (hung_blends != 1 || !output_failed)
        FAIL("hung blend: %d started, output %s", hung_blends,
                output_failed ? "stopped" : "going on");
    if (last_submitted != submitted || sent_frames != sent)
        FAIL("buffer presented after a hung blend");
    int before = srm_count;
    frame(320, 240);
    if (srm_count != before || hung_blends != 1)
        FAIL("written after a hung blend");
    if (p4_lcd_screenshot(false) == ESP_OK)
        FAIL("capture after a hung blend");
    /* A new menu picture and layer: the kept copies must not change. */
    uint32_t *kept = malloc(480 * 800 * 4);
    memcpy(kept, layer_native, 480 * 800 * 4);
    for (int i = 0; i < 400 * 240; i++)
        layer[i] = 0xff123456u;
    if (p4_lcd_menu_present(picture) == ESP_OK || memcmp(kept, layer_native, 480 * 800 * 4)
            || srm_count != before)
        FAIL("menu after a hung blend");
    (void)native;

    /* The late finish, then output again */
    blend_client.done(&blend_client, NULL, NULL);
    xSemaphoreTake(blended, 0);
    atomic_store(&output_failed, false);
    output = OUTPUT_FREE;
    touch_state = 0;
    frames3();

    /* The same with the menu layer's blend */
    uint16_t *saved = calloc(400 * 240, 2);
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    if (p4_lcd_menu_open(saved) != ESP_OK)
        FAIL("menu open");
    p4_lcd_menu_layer(&background);
    submitted = last_submitted;
    hung_blends = 0;
    blend_hangs = true;
    hang_on = layer_native;
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    serve();
    blend_hangs = false;
    hang_on = NULL;
    if (hung_blends != 1 || !output_failed || last_submitted != submitted)
        FAIL("hung layer blend: presented or going on");
    memcpy(kept, layer_native, 480 * 800 * 4);
    for (int i = 0; i < 400 * 240; i++)
        background[i] = 0x1234, layer[i] = 0xff654321u;
    if (p4_lcd_menu_present(picture) == ESP_OK || memcmp(kept, layer_native, 480 * 800 * 4))
        FAIL("menu after a hung layer blend");
    free(kept);
    blend_client.done(&blend_client, NULL, NULL);
    xSemaphoreTake(blended, 0);
    atomic_store(&output_failed, false);
    output = OUTPUT_FREE;
    p4_lcd_menu_close(saved);
    serve();
    touch_state = 0;
    frames3();
    free(saved);
    free(picture);
}

/* Converted frames of one field each (Bob): the odd field one panel row
   lower without its last line, its first and last rows cleared; the even
   field as before; borders kept (the same geometry for both). */
static void check_field(void)
{
    static int output_handle;
    struct rect full = expect_native(80, 0, 640, 480), odd = expect_native(80, 1, 640, 478);

    output_task = &output_handle;
    touch_state = 0;
    for (unsigned f = 0; f < 8; f++)
    {
        void *pixels;
        size_t pitch;
        unsigned field = f & 1;
        int fills = fill_count;
        int index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);

        if (index < 0)
            FAIL("acquire");
        ((uint16_t *)pixels)[0] = 0x1234 + f;
        p4_lcd_frame_submit(index, 320, 240, pitch, 100 + f, field);
        advance();
        serve();
        const ppa_srm_oper_config_t *c = last_srm;
        struct rect want = field ? odd : full;
        if (c->in.block_h != (field ? 239 : 240) || c->out.block_offset_x != want.x
                || c->out.block_offset_y != want.y)
            FAIL("field %u scaled %u lines at %u,%u", field, (unsigned)c->in.block_h,
                    (unsigned)c->out.block_offset_x, (unsigned)c->out.block_offset_y);
        int shown = last_submitted;
        if (shown_pixel(shown, 400, 240) != 0x1234 + f)
            FAIL("field %u not shown", field);
        if ((fill_count - fills) != (field ? 2 : 0))
            FAIL("field %u: %d fills", field, fill_count - fills);
        /* The rows the odd field leaves: shown rows 0 and 479 of the game */
        for (int edge = 0; field && edge < 2; edge++)
        {
            struct rect row = expect_native(80, edge ? 479 : 0, 640, 1), *done = &fills_done[edge];
            if (done->x != row.x || done->y != row.y || done->w != row.w || done->h != row.h)
                FAIL("field edge %d cleared at %u,%u %ux%u", edge, done->x, done->y, done->w,
                        done->h);
        }
        if (memcmp(&drawn[shown], &drawn[(shown + 1) % 3], sizeof(drawn[0])) && f > 2)
            FAIL("field geometry differs between buffers");
    }
    /* An edge fill that does not finish stops output. */
    {
        void *pixels;
        size_t pitch;
        int submitted = last_submitted, index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);

        hung_blends = 0;
        blend_hangs = true;
        p4_lcd_frame_submit(index, 320, 240, pitch, 200, 1);
        advance();
        serve();
        blend_hangs = false;
        if (hung_blends != 1 || !output_failed || last_submitted != submitted)
            FAIL("hung fill: presented or going on");
        blend_client.done(&blend_client, NULL, NULL);
        xSemaphoreTake(blended, 0);
        atomic_store(&output_failed, false);
        output = OUTPUT_FREE;
    }
    /* Edge fills that fail: refused, or the engine not taken in time: the
       frame is not shown and the next one is, with both edges black. */
    for (int how = 0; how < 2; how++)
    {
        void *pixels;
        size_t pitch;
        int submitted = last_submitted, index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
        SemaphoreHandle_t ready = xSemaphoreCreateBinary();

        if (how == 0)
            fill_fails = true;
        else if (!p4_ppa_blend_take(ready, 0))
            FAIL("token");
        ((uint16_t *)pixels)[0] = 0x2222;
        p4_lcd_frame_submit(index, 320, 240, pitch, 300 + how, 1);
        advance();
        serve();
        fill_fails = false;
        if (how == 1)
            p4_ppa_blend_give();
        if (last_submitted != submitted || output_failed || output != OUTPUT_FREE)
            FAIL("edge fill %d: frame shown or output stopped", how);
        index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);
        ((uint16_t *)pixels)[0] = 0x3333;
        p4_lcd_frame_submit(index, 320, 240, pitch, 310 + how, 1);
        advance();
        serve();
        if (last_submitted == submitted || shown_pixel(last_submitted, 400, 240) != 0x3333)
            FAIL("edge fill %d: next frame not shown", how);
    }
    /* The first fill started and not finished, its callback just after the
       wait timed out: output stops and no second fill starts. */
    {
        void *pixels;
        size_t pitch;
        int submitted = last_submitted, index = p4_lcd_frame_acquire(320, 240, &pixels, &pitch);

        fill_calls = 0;
        blend_hangs = true;
        late_after_timeout = true;
        p4_lcd_frame_submit(index, 320, 240, pitch, 320, 1);
        advance();
        serve();
        blend_hangs = false;
        if (fill_calls != 1 || !output_failed || last_submitted != submitted)
            FAIL("late fill callback: %d fills, output %s", fill_calls,
                    output_failed ? "stopped" : "going on");
        xSemaphoreTake(blended, 0);
        atomic_store(&output_failed, false);
        output = OUTPUT_FREE;
    }
    /* Frames from the frontend task are whole frames. */
    frame(320, 240);
    if (last_srm->in.block_h != 240)
        FAIL("frontend frame scaled as a field");
    output_task = NULL;
}

/* A refresh that never comes stops output: nothing is written after it. */
static void check_timeout(void)
{
    refresh_mode = REFRESH_NEVER;
    frame(320, 240);
    if (!output_failed)
        FAIL("timeout not seen");
    int before = srm_count;
    frame(320, 240);
    frame(256, 240);
    if (srm_count != before)
        FAIL("written after a failed present");
    if (p4_lcd_screenshot(false) == ESP_OK)
        FAIL("capture after a failed present");
    /* A menu picture waiting for a buffer ends with an error. */
    uint16_t *picture = calloc(400 * 240, 2);
    if (p4_lcd_menu_present(picture) == ESP_OK)
        FAIL("menu after a failed present");
    if (srm_count != before)
        FAIL("menu written after a failed present");
    free(picture);
}

#if LCD_WIDTH != 800
/* A 1024x600 panel at 0 or 180 (the Waveshare 7B): games in the 4:3 area
   800x600 at x 112, the height scaled as the width (600 is not a multiple
   of 240); per frame size as sizes[]. */
static const struct
{
    unsigned w, h, in_x, in_w, out_x, sx, in_y, in_h, out_y, sy;
} wide_sizes[] = {
    {320, 240, 0, 320, 112, 40, 0, 240, 0, 40}, {256, 240, 0, 256, 112, 50, 0, 240, 0, 40},
    {640, 480, 0, 640, 112, 20, 0, 480, 0, 20}, {368, 240, 1, 365, 113, 35, 0, 240, 0, 40},
    {320, 224, 0, 320, 112, 40, 0, 223, 0, 43}, {512, 480, 0, 512, 112, 25, 0, 480, 0, 20},
    {320, 256, 0, 320, 112, 40, 2, 252, 1, 38},
};

static void check_wide(void)
{
    for (unsigned i = 0; i < sizeof(wide_sizes) / sizeof(wide_sizes[0]); i++)
    {
        int before = srm_count;

        frame(wide_sizes[i].w, wide_sizes[i].h);
        if (srm_count != before + 1)
            FAIL("%ux%u not scaled", wide_sizes[i].w, wide_sizes[i].h);
        check_srm(wide_sizes[i].w, wide_sizes[i].h, wide_sizes[i].in_x, wide_sizes[i].in_w,
                wide_sizes[i].out_x, wide_sizes[i].sx, wide_sizes[i].in_y, wide_sizes[i].in_h,
                wide_sizes[i].out_y, wide_sizes[i].sy);
    }
    /* The menu at 512x300 (UI scale 2) fills the panel at 2x */
    uint16_t *picture = calloc(512 * 300, 2);
    p4_ui_set_size(512, 300);
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    serve();
    check_srm(512, 300, 0, 512, 0, 32, 0, 300, 0, 32);
    p4_lcd_menu_close(picture);
    serve();
    free(picture);
}

/* The pad laid out for 800x480: left column at the left edge, right column
   at the right edge, MENU in the middle, all in the middle rows; touches
   map back to pad pixels. */
#define DX_RIGHT (LCD_WIDTH - 800)
#define DX_MENU ((LCD_WIDTH - 800) / 2)
#define DY ((LCD_HEIGHT - 480) / 2)
static void check_wide_pad(void)
{
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    frame_pixels[0] = 0x4208;
    frames3();
    frames3();
    if (!shown_pixel(last_submitted, EDGE_X, ARM_Y + DY)
            || !shown_pixel(last_submitted, 359 + DX_MENU, 1 + DY)
            || !shown_pixel(last_submitted, 799 + DX_RIGHT, 151 + DY))
        FAIL("pad parts not at their places: %04x %04x %04x",
                shown_pixel(last_submitted, EDGE_X, ARM_Y + DY),
                shown_pixel(last_submitted, 359 + DX_MENU, 1 + DY),
                shown_pixel(last_submitted, 799 + DX_RIGHT, 151 + DY));
    /* Above the pad in the borders (under the bars' rows) */
    if (shown_pixel(last_submitted, EDGE_X, DY - 1) || shown_pixel(last_submitted, 1023, DY - 1))
        FAIL("pad drawn outside its places: %04x %04x", shown_pixel(last_submitted, EDGE_X, DY - 1),
                shown_pixel(last_submitted, 1023, DY - 1));
    touch_state = 0;
    frames3();
    struct p4_touch_contact c[P4_TOUCH_CONTACTS] = {
        {10, 300 + DY, true}, {700 + DX_RIGHT, 300 + DY, true}, {400 + DX_MENU, 20 + DY, true},
        {5, 2, true}, {1023, 599, true}, {400, 20 + DY, true}, {624, 20 + DY, true},
    };
    struct p4_touch_contact raw[P4_TOUCH_CONTACTS];
    memcpy(raw, c, sizeof(c));
    /* Hidden: the shown positions stay, for the double tap */
    p4_dsi_pad_touch(c, false);
    if (memcmp(raw, c, sizeof(c)))
        FAIL("touch moved while hidden");
    p4_dsi_pad_touch(c, true);
    if (c[0].x != 10 || c[0].y != 300 || c[1].x != 700 || c[1].y != 300 || c[2].x != 400
            || c[2].y != 20 || c[5].down == false || c[7].down)
        FAIL("touch to pad pixels");
    /* Above the pad, the bottom corner and beside MENU: no button */
    for (int i = 3; i < 7; i++)
    {
        struct p4_virtual_pad pad;
        struct p4_touch_contact one[P4_TOUCH_CONTACTS] = {{0}};

        p4_virtual_pad_enable(&pad, true);
        /* Enabling blocks touches until all are released */
        p4_virtual_pad_update(&pad, one, 990);
        one[0] = c[i];
        p4_virtual_pad_update(&pad, one, 1000);
        if (pad.buttons)
            FAIL("touch %d at %u,%u pressed 0x%x", i, raw[i].x, raw[i].y, (unsigned)pad.buttons);
    }
    /* MENU itself still presses */
    {
        struct p4_virtual_pad pad;
        struct p4_touch_contact one[P4_TOUCH_CONTACTS] = {{0}};
        p4_virtual_pad_enable(&pad, true);
        p4_virtual_pad_update(&pad, one, 990);
        one[0] = c[2];
        p4_virtual_pad_update(&pad, one, 1000);
        if (!(pad.buttons & P4_VIRTUAL_PAD_MENU))
            FAIL("MENU not pressed");
    }
}

/* The menu with the pad on a large panel: the layer is turned band by band
   (LAYER_ROWS shown rows), over the pad; each UI pixel covers 2x2 shown
   pixels, also across band edges. */
static void check_wide_menu(void)
{
    size_t pixels = 512 * 300;
    uint16_t *picture = calloc(pixels, 2), *saved = calloc(pixels, 2), *background;
    static const struct { unsigned x, y; uint32_t argb; uint16_t rgb; } marks[] = {
        /* below and above the status bars (30 shown rows each) */
        {0, 15, 0xffff0000u, 0xf800}, {511, 284, 0xff00ff00u, 0x07e0},
        {100, 29, 0xff0000ffu, 0x001f}, {101, 30, 0xffff0000u, 0xf800},
        {300, 149, 0xff00ff00u, 0x07e0}, {300, 150, 0xff0000ffu, 0x001f},
    };

    p4_ui_set_size(512, 300);
    touch_state = 0;
    if (p4_lcd_menu_open(saved) != ESP_OK)
        FAIL("menu open");
    touch_state = P4_VIRTUAL_PAD_VISIBLE;
    uint32_t *layer = p4_lcd_menu_layer(&background);
    if (!layer || !background)
        FAIL("no menu layers");
    for (size_t i = 0; i < pixels; i++)
    {
        background[i] = 0xffff;
        picture[i] = 0x7bef;
        layer[i] = 0;
    }
    for (unsigned i = 0; i < sizeof(marks) / sizeof(marks[0]); i++)
        layer[marks[i].y * 512 + marks[i].x] = marks[i].argb;
    blend_orders = 0;
    if (p4_lcd_menu_present(picture) != ESP_OK)
        FAIL("menu present");
    serve();
    if (srm_input != background_cached)
        FAIL("menu: scaled the picture, not the background");
    for (unsigned i = 0; i < sizeof(marks) / sizeof(marks[0]); i++)
        for (unsigned d = 0; d < 4; d++)
        {
            unsigned x = marks[i].x * 2 + d % 2, y = marks[i].y * 2 + d / 2;
            if (shown_pixel(last_submitted, x, y) != marks[i].rgb)
                FAIL("layer mark %u at %u,%u: %04x", i, x, y, shown_pixel(last_submitted, x, y));
        }
    /* Transparent layer: the background shows (the middle has no pad) */
    if (shown_pixel(last_submitted, 512, 400) != 0xffff)
        FAIL("background under the layer: %04x", shown_pixel(last_submitted, 512, 400));
    unsigned layer_blends = 0;
    for (unsigned i = 0; i < blend_orders; i++)
        layer_blends += blend_order[i] == layer_native;
    if (layer_blends != LCD_HEIGHT / LAYER_ROWS)
        FAIL("%u layer band blends", layer_blends);
    p4_lcd_menu_close(saved);
    serve();
    if (srm_input != saved || shown_pixel(last_submitted, 0, 30) == 0xf800)
        FAIL("closed menu shows the layer");
    touch_state = 0;
    frames3();
    free(picture);
    free(saved);
}

/* PSRAM of the DSI output at most, after the first menu with the pad */
static void print_budget(void)
{
    size_t ui = 512 * 300 * 2, dpi = 3 * (size_t)LCD_BYTES;
    size_t sources = SOURCES * source_alloc_bytes();
    size_t osd = 2 * (size_t)30 * LCD_WIDTH * 2 * 2;
    /* The layer, background and their copies, the picture copy, and the
       layer band */
    size_t menu = ui * 2 + ui + ui + ui * 2 + ui + (size_t)LCD_WIDTH * LAYER_ROWS * 4;
    size_t pad = p4_dsi_pad_bytes();
    printf("PSRAM: DPI %zu KiB, sources %zu KiB, bars %zu KiB, menu layers %zu KiB, pad %zu KiB "
            "(+ parts at the source size), total %zu KiB\n", dpi / 1024, sources / 1024, osd / 1024,
            menu / 1024, pad / 1024, (dpi + sources + osd + menu + pad) / 1024);
}
#endif

int main(void)
{
    frame_pixels = calloc(640 * 512, 2);
#if TIMING_ROWS_SHORT
    /* Refused before the panel is powered or a buffer is written */
    if (p4_lcd_init() != ESP_ERR_INVALID_ARG || fbs[0])
        FAIL("init with a timing of another size");
    puts("PASS");
    return 0;
#endif
    /* Called on CPU0: both PPA clients are set up on CPU1. */
    if (p4_lcd_init() != ESP_OK)
        FAIL("init");
    if (register_cores[0] != 11 || register_cores[1] != 11 || core != 0)
        FAIL("PPA clients set up on cores %d and %d", register_cores[0] - 10,
                register_cores[1] - 10);
    /* The task creation mock gives no handle: the LCD worker w1 */
    static int lcd_task_handle;
    w1 = &lcd_task_handle;
    if (next != 1 || scanned != 0)
        FAIL("start state");
#if LCD_WIDTH != 800
    print_budget();
    check_wide();
    check_buffers();
#if CONFIG_PCSX_P4_OSD
    check_osd();
#endif
    check_capture();
    check_wide_pad();
    check_wide_menu();
    check_timeout();
#else
    check_geometry();
    check_menu();
    check_buffers();
#if CONFIG_PCSX_P4_OSD
    check_osd();
#endif
    check_capture();
    check_pad_game();
    check_pad_sizes();
    check_pad_menu();
    check_menu_races();
    check_blend_hang();
    check_field();
    check_timeout();
#endif
    puts("PASS");
    return 0;
}
