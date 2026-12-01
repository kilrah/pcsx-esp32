/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_DSI_NATIVE_H
#define P4_DSI_NATIVE_H

#include "sdkconfig.h"

/* The panel's own size and the turn from it to the shown (landscape)
   picture, set by the board: 90 or 270 for a portrait panel, 0 or 180 for a
   landscape one. */
#define NATIVE_WIDTH CONFIG_PCSX_DSI_NATIVE_WIDTH
#define NATIVE_HEIGHT CONFIG_PCSX_DSI_NATIVE_HEIGHT
#define ROTATION CONFIG_PCSX_DSI_ROTATION
#if ROTATION == 90 || ROTATION == 270
#define LCD_WIDTH NATIVE_HEIGHT
#define LCD_HEIGHT NATIVE_WIDTH
#elif ROTATION == 0 || ROTATION == 180
#define LCD_WIDTH NATIVE_WIDTH
#define LCD_HEIGHT NATIVE_HEIGHT
#else
#error "CONFIG_PCSX_DSI_ROTATION is 0, 90, 180 or 270"
#endif
#define LCD_BYTES (NATIVE_WIDTH * NATIVE_HEIGHT * 2)

struct rect
{
    unsigned x, y, w, h;
};

/* A shown rectangle in native buffer pixels: shown (x, y) is native
   (y, H - 1 - x) at 90, (W - 1 - x, H - 1 - y) at 180 and (W - 1 - y, x) at
   270 (W x H native). */
static inline struct rect native_rect(struct rect shown)
{
#if ROTATION == 90
    return (struct rect){shown.y, NATIVE_HEIGHT - shown.x - shown.w, shown.h, shown.w};
#elif ROTATION == 270
    return (struct rect){NATIVE_WIDTH - shown.y - shown.h, shown.x, shown.h, shown.w};
#elif ROTATION == 180
    return (struct rect){NATIVE_WIDTH - shown.x - shown.w, NATIVE_HEIGHT - shown.y - shown.h,
        shown.w, shown.h};
#else
    return shown;
#endif
}

/* The PPA turn of the shown picture into the native buffer (counterclockwise) */
#if ROTATION == 90
#define PPA_ROTATION PPA_SRM_ROTATION_ANGLE_90
#elif ROTATION == 270
#define PPA_ROTATION PPA_SRM_ROTATION_ANGLE_270
#elif ROTATION == 180
#define PPA_ROTATION PPA_SRM_ROTATION_ANGLE_180
#else
#define PPA_ROTATION PPA_SRM_ROTATION_ANGLE_0
#endif

#endif
