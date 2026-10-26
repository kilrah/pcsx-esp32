/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_OSD_H
#define P4_OSD_H

#include <stdbool.h>
#include <stdint.h>

#include "p4_font.h"

/* Status rows at the top and bottom of the frame. */
#define P4_OSD_ROWS (P4_FONT_HEIGHT + 2)

/* width: the bars' width in panel pixels; scale: the UI scale. Text is laid
   out at width / scale and each pixel drawn as a scale x scale block. */
void p4_osd_init(int width, int scale);
/* Samples the status about once a second of emulated time; true when the
   text changed. sent counts frames that reached the panel. While no
   emulated frame ends the text keeps its values; an interval with a stop or
   state request (pcsx_profile_interrupted) is left out. */
bool p4_osd_update(uint32_t sent);
/* Draws the status text on black into the top and bottom bars, each
   P4_OSD_ROWS x scale rows of the width given to p4_osd_init. */
void p4_osd_draw(uint16_t *top, uint16_t *bottom);

#endif
