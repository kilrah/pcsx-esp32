/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_osd.h"
#include "pcsx_profile.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

/* Layout width in UI pixels; bars are osd_width * osd_scale pixels wide. */
static int osd_width = 320, osd_scale = 1;
#define OSD_CHARS 24
#define OSD_PERIOD_US 1000000
/* With no emulated frame for this long the game is stopping or busy: the
   text keeps its values. */
#define OSD_LIVE_US 50000

/* RGB565. Normal values are light gray; warnings and critical values stand
   out. */
#define COLOR_LABEL 0x8410
#define COLOR_GOOD 0xd69a
#define COLOR_WARN 0xffe0
#define COLOR_BAD 0xf800
#if CONFIG_PCSX_P4_OSD_BLEND
/* Red above 0 keeps text and shadow opaque; 0 is the bar background. */
#define COLOR_SHADOW 0x0821
_Static_assert(COLOR_LABEL >= 0x0800 && COLOR_GOOD >= 0x0800 && COLOR_WARN >= 0x0800
        && COLOR_BAD >= 0x0800 && COLOR_SHADOW >= 0x0800, "status ink colors need red");
#else
#define COLOR_SHADOW 0x0000
#endif

enum box_place
{
    BOX_TOP_LEFT,
    BOX_TOP_RIGHT,
    BOX_BOTTOM_LEFT,
    BOX_BOTTOM_RIGHT,
    /* Centered in the space between the bottom boxes. */
    BOX_BOTTOM_CENTER,
    BOXES
};

struct box
{
    char text[OSD_CHARS + 1];
    uint16_t color[OSD_CHARS];
    int length;
};

static const char *TAG = "p4_osd";
static temperature_sensor_handle_t sensor;
static struct box boxes[BOXES];
static int64_t start_us;
static uint32_t start_sent, start_frames, start_skipped;
static configRUN_TIME_COUNTER_TYPE idle[portNUM_PROCESSORS];
/* The interval: from the end of a frame (frame time) and its wall start */
static int64_t start_wall;
static uint32_t start_interruptions;

static void append(struct box *box, uint16_t color, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int added = vsnprintf(box->text + box->length, sizeof(box->text) - box->length,
            format, args);
    va_end(args);
    if (added < 0)
        return;
    int end = box->length + added;
    if (end > OSD_CHARS)
        end = OSD_CHARS;
    for (int i = box->length; i < end; i++)
        box->color[i] = color;
    box->length = end;
}

static uint16_t level(unsigned value, unsigned warn, unsigned bad, bool high_is_bad)
{
    if (high_is_bad)
        return value >= bad ? COLOR_BAD : value >= warn ? COLOR_WARN : COLOR_GOOD;
    return value < bad ? COLOR_BAD : value < warn ? COLOR_WARN : COLOR_GOOD;
}

static int box_width(const struct box *box)
{
    return box->length * P4_FONT_WIDTH + 2;
}

/* Sets one UI pixel of a bar. */
static void plot(uint16_t *bar, int x, int y, uint16_t color)
{
    int pitch = osd_width * osd_scale;
    uint16_t *block = bar + (y * pitch + x) * osd_scale;

    for (int dy = 0; dy < osd_scale; dy++, block += pitch)
        for (int dx = 0; dx < osd_scale; dx++)
            block[dx] = color;
}

/* Draws text from x0 into a black bar. */
static void draw_text(uint16_t *bar, int x0, const char *text, const uint16_t *colors,
        int length)
{
    /* The one-pixel shadow stays inside the bar padding. */
    for (int pass = 0; pass < 2; pass++)
        for (int c = 0; c < length; c++)
        {
            const uint8_t *glyph = p4_font_glyph(text[c]);
            uint16_t color = pass ? colors[c] : COLOR_SHADOW;
            int x = x0 + 1 + !pass + c * P4_FONT_WIDTH;

            for (int row = 0; row < P4_FONT_HEIGHT; row++)
                for (int column = 0; column < P4_FONT_WIDTH; column++)
                    if (glyph[row] >> column & 1)
                        plot(bar, x + column, 1 + !pass + row, color);
        }
}

