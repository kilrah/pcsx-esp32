/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Drawing on the logical menu picture: RGB565, rows top first. */

#ifndef P4_UI_H
#define P4_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "p4_font.h"

/* The picture size, 320 x 240 until set */
void p4_ui_set_size(int width, int height);
int p4_ui_width(void);
int p4_ui_height(void);

/* The panel that the menu pages draw on, centered in the picture */
#define P4_UI_PANEL_X ((p4_ui_width() - P4_UI_PANEL_W) / 2)
#define P4_UI_PANEL_Y ((p4_ui_height() - P4_UI_PANEL_H) / 2)
#define P4_UI_PANEL_W 280
#define P4_UI_PANEL_H 208
#define P4_UI_LINE 16

#define P4_UI_COLOR_PANEL 0x0849
#define P4_UI_COLOR_BORDER 0x8410
#define P4_UI_COLOR_TITLE 0xffff
#define P4_UI_COLOR_TEXT 0xd69a
#define P4_UI_COLOR_DIM 0x8410
#define P4_UI_COLOR_CURSOR 0x3b3f
#define P4_UI_COLOR_EMPTY 0x2104

/* Half way between two RGB565 colors */
static inline uint16_t p4_ui_blend(uint16_t a, uint16_t b)
{
    return ((a & 0xf7de) >> 1) + ((b & 0xf7de) >> 1);
}

/* With CONFIG_PCSX_P4_VIRTUAL_PAD: an ARGB8888 layer at the UI size drawn
   with pixels. Fill, frame, panel and text on pixels also write it, opaque;
   tint writes alpha 128 over empty pixels. NULL ends it. */
void p4_ui_set_layer(const uint16_t *pixels, uint32_t *layer);

void p4_ui_fill(uint16_t *pixels, int x, int y, int w, int h, uint16_t color);
/* Blends a rectangle half way to the color. */
void p4_ui_tint(uint16_t *pixels, int x, int y, int w, int h, uint16_t color);
/* An RGB565 picture of w x h pixels at x, y, cut to the UI size */
void p4_ui_image(uint16_t *pixels, int x, int y, int w, int h, const uint16_t *image);
/* A one-pixel frame inside the rectangle */
void p4_ui_frame(uint16_t *pixels, int x, int y, int w, int h, uint16_t color);
/* The see-through panel with its border */
void p4_ui_panel(uint16_t *pixels);
/* The picture dimmed by half */
void p4_ui_dim(uint16_t *pixels);
/* The saved screen dimmed by half, or black without one */
void p4_ui_backdrop(uint16_t *pixels, const uint16_t *saved);

/* Text, at most max_chars characters; longer text ends in "...".
   Characters outside printable ASCII show as '?', one per UTF-8 sequence. */
void p4_ui_text(uint16_t *pixels, int x, int y, const char *text, int max_chars,
        uint16_t color);
/* The width of text in pixels, one cell per character */
int p4_ui_text_width(const char *text);
/* Text shifted left by offset pixels, cut to width pixels without "..." */
void p4_ui_text_clip(uint16_t *pixels, int x, int y, const char *text, int offset,
        int width, uint16_t color);

/* Copies a panel picture, the UI size times scale, into pixels at the UI
   size: the top left pixel of each scale x scale block. */
void p4_ui_shrink(uint16_t *pixels, const uint16_t *panel, int scale);

/* Two centered white lines on black; both lines must fit. Pitch is in bytes. */
void p4_ui_message(uint16_t *frame, size_t pitch, int width, int height,
        const char *first, const char *second);

/* Text too long for its box scrolls: it waits, slides to its end, waits,
   then starts over. */
struct p4_ui_marquee
{
    int offset;
    int64_t next_us;
};

void p4_ui_marquee_reset(struct p4_ui_marquee *marquee, int64_t now_us);
/* Moves the text on; true when the offset changed and it needs drawing. */
bool p4_ui_marquee_step(struct p4_ui_marquee *marquee, int text_width,
        int box_width, int64_t now_us);

/* How a screen opened from the menu ended */
enum p4_ui_exit
{
    /* It got its answer. */
    P4_UI_DONE,
    /* Back to the page that opened it */
    P4_UI_BACK,
    /* Home: leave the menu for the game. */
    P4_UI_RESUME,
    /* The console closed the menu. */
    P4_UI_QUIT,
};

#endif
