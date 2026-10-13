/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_OSD_H
#define P4_NANO_OSD_H

#include <stdbool.h>
#include <stdint.h>

#include "p4_nano_font.h"

/* Status rows at the top and bottom of the 320x240 frame. */
#define P4_NANO_OSD_ROWS (P4_NANO_FONT_HEIGHT + 2)
#define P4_NANO_OSD_BOTTOM (240 - P4_NANO_OSD_ROWS)

void p4_nano_osd_init(void);
/* Samples the status at most once a second; true when the text changed.
   sent counts frames that reached the panel. */
bool p4_nano_osd_update(uint32_t sent);
/* Draws the status boxes over a 320x240 frame. The boxes are see-through,
   so a redraw needs the original rows first. */
void p4_nano_osd_draw(uint16_t *frame);

#endif
