/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Drawing on the full-screen menu picture: 320 x 240 RGB565, rows top first. */

#ifndef P4_NANO_UI_H
#define P4_NANO_UI_H

#include <stdbool.h>
#include <stdint.h>

#include "p4_nano_font.h"

#define P4_NANO_UI_WIDTH 320
#define P4_NANO_UI_HEIGHT 240

/* The panel that the menu pages draw on, between the status bars */
#define P4_NANO_UI_PANEL_X 20
#define P4_NANO_UI_PANEL_Y 16
#define P4_NANO_UI_PANEL_W 280
#define P4_NANO_UI_PANEL_H 208
#define P4_NANO_UI_LINE 16

#define P4_NANO_UI_COLOR_PANEL 0x0849
#define P4_NANO_UI_COLOR_BORDER 0x8410
#define P4_NANO_UI_COLOR_TITLE 0xffff
#define P4_NANO_UI_COLOR_TEXT 0xd69a
#define P4_NANO_UI_COLOR_DIM 0x8410
#define P4_NANO_UI_COLOR_CURSOR 0x3b3f
#define P4_NANO_UI_COLOR_EMPTY 0x2104

/* Half way between two RGB565 colors */
static inline uint16_t p4_nano_ui_blend(uint16_t a, uint16_t b)
{
    return ((a & 0xf7de) >> 1) + ((b & 0xf7de) >> 1);
}

void p4_nano_ui_fill(uint16_t *pixels, int x, int y, int w, int h, uint16_t color);
/* Blends a rectangle half way to the color. */
void p4_nano_ui_tint(uint16_t *pixels, int x, int y, int w, int h, uint16_t color);
/* A one-pixel frame inside the rectangle */
void p4_nano_ui_frame(uint16_t *pixels, int x, int y, int w, int h, uint16_t color);
/* The see-through panel with its border */
void p4_nano_ui_panel(uint16_t *pixels);
/* The picture dimmed by half */
void p4_nano_ui_dim(uint16_t *pixels);

/* Text, at most max_chars characters; longer text ends in "...".
   Characters outside printable ASCII show as '?', one per UTF-8 sequence. */
void p4_nano_ui_text(uint16_t *pixels, int x, int y, const char *text, int max_chars,
        uint16_t color);
/* The width of text in pixels, one cell per character */
int p4_nano_ui_text_width(const char *text);
/* Text shifted left by offset pixels, cut to width pixels without "..." */
void p4_nano_ui_text_clip(uint16_t *pixels, int x, int y, const char *text, int offset,
        int width, uint16_t color);

/* Text too long for its box scrolls: it waits, slides to its end, waits,
   then starts over. */
struct p4_nano_ui_marquee
{
    int offset;
    int64_t next_us;
};

void p4_nano_ui_marquee_reset(struct p4_nano_ui_marquee *marquee, int64_t now_us);
/* Moves the text on; true when the offset changed and it needs drawing. */
bool p4_nano_ui_marquee_step(struct p4_nano_ui_marquee *marquee, int text_width,
        int box_width, int64_t now_us);

#endif