/* Draws the text of one box into its black bar. */
static void draw_box(uint16_t *bar, const struct box *box, enum box_place place)
{
    int width = box_width(box);
    int x0 = place == BOX_TOP_LEFT || place == BOX_BOTTOM_LEFT ? 0 : osd_width - width;

    if (place == BOX_BOTTOM_CENTER)
    {
        int left = box_width(&boxes[BOX_BOTTOM_LEFT]);
        int space = osd_width - box_width(&boxes[BOX_BOTTOM_RIGHT]) - left;
        x0 = space > width ? left + (space - width) / 2 : left;
    }
    draw_text(bar, x0, box->text, box->color, box->length);
}

void p4_osd_draw(uint16_t *top, uint16_t *bottom)
{
    size_t bytes = (size_t)P4_OSD_ROWS * osd_scale * osd_width * osd_scale * 2;

    memset(top, 0, bytes);
    memset(bottom, 0, bytes);
    for (int i = 0; i < BOXES; i++)
        draw_box(i == BOX_TOP_LEFT || i == BOX_TOP_RIGHT ? top : bottom, &boxes[i], i);
}

/* A new interval from the end of the last frame. */
static void restart(int64_t now, int64_t last_us, uint32_t sent, uint32_t frames,
        uint32_t skipped, uint32_t interruptions)
{
    start_us = last_us ? last_us : now;
    start_wall = now;
    start_sent = sent;
    start_frames = frames;
    start_skipped = skipped;
    start_interruptions = interruptions;
    for (int core = 0; core < portNUM_PROCESSORS && core < 2; core++)
        idle[core] = ulTaskGetIdleRunTimeCounterForCore(core);
}

