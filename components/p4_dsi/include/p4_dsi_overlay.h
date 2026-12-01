/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_DSI_OVERLAY_H
#define P4_DSI_OVERLAY_H

#include <stdint.h>
#include "esp_err.h"

/* ARGB8888 source dimensions and crop origin, in pixels. */
struct p4_dsi_overlay_crop
{
    const uint32_t *pixels;
    unsigned pitch, rows, x, y;
};

/* Blends the crop over a native RGB565 panel buffer at (x, y); opacity in
   percent scales the source alpha. Returns when the blend is done. */
esp_err_t p4_dsi_lcd_blend_crop(uint16_t *frame, const struct p4_dsi_overlay_crop *crop,
        unsigned width, unsigned height, unsigned x, unsigned y, unsigned opacity);
/* Scales the shown rectangle r / 2 of an ARGB8888 picture of the shown panel
   at half size (small_w x small_h) up 2x into strip, ARGB8888 in the native
   orientation (r turned as the panel). Returns when it is done. */
struct p4_pad_rect;
esp_err_t p4_dsi_lcd_pad_scale(const uint32_t *small, unsigned small_w, unsigned small_h,
        const struct p4_pad_rect *r, uint32_t *strip);
/* As p4_dsi_lcd_blend_crop, over an RGB565 source frame (pic_w x pic_h, bytes
   long) from the scale's caller. */
esp_err_t p4_dsi_lcd_blend_source(uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_overlay_crop *crop, unsigned width, unsigned height, unsigned x,
        unsigned y, unsigned opacity);
/* The pad or its opacity changed: the menu is drawn again without a new
   picture; game frames take the change with the next frame. Nonblocking. */
void p4_dsi_lcd_pad_changed(void);

#endif
