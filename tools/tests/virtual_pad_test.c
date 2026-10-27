/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "p4_virtual_pad.h"
#include "pcsx_serial_protocol.h"

#define BUTTON(name) PCSX_SERIAL_##name
static struct p4_touch_contact points[P4_TOUCH_CONTACTS];

static void empty(struct p4_virtual_pad *pad, unsigned now)
{
    memset(points, 0, sizeof(points));
    p4_virtual_pad_update(pad, points, now);
    assert(pad->buttons == 0);
}

static void tap(struct p4_virtual_pad *pad, unsigned now, unsigned x, unsigned y)
{
    points[0] = (struct p4_touch_contact){x, y, true};
    p4_virtual_pad_update(pad, points, now);
    empty(pad, now + 50);
}

static void check_taps(void)
{
    struct p4_virtual_pad pad = {0};
    p4_virtual_pad_enable(&pad, false);
    empty(&pad, 0);
    tap(&pad, 100, 400, 200);
    assert(!pad.enabled);
    tap(&pad, 300, 410, 200);
    assert(pad.enabled && pad.blocked && !pad.buttons);
    empty(&pad, 400);
    tap(&pad, 500, 400, 200);
    tap(&pad, 650, 400, 200);
    assert(pad.enabled);

    p4_virtual_pad_enable(&pad, false);
    empty(&pad, 1000);
    tap(&pad, 1100, 100, 200);
    tap(&pad, 1700, 100, 200);
    assert(!pad.enabled);
    tap(&pad, 1900, 500, 200);
    assert(!pad.enabled);
    empty(&pad, 2100);
    points[0] = (struct p4_touch_contact){500, 200, true};
    p4_virtual_pad_update(&pad, points, 2200);
    points[0].x = 550;
    p4_virtual_pad_update(&pad, points, 2210);
    empty(&pad, 2250);
    tap(&pad, 2300, 500, 200);
    assert(!pad.enabled);
    /* Hidden: two fingers block until all are lifted. */
    points[0].down = points[1].down = true;
    p4_virtual_pad_update(&pad, points, 2400);
    assert(pad.blocked && !pad.buttons);
    points[1].down = false;
    p4_virtual_pad_update(&pad, points, 2420);
    assert(pad.blocked && !pad.buttons);
    empty(&pad, 2450);
    tap(&pad, 2500, 500, 200);
    assert(!pad.enabled);

    /* Longer than 220 ms is not a tap. */
    p4_virtual_pad_enable(&pad, false);
    empty(&pad, 3000);
    points[0] = (struct p4_touch_contact){300, 200, true};
    p4_virtual_pad_update(&pad, points, 3100);
    empty(&pad, 3321);
    tap(&pad, 3400, 300, 200);
    assert(!pad.enabled);
    /* Second tap more than 60 px away */
    p4_virtual_pad_enable(&pad, false);
    empty(&pad, 4000);
    tap(&pad, 4100, 300, 200);
    tap(&pad, 4200, 361, 200);
    assert(!pad.enabled);

    p4_virtual_pad_enable(&pad, false);
    empty(&pad, UINT32_MAX - 200);
    tap(&pad, UINT32_MAX - 150, 300, 200);
    tap(&pad, 50, 300, 200);
    assert(pad.enabled);
}

static void check_buttons(void)
{
    struct p4_virtual_pad pad = {0};
    p4_virtual_pad_enable(&pad, true);
    empty(&pad, 0);
    /* Visible: three contacts press their groups together. */
    points[0] = (struct p4_touch_contact){20, 270, true};
    points[1] = (struct p4_touch_contact){748, 351, true};
    points[2] = (struct p4_touch_contact){30, 180, true};
    p4_virtual_pad_update(&pad, points, 10);
    assert(pad.buttons == (BUTTON(UP) | BUTTON(LEFT) | BUTTON(A) | BUTTON(L)));
    points[0] = (struct p4_touch_contact){108, 346, true};
    points[1] = (struct p4_touch_contact){684, 415, true};
    p4_virtual_pad_update(&pad, points, 20);
    assert(pad.buttons == (BUTTON(B) | BUTTON(L)));
    /* Between Cross and Circle: both */
    points[1] = (struct p4_touch_contact){716, 383, true};
    p4_virtual_pad_update(&pad, points, 30);
    assert(pad.buttons == (BUTTON(A) | BUTTON(B) | BUTTON(L)));
    points[2] = (struct p4_touch_contact){680, 180, true};
    p4_virtual_pad_update(&pad, points, 40);
    assert(!(pad.buttons & BUTTON(R))); /* Captured by the L1 group. */
    p4_virtual_pad_cancel(&pad);
    p4_virtual_pad_update(&pad, points, 50);
    assert(!pad.buttons);
    empty(&pad, 60);
    points[0] = (struct p4_touch_contact){0, 0, true};
    points[1] = (struct p4_touch_contact){799, 51, true};
    points[2] = (struct p4_touch_contact){400, 50, true};
    points[3] = (struct p4_touch_contact){700, 180, true};
    p4_virtual_pad_update(&pad, points, 70);
    assert(pad.buttons == (BUTTON(SELECT) | BUTTON(START) |
            P4_VIRTUAL_PAD_MENU | BUTTON(R)));
    /* L2 and R2 above L1 and R1, with four face buttons at once */
    empty(&pad, 75);
    points[0] = (struct p4_touch_contact){10, 100, true};
    points[1] = (struct p4_touch_contact){790, 143, true};
    points[2] = (struct p4_touch_contact){684, 287, true};
    points[3] = (struct p4_touch_contact){620, 351, true};
    p4_virtual_pad_update(&pad, points, 76);
    assert(pad.buttons == (BUTTON(L2) | BUTTON(R2) | BUTTON(X) | BUTTON(Y)));
    /* The 6 px gap between L2 and L1 presses nothing. */
    empty(&pad, 77);
    points[0] = (struct p4_touch_contact){10, 146, true};
    p4_virtual_pad_update(&pad, points, 78);
    assert(!pad.buttons);
    p4_virtual_pad_enable(&pad, false);
    assert(!pad.buttons && !pad.enabled);
    p4_virtual_pad_update(&pad, points, 80);
    assert(!pad.buttons && !pad.enabled);
    empty(&pad, 90);
}