bool p4_osd_update(uint32_t sent)
{
    int64_t now = esp_timer_get_time(), last_us;
    uint32_t interruptions;
    uint32_t frames = pcsx_profile_progress(&last_us, &interruptions);
    uint32_t skipped_now = pcsx_profile_skipped();
    unsigned cpu[2] = {0, 0};
    float celsius = 0;
    bool first = !start_wall;

    if (!first)
    {
        /* A stop or state request: the interval with it is left out. */
        if (interruptions != start_interruptions)
        {
            restart(now, last_us, sent, frames, skipped_now, interruptions);
            return false;
        }
        /* Stopping or busy: the text keeps its values. */
        if (now - last_us > OSD_LIVE_US)
            return false;
        /* Rates over emulated time, to the end of the last frame */
        if (last_us - start_us < OSD_PERIOD_US)
            return false;
    }
    uint32_t elapsed = last_us - start_us, wall = now - start_wall;
    uint32_t rate = pcsx_profile_rate_millihz();
    unsigned fps = 0, speed = 0, skipped = 0;
    if (!first && elapsed)
    {
        fps = (uint64_t)(sent - start_sent) * 10000000u / elapsed;
        skipped = ((uint64_t)(skipped_now - start_skipped) * 1000000u
                + elapsed / 2) / elapsed;
        if (rate)
            speed = (uint64_t)(frames - start_frames) * 100000000000ull / elapsed / rate;
    }
    for (int core = 0; core < portNUM_PROCESSORS && core < 2; core++)
    {
        configRUN_TIME_COUNTER_TYPE current = ulTaskGetIdleRunTimeCounterForCore(core);
        uint32_t idle_us = current - idle[core];
        if (!first && wall && idle_us < wall)
            cpu[core] = 100 - (uint64_t)idle_us * 100 / wall;
    }
    bool have_celsius = sensor && temperature_sensor_get_celsius(sensor, &celsius) == ESP_OK;
    size_t ram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    size_t ram_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024;
    size_t psram_total = esp_psram_get_size();
    size_t psram_used = psram_total - heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    uint32_t code_used, code_flushes;
    uint32_t code_size = pcsx_profile_code_cache_usage(&code_used, &code_flushes);

    restart(now, last_us, sent, frames, skipped_now, interruptions);
    if (fps > 999)
        fps = 999;
    if (skipped > 99)
        skipped = 99;
    if (speed > 999)
        speed = 999;
    if (code_flushes > 99)
        code_flushes = 99;

    struct box next[BOXES] = {0};
    /* CPU  99%   1% 40.8C    FPS  8.0 (52) SPD  13%
       RAM 196K MIN 177K  JIT 1.2/2M F 0  PS  4.6/32M */
    append(&next[BOX_TOP_LEFT], COLOR_LABEL, "CPU");
    append(&next[BOX_TOP_LEFT], level(cpu[0], 80, 95, true), " %3u%%", cpu[0]);
    append(&next[BOX_TOP_LEFT], level(cpu[1], 80, 95, true), " %3u%%", cpu[1]);
    if (have_celsius)
        append(&next[BOX_TOP_LEFT], level((unsigned)celsius, 70, 80, true), " %4.1fC",
                celsius);
    else
        append(&next[BOX_TOP_LEFT], COLOR_LABEL, "   --C");
    /* Games often draw at half the video rate, so FPS is not colored. */
    append(&next[BOX_TOP_RIGHT], COLOR_LABEL, "FPS");
    append(&next[BOX_TOP_RIGHT], COLOR_GOOD, " %2u.%u", fps / 10, fps % 10);
    /* Frames per second frameskip did not draw, also 0 with it off */
    append(&next[BOX_TOP_RIGHT], skipped ? COLOR_WARN : COLOR_GOOD, " (%u)", skipped);
    append(&next[BOX_TOP_RIGHT], COLOR_LABEL, " SPD");
    append(&next[BOX_TOP_RIGHT], level(speed, 97, 84, false), " %3u%%", speed);
    append(&next[BOX_BOTTOM_LEFT], COLOR_LABEL, "RAM");
    append(&next[BOX_BOTTOM_LEFT], level(ram, 32, 16, false), " %3uK", (unsigned)ram);
    append(&next[BOX_BOTTOM_LEFT], COLOR_LABEL, " MIN");
    append(&next[BOX_BOTTOM_LEFT], level(ram_min, 32, 16, false), " %3uK",
            (unsigned)ram_min);
    append(&next[BOX_BOTTOM_RIGHT], COLOR_LABEL, "PS");
    append(&next[BOX_BOTTOM_RIGHT], COLOR_GOOD, " %4.1f/%uM",
            psram_used / (1024.0 * 1024.0), (unsigned)(psram_total / (1024 * 1024)));

    /* Hidden without generated code. F counts full-cache flushes. */
    if (code_size)
    {
        append(&next[BOX_BOTTOM_CENTER], COLOR_LABEL, "JIT");
        append(&next[BOX_BOTTOM_CENTER], COLOR_GOOD, " %3.1f/%uM",
                code_used / (1024.0 * 1024.0),
                (unsigned)((code_size + 512 * 1024) / (1024 * 1024)));
        append(&next[BOX_BOTTOM_CENTER], COLOR_LABEL, " F");
        append(&next[BOX_BOTTOM_CENTER], level(code_flushes, 1, 10, true), "%2u",
                (unsigned)code_flushes);
    }

    bool changed = memcmp(next, boxes, sizeof(boxes)) != 0;
    memcpy(boxes, next, sizeof(boxes));
    return changed;
}

void p4_osd_init(int width, int scale)
{
    osd_width = width / scale;
    osd_scale = scale;
    const temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);

    if (temperature_sensor_install(&config, &sensor) != ESP_OK ||
            temperature_sensor_enable(sensor) != ESP_OK)
    {
        ESP_LOGW(TAG, "Temperature sensor unavailable");
        if (sensor)
            temperature_sensor_uninstall(sensor);
        sensor = NULL;
    }
    p4_osd_update(0);
}
