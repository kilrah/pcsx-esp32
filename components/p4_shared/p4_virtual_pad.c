/* Touch contacts to fixed PSX buttons.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_virtual_pad.h"
#include "pcsx_serial_protocol.h"
#include <string.h>

#define BUTTON(name) PCSX_SERIAL_##name

const struct p4_pad_rect p4_pad_rects[P4_PAD_REGIONS] = {
    [P4_PAD_SELECT] = {0, 0, 144, 52},
    [P4_PAD_START] = {656, 0, 144, 52},
    [P4_PAD_MENU] = {358, 0, 84, 52},
    [P4_PAD_L1] = {0, 150, 144, 64},
    [P4_PAD_R1] = {656, 150, 144, 64},
    [P4_PAD_L2] = {0, 86, 144, 58},
    [P4_PAD_R2] = {656, 86, 144, 58},
    [P4_PAD_DPAD] = {0, 238, 216, 216},
    [P4_PAD_FACE] = {568, 238, 232, 226},
};

const uint32_t p4_pad_region_buttons[P4_PAD_REGIONS] = {
    BUTTON(SELECT), BUTTON(START), P4_VIRTUAL_PAD_MENU,
    BUTTON(L), BUTTON(R), BUTTON(L2), BUTTON(R2),
    BUTTON(UP) | BUTTON(DOWN) | BUTTON(LEFT) | BUTTON(RIGHT),
    BUTTON(X) | BUTTON(A) | BUTTON(B) | BUTTON(Y),
};

const struct p4_pad_button p4_pad_faces[P4_PAD_FACES] = {
    [P4_PAD_TRIANGLE] = {684, 287, BUTTON(X)},
    [P4_PAD_CIRCLE] = {748, 351, BUTTON(A)},
    [P4_PAD_CROSS] = {684, 415, BUTTON(B)},
    [P4_PAD_SQUARE] = {620, 351, BUTTON(Y)},
};

static unsigned distance(int x, int y) { return x * x + y * y; }

void p4_virtual_pad_cancel(struct p4_virtual_pad *pad)
{
    pad->buttons = 0;
    pad->blocked = true;
    pad->tapping = pad->first_tap = false;
    memset(pad->groups, -1, sizeof(pad->groups));
    memset(pad->held, 0, sizeof(pad->held));
}

void p4_virtual_pad_enable(struct p4_virtual_pad *pad, bool enabled)
{
    pad->enabled = enabled;
    p4_virtual_pad_cancel(pad);
}

static bool inside(const struct p4_pad_rect *r, unsigned x, unsigned y)
{
    return x >= r->x && x < r->x + r->width &&
            y >= r->y && y < r->y + r->height;
}

static uint32_t pad_buttons(unsigned group, int x, int y, uint32_t previous)
{
    if (group == P4_PAD_DPAD)
    {
        int dx = x - P4_PAD_DPAD_X, dy = y - P4_PAD_DPAD_Y;
        unsigned ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
        unsigned neutral = previous ? 18 : 26;
        uint32_t mask = 0;

        if (distance(dx, dy) < neutral * neutral || ax > 130 || ay > 130)
            return 0;
        unsigned hx = previous & (BUTTON(LEFT) | BUTTON(RIGHT)) ? 35 : 48;
        unsigned hy = previous & (BUTTON(UP) | BUTTON(DOWN)) ? 35 : 48;
        if (ax * 100 > ay * hx)
            mask |= dx < 0 ? BUTTON(LEFT) : BUTTON(RIGHT);
        if (ay * 100 > ax * hy)
            mask |= dy < 0 ? BUTTON(UP) : BUTTON(DOWN);
        return mask;
    }
    if (group == P4_PAD_FACE)
    {
        uint32_t mask = 0;
        for (unsigned i = 0; i < P4_PAD_FACES; i++)
            if (distance(x - (int)p4_pad_faces[i].x, y - (int)p4_pad_faces[i].y) <=
                    P4_PAD_FACE_HIT_RADIUS * P4_PAD_FACE_HIT_RADIUS)
                mask |= p4_pad_faces[i].button;
        return mask;
    }
    return group < P4_PAD_DPAD && inside(&p4_pad_rects[group], x, y) ?
            p4_pad_region_buttons[group] : 0;
}

static void pad_double_tap(struct p4_virtual_pad *pad,
        const struct p4_touch_contact *contacts, unsigned count, uint32_t now)
{
    const struct p4_touch_contact *point = NULL;
    for (unsigned i = 0; i < P4_TOUCH_CONTACTS; i++)
        if (contacts[i].down)
            point = &contacts[i];
    if (count > 1)
    {
        pad->blocked = true;
        pad->tapping = pad->first_tap = false;
    }
    else if (point)
    {
        if (!pad->tapping)
        {
            pad->tapping = true;
            pad->tap_start = now;
            pad->tap_x = point->x;
            pad->tap_y = point->y;
        }
        else if (distance(point->x - (int)pad->tap_x,
                point->y - (int)pad->tap_y) > 24 * 24)
        {
            pad->blocked = true;
            pad->tapping = pad->first_tap = false;
        }
    }
    else if (pad->tapping)
    {
        pad->tapping = false;
        if (now - pad->tap_start > 220)
            pad->first_tap = false;
        else if (pad->first_tap && now - pad->tap_end <= 350 &&
                distance(pad->tap_x - (int)pad->first_x,
                        pad->tap_y - (int)pad->first_y) <= 60 * 60)
            p4_virtual_pad_enable(pad, true);
        else
        {
            pad->first_tap = true;
            pad->tap_end = now;
            pad->first_x = pad->tap_x;
            pad->first_y = pad->tap_y;
        }
    }
}

void p4_virtual_pad_update(struct p4_virtual_pad *pad,
        const struct p4_touch_contact *contacts, uint32_t now_ms)
{
    unsigned count = 0;

    for (unsigned i = 0; i < P4_TOUCH_CONTACTS; i++)
        count += contacts[i].down;
    pad->buttons = 0;
    if (pad->blocked)
    {
        if (!count)
            pad->blocked = false;
        return;
    }
    if (!pad->enabled)
    {
        pad_double_tap(pad, contacts, count, now_ms);
        return;
    }
    for (unsigned i = 0; i < P4_TOUCH_CONTACTS; i++)
    {
        if (!contacts[i].down)
        {
            pad->groups[i] = -1;
            pad->held[i] = 0;
            continue;
        }
        unsigned x = contacts[i].x, y = contacts[i].y;
        if (pad->groups[i] < 0)
        {
            pad->groups[i] = P4_PAD_REGIONS;
            for (unsigned group = 0; group < P4_PAD_REGIONS; group++)
                if (inside(&p4_pad_rects[group], x, y))
                {
                    pad->groups[i] = group;
                    break;
                }
        }
        pad->held[i] = pad_buttons(pad->groups[i], x, y, pad->held[i]);
        pad->buttons |= pad->held[i];
    }
}

bool p4_st7123_decode(const uint8_t *report, size_t size, unsigned count,
        unsigned width, unsigned height, bool rotate_180,
        struct p4_touch_contact *contacts)
{
    memset(contacts, 0, sizeof(*contacts) * P4_TOUCH_CONTACTS);
    if (!width || !height || count > P4_TOUCH_CONTACTS ||
            size < 4 + count * 7 || (report[0] & 0x80))
        return false;
    if (!(report[0] & 8))
        return true;
    for (unsigned i = 0; i < count; i++)
    {
        const uint8_t *p = report + 4 + i * 7;
        unsigned x = ((p[0] & 63) << 8) | p[1];
        unsigned y = ((p[2] & 63) << 8) | p[3];

        if (!(p[0] & 0x80))
            continue;
        if (x >= width || y >= height)
            return false;
        x = x * 480 / width;
        y = y * 800 / height;
        contacts[i] = (struct p4_touch_contact){
            .x = rotate_180 ? y : 799 - y,
            .y = rotate_180 ? 479 - x : x,
            .down = true,
        };
    }
    return true;
}