/* Face buttons: the face group's center presses nothing, neighbors overlap,
   opposite buttons never press together. */
static void check_faces(void)
{
    const struct p4_pad_rect *face = &p4_pad_rects[P4_PAD_FACE];
    struct p4_virtual_pad pad = {0};
    p4_virtual_pad_enable(&pad, true);
    empty(&pad, 0);
    for (unsigned i = 0; i < P4_PAD_FACES; i++)
    {
        const struct p4_pad_button *b = &p4_pad_faces[i];
        assert(b->x - P4_PAD_FACE_HIT_RADIUS >= face->x &&
                b->x + P4_PAD_FACE_HIT_RADIUS < face->x + face->width);
        assert(b->y - P4_PAD_FACE_HIT_RADIUS >= face->y &&
                b->y + P4_PAD_FACE_HIT_RADIUS < face->y + face->height);
        for (unsigned j = 0; j < P4_PAD_FACES; j++)
        {
            const struct p4_pad_button *c = &p4_pad_faces[j];
            int dx = (int)b->x - (int)c->x, dy = (int)b->y - (int)c->y;
            if (i != j)
                assert(dx * dx + dy * dy >= 4 * P4_PAD_FACE_ART_RADIUS * P4_PAD_FACE_ART_RADIUS);
        }
    }
    unsigned count = 0;
    for (unsigned y = face->y; y < face->y + face->height; y++)
        for (unsigned x = face->x; x < face->x + face->width; x++)
        {
            points[0] = (struct p4_touch_contact){x, y, true};
            p4_virtual_pad_update(&pad, points, 10);
            uint32_t b = pad.buttons;
            assert(!(b & ~p4_pad_region_buttons[P4_PAD_FACE]));
            assert((b & (BUTTON(X) | BUTTON(B))) != (BUTTON(X) | BUTTON(B)));
            assert((b & (BUTTON(Y) | BUTTON(A))) != (BUTTON(Y) | BUTTON(A)));
            count += __builtin_popcount(b) == 2;
            memset(points, 0, sizeof(points));
            p4_virtual_pad_update(&pad, points, 11);
        }
    assert(count);
    points[0] = (struct p4_touch_contact){684, 351, true};
    p4_virtual_pad_update(&pad, points, 20);
    assert(!pad.buttons);
    empty(&pad, 30);
}

/* Every region has its buttons, and rectangles stay on the panel apart. */
static void check_regions(void)
{
    uint32_t all = 0;
    for (unsigned i = 0; i < P4_PAD_REGIONS; i++)
    {
        const struct p4_pad_rect *r = &p4_pad_rects[i];
        assert(r->x + r->width <= 800 && r->y + r->height <= 480);
        assert(p4_pad_region_buttons[i] && !(all & p4_pad_region_buttons[i]));
        all |= p4_pad_region_buttons[i];
        for (unsigned j = 0; j < i; j++)
        {
            const struct p4_pad_rect *s = &p4_pad_rects[j];
            assert(r->x >= s->x + s->width || s->x >= r->x + r->width ||
                    r->y >= s->y + s->height || s->y >= r->y + r->height);
        }
    }
    assert(all == (0xffffu & ~(BUTTON(L3) | BUTTON(R3))) + P4_VIRTUAL_PAD_MENU);
}

static void encode(uint8_t *report, unsigned slot, unsigned x, unsigned y)
{
    uint8_t *p = report + 4 + slot * 7;
    p[0] = 0x80 | (x >> 8); p[1] = x;
    p[2] = y >> 8; p[3] = y;
}

static void check_reports(void)
{
    uint8_t report[74] = {8};
    encode(report, 0, 0, 0);
    encode(report, 4, 479, 799);
    assert(p4_st7123_decode(report, sizeof(report), 5, 480, 800, false, points));
    assert(points[0].down && points[0].x == 799 && points[0].y == 0);
    assert(points[4].down && points[4].x == 0 && points[4].y == 479);
    assert(!points[1].down && !points[9].down);
    assert(p4_st7123_decode(report, sizeof(report), 5, 480, 800, true, points));
    assert(points[0].x == 0 && points[0].y == 479);
    assert(points[4].x == 799 && points[4].y == 0);
    assert(!p4_st7123_decode(report, 38, 5, 480, 800, false, points));
    assert(!p4_st7123_decode(report, 74, 11, 480, 800, false, points));
    encode(report, 0, 480, 0);
    assert(!p4_st7123_decode(report, 74, 5, 480, 800, false, points));
    report[0] = 0;
    assert(p4_st7123_decode(report, 74, 5, 480, 800, false, points));
    for (unsigned i = 0; i < P4_TOUCH_CONTACTS; i++) assert(!points[i].down);
    report[0] = 0x88;
    assert(!p4_st7123_decode(report, 74, 5, 480, 800, false, points));
}

int main(void)
{
    check_taps();
    check_buttons();
    check_faces();
    check_regions();
    check_reports();
    puts("VIRTUAL_PAD PASS: gestures, multi-touch, capture, faces, regions, release, "
            "report bounds, rotation");
}
