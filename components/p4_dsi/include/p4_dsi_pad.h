/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_DSI_PAD_H
#define P4_DSI_PAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* PPA buffers of the pad start and end on a cache line (128 B with the
   512 KB L2 cache). */
#define P4_DSI_PAD_ALIGN 128
#define P4_DSI_PAD_BYTES(n) (((size_t)(n) + P4_DSI_PAD_ALIGN - 1) & ~(size_t)(P4_DSI_PAD_ALIGN - 1))

/* Before the first draw; the LCD task and the scale's caller share the pad. */
void p4_dsi_pad_init(void);
/* The game picture in the shown panel (in pixels) and the source block that
   fills it; scales in 1/16 steps. */
struct p4_dsi_pad_map
{
    unsigned in_x, in_y, in_w, in_h;
    unsigned out_x, out_y, scale_x, scale_y;
};
/* Blends the pad parts over the game into the RGB565 source frame
   (pic_w x pic_h, bytes long) before its scale, at the source size; pictures
   per map are kept until the pad changes. */
esp_err_t p4_dsi_pad_source(uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_pad_map *map, uint32_t state, unsigned opacity);
/* Blends inside the native rectangle [x0, x1) x [y0, y1); pixels outside
   remain untouched. */
esp_err_t p4_dsi_pad_draw(uint16_t *frame, uint32_t state, unsigned opacity,
        unsigned x0, unsigned x1, unsigned y0, unsigned y1);
void p4_dsi_pad_shutdown(void);
/* Turns touch contacts on the shown panel into pad pixels (800x480) while
   the pad shows; contacts outside its parts get a pixel without a button. */
struct p4_touch_contact;
void p4_dsi_pad_touch(struct p4_touch_contact *contacts, bool visible);
/* PSRAM the pad allocates at its first draw */
size_t p4_dsi_pad_bytes(void);
/* 25, 50 or 100 percent; other values are ignored. A change calls changed. */
unsigned p4_dsi_pad_opacity(void);
void p4_dsi_pad_set_opacity(unsigned percent, void (*changed)(void));

#endif
