/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_VIRTUAL_PAD_H
#define P4_VIRTUAL_PAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Geometry in landscape panel pixels (800x480). Bits 0..15 are the
   PCSX_SERIAL_* button masks. */
#define P4_TOUCH_CONTACTS 10
#define P4_VIRTUAL_PAD_VISIBLE (1u << 31)
#define P4_VIRTUAL_PAD_MENU (1u << 16)

/* Rectangle buttons come before the D-pad and the face group. */
enum p4_pad_region
{
    P4_PAD_SELECT, P4_PAD_START, P4_PAD_MENU,
    P4_PAD_L1, P4_PAD_R1, P4_PAD_L2, P4_PAD_R2,
    P4_PAD_DPAD, P4_PAD_FACE,
    P4_PAD_REGIONS,
};

struct p4_pad_rect { unsigned x, y, width, height; };
extern const struct p4_pad_rect p4_pad_rects[P4_PAD_REGIONS];
/* All buttons a region can press. */
extern const uint32_t p4_pad_region_buttons[P4_PAD_REGIONS];

#define P4_PAD_DPAD_X 108
#define P4_PAD_DPAD_Y 346

/* Face buttons: hit circles may overlap between neighbors; drawn circles
   do not. */
enum p4_pad_face
{
    P4_PAD_TRIANGLE, P4_PAD_CIRCLE, P4_PAD_CROSS, P4_PAD_SQUARE,
    P4_PAD_FACES,
};

#define P4_PAD_FACE_HIT_RADIUS 48
#define P4_PAD_FACE_ART_RADIUS 40

struct p4_pad_button { unsigned x, y; uint32_t button; };
extern const struct p4_pad_button p4_pad_faces[P4_PAD_FACES];

struct p4_touch_contact { uint16_t x, y; bool down; };
struct p4_virtual_pad
{
    bool enabled, blocked, tapping, first_tap;
    uint32_t buttons, tap_start, tap_end;
    unsigned tap_x, tap_y, first_x, first_y;
    int groups[P4_TOUCH_CONTACTS];
    uint32_t held[P4_TOUCH_CONTACTS];
};

void p4_virtual_pad_enable(struct p4_virtual_pad *pad, bool enabled);
void p4_virtual_pad_cancel(struct p4_virtual_pad *pad);
void p4_virtual_pad_update(struct p4_virtual_pad *pad,
        const struct p4_touch_contact *contacts, uint32_t now_ms);
/* ST7123 reports have a four-byte header and seven bytes per contact. */
bool p4_st7123_decode(const uint8_t *report, size_t size, unsigned count,
        unsigned width, unsigned height, bool rotate_180,
        struct p4_touch_contact *contacts);

#endif
