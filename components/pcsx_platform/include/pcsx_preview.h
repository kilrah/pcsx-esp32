/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PREVIEW_H
#define PCSX_PREVIEW_H

#include <stdbool.h>
#include <stdint.h>

#include "pcsx_board.h"

/* A displayed frame as the core hands it out (struct pl_vout_frame) */
struct pcsx_preview_frame
{
    /* No picture: the display is blanked. */
    bool blank;
    /* VRAM byte offset of the first crop pixel; 24-bit pixels */
    int vram_offset;
    bool bgr24;
    /* The crop: placed at x, y of the out_w x out_h display */
    int x, y, w, h, out_w, out_h;
    /* The renderer draws only even rows of hires frames. */
    bool downscale;
    /* A 480-line interlaced frame: the mode shown, and for Bob the VRAM row
       parity drawn last */
    bool ilace;
    enum pcsx_interlace ilace_mode;
    int field;
};

/* The display reduced to 160 x 120 RGB8 (PCSX_PNG_RGB_BYTES) by averaging
   areas. Parts of the display outside the crop are black. 480-line frames
   use the rows the mode shows: Discard the even VRAM rows, Bob the rows of
   field, Progressive and Weave all. VRAM rows are row_bytes apart and wrap
   at 512; a row's pixels wrap at 2048 bytes. */
void pcsx_preview(const struct pcsx_preview_frame *frame, const uint8_t *vram, int row_bytes,
        uint8_t *rgb);
/* vram_offset of a crop from VRAM x, y, skipping skip pixels: the row
   wraps at 512, the bytes in it at 2048. */
int pcsx_preview_offset(int x, int y, int skip, bool bgr24, int row_bytes);

#endif
