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
/* Samples the status at most once a second; true when the text or the menu
   line changed. sent counts frames that reached the panel. */
bool p4_nano_osd_update(uint32_t sent);
/* Draws the status text on black into the top and bottom bars, each
   P4_NANO_OSD_ROWS rows of 320 pixels. */
void p4_nano_osd_draw(uint16_t *top, uint16_t *bottom);

#endif
