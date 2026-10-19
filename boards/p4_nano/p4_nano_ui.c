/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_ui.h"

#define UI_PIXEL(pixels, x, y) ((pixels)[(y) * P4_NANO_UI_WIDTH + (x)])
/* Waits at either end, then one pixel per step */
#define MARQUEE_WAIT_US 1000000
#define MARQUEE_STEP_US 30000

void p4_nano_ui_fill(uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    for (int row = y; row < y + h; row++)
        for (int col = x; col < x + w; col++)
            UI_PIXEL(pixels, col, row) = color;
}

void p4_nano_ui_tint(uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    for (int row = y; row < y + h; row++)
        for (int col = x; col < x + w; col++)
            UI_PIXEL(pixels, col, row) = p4_nano_ui_blend(UI_PIXEL(pixels, col, row), color);
}

void p4_nano_ui_frame(uint16_t *pixels, int x, int y, int w, int h, uint16_t color)
{
    p4_nano_ui_fill(pixels, x, y, w, 1, color);
    p4_nano_ui_fill(pixels, x, y + h - 1, w, 1, color);
    p4_nano_ui_fill(pixels, x, y, 1, h, color);
    p4_nano_ui_fill(pixels, x + w - 1, y, 1, h, color);
}

void p4_nano_ui_panel(uint16_t *pixels)
{
    p4_nano_ui_tint(pixels, P4_NANO_UI_PANEL_X, P4_NANO_UI_PANEL_Y, P4_NANO_UI_PANEL_W,
            P4_NANO_UI_PANEL_H, P4_NANO_UI_COLOR_PANEL);
    p4_nano_ui_frame(pixels, P4_NANO_UI_PANEL_X, P4_NANO_UI_PANEL_Y, P4_NANO_UI_PANEL_W,
            P4_NANO_UI_PANEL_H, P4_NANO_UI_COLOR_BORDER);
}

void p4_nano_ui_dim(uint16_t *pixels)
{
    for (int i = 0; i < P4_NANO_UI_WIDTH * P4_NANO_UI_HEIGHT; i++)
        pixels[i] = (pixels[i] >> 1) & 0x7bef;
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
    const uint8_t *glyph = p4_nano_font_glyph(c);

    for (int row = 0; row < P4_NANO_FONT_HEIGHT; row++)
        for (int col = 0; col < P4_NANO_FONT_WIDTH; col++)
            if (glyph[row] >> col & 1)
                UI_PIXEL(pixels, x + col, y + row) = color;
}

void p4_nano_ui_text(uint16_t *pixels, int x, int y, const char *text, int max_chars,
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
        draw_char(pixels, x + i * P4_NANO_FONT_WIDTH, y,
                length > max_chars && i >= max_chars - 3 ? '.' : c, color);
    }
}

int p4_nano_ui_text_width(const char *text)
{
    int count = 0;

    while (*text)
    {
        next_char(&text);
        count++;
    }
    return count * P4_NANO_FONT_WIDTH;
}

void p4_nano_ui_text_clip(uint16_t *pixels, int x, int y, const char *text, int offset,
        int width, uint16_t color)
{
    for (int left = x - offset; *text && left < x + width; left += P4_NANO_FONT_WIDTH)
    {
        const uint8_t *glyph = p4_nano_font_glyph(next_char(&text));

        for (int col = 0; col < P4_NANO_FONT_WIDTH; col++)
        {
            int px = left + col;

            if (px < x || px >= x + width)
                continue;
            for (int row = 0; row < P4_NANO_FONT_HEIGHT; row++)
                if (glyph[row] >> col & 1)
                    UI_PIXEL(pixels, px, y + row) = color;
        }
    }
}

void p4_nano_ui_marquee_reset(struct p4_nano_ui_marquee *marquee, int64_t now_us)
{
    marquee->offset = 0;
    marquee->next_us = now_us + MARQUEE_WAIT_US;
}

bool p4_nano_ui_marquee_step(struct p4_nano_ui_marquee *marquee, int text_width,
        int box_width, int64_t now_us)
{
    int end = text_width - box_width;

    if (end <= 0 || now_us < marquee->next_us)
        return false;
    if (marquee->offset >= end)
    {
        p4_nano_ui_marquee_reset(marquee, now_us);
        return true;
    }
    marquee->offset++;
    marquee->next_us = now_us + (marquee->offset >= end ? MARQUEE_WAIT_US : MARQUEE_STEP_US);
    return true;
}
