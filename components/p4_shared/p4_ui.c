/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_ui.h"

#include <string.h>

#include "sdkconfig.h"

#define UI_PIXEL(pixels, x, y) ((pixels)[(y) * ui_width + (x)])
/* Waits at either end, then one pixel per step */
#define MARQUEE_WAIT_US 1000000
#define MARQUEE_STEP_US 30000

static int ui_width = 320, ui_height = 240;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
/* The layer pixel for a pixel of pixels, or NULL */
#define UI_LAYER(pixels, x, y) ((pixels) == layer_pixels ? &layer[(y) * ui_width + (x)] : NULL)
static const uint16_t *layer_pixels;
static uint32_t *layer;
#endif

void p4_ui_set_size(int width, int height)
{
    ui_width = width;
    ui_height = height;
}

int p4_ui_width(void)
{
    return ui_width;
}

int p4_ui_height(void)
{
    return ui_height;
}

#if CONFIG_PCSX_P4_VIRTUAL_PAD
void p4_ui_set_layer(const uint16_t *pixels, uint32_t *argb)
{
    layer_pixels = argb ? pixels : NULL;
    layer = argb;
}

static uint32_t layer_argb(uint16_t color)
{
    unsigned r = color >> 11, g = color >> 5 & 63, b = color & 31;
    return 0xff000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

/* Color at alpha 128 over a layer pixel with its own alpha */
static uint32_t layer_tint(uint32_t below, uint32_t color)
{
    unsigned weight = ((below >> 24) * 127 + 127) / 255;
    unsigned alpha = 128 + weight;
    uint32_t result = alpha << 24;

    for (unsigned shift = 0; shift < 24; shift += 8)
        result |= (((color >> shift & 255) * 128 + (below >> shift & 255) * weight
                + alpha / 2) / alpha) << shift;
    return result;
}

static void layer_fill(const uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    uint32_t argb = layer_argb(color);

    for (int row = y; pixels == layer_pixels && row < y + h; row++)
        for (int col = x; col < x + w; col++)
            *UI_LAYER(pixels, col, row) = argb;
}

static void layer_tint_area(const uint16_t *pixels, int x, int y, int w, int h,
        uint16_t color)
{
    uint32_t argb = layer_argb(color);

    for (int row = y; pixels == layer_pixels && row < y + h; row++)
        for (int col = x; col < x + w; col++)
        {
            uint32_t *dest = UI_LAYER(pixels, col, row);
            *dest = *dest ? layer_tint(*dest, argb) : (argb & 0xffffff) | 0x80000000u;
        }
}

static void layer_dot(const uint16_t *pixels, int x, int y, uint16_t color)
{
    if (pixels == layer_pixels)
        *UI_LAYER(pixels, x, y) = layer_argb(color);
}
#endif

void p4_ui_fill(uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    for (int row = y; row < y + h; row++)
        for (int col = x; col < x + w; col++)
            UI_PIXEL(pixels, col, row) = color;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    layer_fill(pixels, x, y, w, h, color);
#endif
}

void p4_ui_image(uint16_t *pixels, int x, int y, int w, int h, const uint16_t *image)
{
    for (int row = y < 0 ? 0 : y; row < y + h && row < ui_height; row++)
        for (int col = x < 0 ? 0 : x; col < x + w && col < ui_width; col++)
        {
            uint16_t color = image[(row - y) * w + col - x];
            UI_PIXEL(pixels, col, row) = color;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
            if (pixels == layer_pixels)
                *UI_LAYER(pixels, col, row) = layer_argb(color);
#endif
        }
}

void p4_ui_tint(uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    for (int row = y; row < y + h; row++)
        for (int col = x; col < x + w; col++)
            UI_PIXEL(pixels, col, row) = p4_ui_blend(UI_PIXEL(pixels, col, row), color);
#if CONFIG_PCSX_P4_VIRTUAL_PAD
    layer_tint_area(pixels, x, y, w, h, color);
#endif
}

void p4_ui_frame(uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    p4_ui_fill(pixels, x, y, w, 1, color);
    p4_ui_fill(pixels, x, y + h - 1, w, 1, color);
    p4_ui_fill(pixels, x, y, 1, h, color);
    p4_ui_fill(pixels, x + w - 1, y, 1, h, color);
}

void p4_ui_panel(uint16_t *pixels)
{
    p4_ui_tint(pixels, P4_UI_PANEL_X, P4_UI_PANEL_Y, P4_UI_PANEL_W,
            P4_UI_PANEL_H, P4_UI_COLOR_PANEL);
    p4_ui_frame(pixels, P4_UI_PANEL_X, P4_UI_PANEL_Y, P4_UI_PANEL_W,
            P4_UI_PANEL_H, P4_UI_COLOR_BORDER);
}

void p4_ui_dim(uint16_t *pixels)
{
    for (int i = 0; i < ui_width * ui_height; i++)
        pixels[i] = (pixels[i] >> 1) & 0x7bef;
}

void p4_ui_backdrop(uint16_t *pixels, const uint16_t *saved)
{
    if (!saved)
    {
        memset(pixels, 0, (size_t)ui_width * ui_height * 2);
        return;
    }
    memcpy(pixels, saved, (size_t)ui_width * ui_height * 2);
    p4_ui_dim(pixels);
}

/* The next character as ASCII, or '?'; a UTF-8 sequence counts as one. */
static char next_char(const char **text)
{
    unsigned char c = (unsigned char)*(*text)++;

    if (c >= 0x80)
    {
        while (((unsigned char)**text & 0xc0) == 0x80)
            (*text)++;
        return '?';
    }
    return c < ' ' || c > '~' ? '?' : (char)c;
}

static void draw_char(uint16_t *pixels, int x, int y, char c, uint16_t color)
{
    const uint8_t *glyph = p4_font_glyph(c);

    for (int row = 0; row < P4_FONT_HEIGHT; row++)
        for (int col = 0; col < P4_FONT_WIDTH; col++)
            if (glyph[row] >> col & 1)
            {
                UI_PIXEL(pixels, x + col, y + row) = color;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
                layer_dot(pixels, x + col, y + row, color);
#endif
            }
}

void p4_ui_text(uint16_t *pixels, int x, int y, const char *text, int max_chars,
        uint16_t color)
{
    const char *end = text;
    int length = 0;

    while (*end && length <= max_chars)
    {
        next_char(&end);
        length++;
    }
    for (int i = 0; *text && i < max_chars; i++)
    {
        char c = next_char(&text);
        draw_char(pixels, x + i * P4_FONT_WIDTH, y,
                length > max_chars && i >= max_chars - 3 ? '.' : c, color);
    }
}

int p4_ui_text_width(const char *text)
{
    int count = 0;

    while (*text)
    {
        next_char(&text);
        count++;
    }
    return count * P4_FONT_WIDTH;
}

void p4_ui_text_clip(uint16_t *pixels, int x, int y, const char *text, int offset,
        int width, uint16_t color)
{
    for (int left = x - offset; *text && left < x + width; left += P4_FONT_WIDTH)
    {
        const uint8_t *glyph = p4_font_glyph(next_char(&text));

        for (int col = 0; col < P4_FONT_WIDTH; col++)
        {
            int px = left + col;

            if (px < x || px >= x + width)
                continue;
            for (int row = 0; row < P4_FONT_HEIGHT; row++)
                if (glyph[row] >> col & 1)
                {
                    UI_PIXEL(pixels, px, y + row) = color;
#if CONFIG_PCSX_P4_VIRTUAL_PAD
                    layer_dot(pixels, px, y + row, color);
#endif
                }
        }
    }
}

void p4_ui_marquee_reset(struct p4_ui_marquee *marquee, int64_t now_us)
{
    marquee->offset = 0;
    marquee->next_us = now_us + MARQUEE_WAIT_US;
}

bool p4_ui_marquee_step(struct p4_ui_marquee *marquee, int text_width,
        int box_width, int64_t now_us)
{
    int end = text_width - box_width;

    if (end <= 0 || now_us < marquee->next_us)
        return false;
    if (marquee->offset >= end)
    {
        p4_ui_marquee_reset(marquee, now_us);
        return true;
    }
    marquee->offset++;
    marquee->next_us = now_us + (marquee->offset >= end ? MARQUEE_WAIT_US : MARQUEE_STEP_US);
    return true;
}

void p4_ui_shrink(uint16_t *pixels, const uint16_t *panel, int scale)
{
    for (int y = 0; y < ui_height; y++)
        for (int x = 0; x < ui_width; x++)
            UI_PIXEL(pixels, x, y) = panel[(y * ui_width * scale + x) * scale];
}

void p4_ui_message(uint16_t *frame, size_t pitch, int width, int height,
        const char *first, const char *second)
{
    const char *lines[] = {first, second};

    memset(frame, 0, height * pitch);
    for (int i = 0; i < 2; i++)
    {
        int length = strlen(lines[i]);
        uint16_t *cell = frame + (height / 2 - P4_FONT_HEIGHT - 3
                + i * (P4_FONT_HEIGHT + 6)) * (pitch / 2)
                + (width - length * P4_FONT_WIDTH) / 2;

        for (int c = 0; c < length; c++, cell += P4_FONT_WIDTH)
        {
            const uint8_t *glyph = p4_font_glyph(lines[i][c]);
            for (int row = 0; row < P4_FONT_HEIGHT; row++)
                for (int column = 0; column < P4_FONT_WIDTH; column++)
                    if (glyph[row] >> column & 1)
                        cell[row * (pitch / 2) + column] = 0xffff;
        }
    }
}
