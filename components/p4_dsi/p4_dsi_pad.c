/* Cached virtual controls in native panel orientation.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdkconfig.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "p4_font.h"
#include "p4_virtual_pad.h"
#include "pcsx_serial_protocol.h"
#include "p4_dsi_native.h"
#include "p4_dsi_overlay.h"
#include "p4_dsi_pad.h"

#define BUTTON(name) PCSX_SERIAL_##name
#define FACE_R P4_PAD_FACE_ART_RADIUS
static atomic_uint s_opacity = 25;
/* The pad is drawn at half size into one small picture of the shown panel;
   a press changes only the fill color of its part. After a change the PPA
   scales it 2x into three strips in the native orientation, each blended
   once per frame: the left column, the right column and MENU. */
#define SMALL_W 400
#define SMALL_H 240
enum { STRIP_LEFT, STRIP_RIGHT, STRIP_MENU, STRIPS };
static const struct p4_pad_rect s_strip_rects[STRIPS] = {
    [STRIP_LEFT] = {0, 0, 216, 454},
    [STRIP_RIGHT] = {568, 0, 232, 464},
    [STRIP_MENU] = {358, 0, 84, 52},
};
/* The pad is laid out for an 800x480 panel. On a larger one the left
   column keeps to the left edge, the right one to the right edge and MENU
   to the middle, all of it to the middle rows. */
#define PAD_W 800
#define PAD_H 480
_Static_assert(LCD_WIDTH >= PAD_W && LCD_HEIGHT >= PAD_H, "the pad fits the panel");
static const unsigned s_strip_dx[STRIPS] = {
    [STRIP_LEFT] = 0,
    [STRIP_RIGHT] = LCD_WIDTH - PAD_W,
    [STRIP_MENU] = (LCD_WIDTH - PAD_W) / 2,
};
#define PAD_DY ((LCD_HEIGHT - PAD_H) / 2)

/* A strip's rectangle on the shown panel */
static struct rect strip_shown(unsigned strip)
{
    const struct p4_pad_rect *r = &s_strip_rects[strip];

    return (struct rect){r->x + s_strip_dx[strip], r->y + PAD_DY, r->width, r->height};
}
static uint32_t *s_small, *s_strips[STRIPS];
static uint32_t s_masks[P4_PAD_REGIONS];
/* The small picture changed since the strips were scaled */
static bool s_dirty;
/* Changes of the small picture */
static unsigned s_version = 1;
/* The LCD task (borders) and the scale's caller (source frames) */
static SemaphoreHandle_t s_lock;

/* The pad parts over the game at the source size, per map (two: the fields
   of a frame shown at two panel rows per line differ by one row) */
#define SOURCE_ENTRIES 2
struct source_part
{
    uint32_t *pixels;
    unsigned x, y, w, h;
};
static struct source_entry
{
    struct p4_dsi_pad_map map;
    unsigned version;
    struct source_part parts[STRIPS];
} s_source[SOURCE_ENTRIES];
static unsigned s_source_next;

/* The small-picture pixel of region pixel x, y (shown, full size) */
static uint32_t *pad_at(unsigned region, unsigned x, unsigned y)
{
    const struct p4_pad_rect *r = &p4_pad_rects[region];

    return &s_small[(r->y + y) / 2 * SMALL_W + (r->x + x) / 2];
}

static void pad_pixel(unsigned region, unsigned x, unsigned y, uint32_t color)
{
    *pad_at(region, x, y) = color;
}

static uint32_t pad_color(bool pressed, bool border)
{
    return border ? 0xb0ffffffu : pressed ? 0xa090bbd8u : 0x50000000u;
}

static void pad_text(unsigned region, int cx, int cy, const char *text)
{
    unsigned length = strlen(text);
    int x0 = cx - length * P4_FONT_WIDTH;
    int y0 = cy - P4_FONT_HEIGHT;
    const struct p4_pad_rect *r = &p4_pad_rects[region];
    for (unsigned i = 0; i < length; i++)
    {
        const uint8_t *glyph = p4_font_glyph(text[i]);
        for (unsigned y = 0; y < P4_FONT_HEIGHT * 2; y++)
            for (unsigned x = 0; x < P4_FONT_WIDTH * 2; x++)
            {
                int px = x0 + i * P4_FONT_WIDTH * 2 + x, py = y0 + y;
                if (px >= 0 && px < (int)r->width && py >= 0 && py < (int)r->height &&
                        (glyph[y / 2] & (1u << (x / 2))))
                    pad_pixel(region, px, py, 0xe8ffffffu);
            }
    }
}

/* The face center in region pixels */
static void face_center(unsigned face, int *cx, int *cy)
{
    const struct p4_pad_rect *r = &p4_pad_rects[P4_PAD_FACE];
    *cx = (int)p4_pad_faces[face].x - (int)r->x;
    *cy = (int)p4_pad_faces[face].y - (int)r->y;
}

/* The face symbol, 3 px lines within 16 px of the center */
static bool face_symbol(unsigned face, int dx, int dy)
{
    int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;

    switch (face)
    {
    case P4_PAD_TRIANGLE:
        /* Apex 16 px up, base 12 px down and 32 px wide */
        return dy <= 12 && 7 * ax <= 4 * (dy + 16) &&
                !(dy <= 9 && 7 * ax <= 4 * (dy + 10));
    case P4_PAD_CIRCLE:
        return dx * dx + dy * dy <= 16 * 16 && dx * dx + dy * dy >= 13 * 13;
    case P4_PAD_CROSS:
        return ax <= 14 && ay <= 14 && (ax - ay <= 2 && ay - ax <= 2);
    default:
        return ax <= 13 && ay <= 13 && (ax >= 11 || ay >= 11);
    }
}

static void pad_build(unsigned region, uint32_t mask)
{
    const struct p4_pad_rect *r = &p4_pad_rects[region];
    for (unsigned y = 0; y < r->height; y++)
        for (unsigned x = 0; x < r->width; x++)
        {
            uint32_t color = 0;
            if (region == P4_PAD_FACE)
            {
                for (unsigned i = 0; i < P4_PAD_FACES; i++)
                {
                    int cx, cy;
                    face_center(i, &cx, &cy);
                    int dx = x - cx, dy = y - cy;
                    unsigned d = dx * dx + dy * dy;
                    if (d < FACE_R * FACE_R)
                        color = face_symbol(i, dx, dy) ? 0xe8ffffffu :
                                pad_color(mask & p4_pad_faces[i].button,
                                        d >= (FACE_R - 2) * (FACE_R - 2));
                }
            }
            else if (region == P4_PAD_DPAD)
            {
                bool vertical = x >= 72 && x < 144;
                bool horizontal = y >= 72 && y < 144;
                if (vertical || horizontal)
                {
                    bool edge = x < 2 || x >= 214 || y < 2 || y >= 214 ||
                            (!horizontal && (x < 74 || x >= 142)) ||
                            (!vertical && (y < 74 || y >= 142));
                    bool pressed = (x < 72 && (mask & BUTTON(LEFT))) ||
                            (x >= 144 && (mask & BUTTON(RIGHT))) ||
                            (y < 72 && (mask & BUTTON(UP))) ||
                            (y >= 144 && (mask & BUTTON(DOWN)));
                    color = pad_color(pressed, edge);
                }
            }
            else
                color = pad_color(mask != 0, x < 2 || y < 2 ||
                        x >= r->width - 2 || y >= r->height - 2);
            pad_pixel(region, x, y, color);
        }
    static const char *const labels[] = {"SELECT", "START", "MENU", "L1", "R1", "L2", "R2"};
    if (region < P4_PAD_DPAD)
        pad_text(region, r->width / 2, r->height / 2, labels[region]);
    else if (region == P4_PAD_DPAD)
    {
        pad_text(region, 108, 36, "^");
        pad_text(region, 108, 180, "v");
        pad_text(region, 36, 108, "<");
        pad_text(region, 180, 108, ">");
    }
    s_masks[region] = mask;
    s_dirty = true;
    s_version++;
}

/* The small picture and the strips */
size_t p4_dsi_pad_bytes(void)
{
    size_t bytes = P4_DSI_PAD_BYTES((size_t)SMALL_W * SMALL_H * sizeof(uint32_t));

    for (unsigned i = 0; i < STRIPS; i++)
        bytes += P4_DSI_PAD_BYTES((size_t)s_strip_rects[i].width * s_strip_rects[i].height
                * sizeof(uint32_t));
    return bytes;
}

static esp_err_t pad_prepare(void)
{
    size_t small = (size_t)SMALL_W * SMALL_H * sizeof(uint32_t);

    s_small = heap_caps_aligned_alloc(P4_DSI_PAD_ALIGN, P4_DSI_PAD_BYTES(small),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!s_small)
        return ESP_ERR_NO_MEM;
    /* Transparent between the regions */
    memset(s_small, 0, small);
    for (unsigned i = 0; i < STRIPS; i++)
    {
        size_t bytes = (size_t)s_strip_rects[i].width * s_strip_rects[i].height * sizeof(uint32_t);
        s_strips[i] = heap_caps_aligned_alloc(P4_DSI_PAD_ALIGN, P4_DSI_PAD_BYTES(bytes),
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!s_strips[i])
            return ESP_ERR_NO_MEM;
    }
    for (unsigned i = 0; i < P4_PAD_REGIONS; i++)
        pad_build(i, 0);
    return ESP_OK;
}

/* The fill color of one part, released to pressed or back; borders and
   text keep theirs. */
static inline void pad_fill(uint32_t *pixel, bool pressed)
{
    if (*pixel == pad_color(!pressed, false))
        *pixel = pad_color(pressed, false);
}

/* A rectangle of region pixels */
static void pad_recolor(unsigned region, bool pressed,
        unsigned x, unsigned y, unsigned width, unsigned height)
{
    for (unsigned j = 0; j < height; j++)
        for (unsigned i = 0; i < width; i++)
            pad_fill(pad_at(region, x + i, y + j), pressed);
    s_dirty = true;
    s_version++;
}

/* One face button's circle; neighbors' boxes overlap, their circles do
   not. */
static void pad_recolor_face(unsigned face, bool pressed)
{
    int cx, cy;

    face_center(face, &cx, &cy);
    for (int y = cy - FACE_R; y < cy + FACE_R; y++)
        for (int x = cx - FACE_R; x < cx + FACE_R; x++)
        {
            int dx = x - cx, dy = y - cy;
            if (dx * dx + dy * dy >= FACE_R * FACE_R)
                continue;
            pad_fill(pad_at(P4_PAD_FACE, x, y), pressed);
        }
    s_dirty = true;
    s_version++;
}

static void pad_update(unsigned region, uint32_t mask)
{
    uint32_t changed = s_masks[region] ^ mask;
    const struct p4_pad_rect *r = &p4_pad_rects[region];

    if (region < P4_PAD_DPAD)
    {
        if (changed)
            pad_recolor(region, mask != 0, 0, 0, r->width, r->height);
    }
    else if (region == P4_PAD_FACE)
    {
        for (unsigned i = 0; i < P4_PAD_FACES; i++)
            if (changed & p4_pad_faces[i].button)
                pad_recolor_face(i, mask & p4_pad_faces[i].button);
    }
    else
    {
        if (changed & BUTTON(UP)) pad_recolor(region, mask & BUTTON(UP), 72, 0, 72, 72);
        if (changed & BUTTON(DOWN)) pad_recolor(region, mask & BUTTON(DOWN), 72, 144, 72, 72);
        if (changed & BUTTON(LEFT)) pad_recolor(region, mask & BUTTON(LEFT), 0, 72, 72, 72);
        if (changed & BUTTON(RIGHT)) pad_recolor(region, mask & BUTTON(RIGHT), 144, 72, 72, 72);
    }
    s_masks[region] = mask;
}

/* One strip in one blend, clipped to x0..x1, y0..y1 of the native frame */
static esp_err_t pad_blend(uint16_t *frame, unsigned strip, unsigned opacity,
        unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    struct rect n = native_rect(strip_shown(strip));
    unsigned x = n.x, y = n.y;
    unsigned top = y < y0 ? y0 : y;
    unsigned bottom = y + n.h > y1 ? y1 : y + n.h;
    unsigned left = x < x0 ? x0 : x;
    unsigned right = x + n.w > x1 ? x1 : x + n.w;

    if (top >= bottom || left >= right)
        return ESP_OK;
    const struct p4_dsi_overlay_crop crop = {
        s_strips[strip], n.w, n.h, left - x, top - y,
    };
    return p4_dsi_lcd_blend_crop(frame, &crop, right - left, bottom - top, left, top, opacity);
}

static void shutdown_locked(void);
static esp_err_t draw_locked(uint16_t *frame, unsigned opacity,
        unsigned x0, unsigned x1, unsigned y0, unsigned y1);

void p4_dsi_pad_init(void)
{
    if (!s_lock)
        s_lock = xSemaphoreCreateMutex();
}

/* The small picture made and its buttons as in state; under the lock */
static esp_err_t pad_ready(uint32_t state)
{
    if (!s_small)
    {
        esp_err_t result = pad_prepare();
        if (result != ESP_OK)
        {
            shutdown_locked();
            return result;
        }
        s_version++;
    }
    for (unsigned region = 0; region < P4_PAD_REGIONS; region++)
    {
        uint32_t mask = state & p4_pad_region_buttons[region];
        if (s_masks[region] != mask)
            pad_update(region, mask);
    }
    return ESP_OK;
}

/* The parts of entry e for map m: each strip over the game, sampled from the
   small picture at the centers of the shown pixels each source pixel fills */
static esp_err_t source_build(struct source_entry *e, const struct p4_dsi_pad_map *m)
{
    unsigned gx0 = m->out_x, gx1 = m->out_x + m->in_w * m->scale_x / 16;
    unsigned gy0 = m->out_y, gy1 = m->out_y + m->in_h * m->scale_y / 16;

    for (unsigned i = 0; i < STRIPS; i++)
    {
        struct source_part *p = &e->parts[i];
        struct rect r = strip_shown(i);
        unsigned x0 = r.x > gx0 ? r.x : gx0, x1 = r.x + r.w < gx1 ? r.x + r.w : gx1;
        unsigned y0 = r.y > gy0 ? r.y : gy0, y1 = r.y + r.h < gy1 ? r.y + r.h : gy1;

        heap_caps_free(p->pixels);
        *p = (struct source_part){0};
        if (x0 >= x1 || y0 >= y1)
            continue;
        p->x = m->in_x + (x0 - m->out_x) * 16 / m->scale_x;
        p->y = m->in_y + (y0 - m->out_y) * 16 / m->scale_y;
        unsigned sx1 = m->in_x + ((x1 - m->out_x) * 16 + m->scale_x - 1) / m->scale_x;
        unsigned sy1 = m->in_y + ((y1 - m->out_y) * 16 + m->scale_y - 1) / m->scale_y;
        if (sx1 > m->in_x + m->in_w)
            sx1 = m->in_x + m->in_w;
        if (sy1 > m->in_y + m->in_h)
            sy1 = m->in_y + m->in_h;
        p->w = sx1 - p->x;
        p->h = sy1 - p->y;
        p->pixels = heap_caps_aligned_alloc(P4_DSI_PAD_ALIGN,
                P4_DSI_PAD_BYTES((size_t)p->w * p->h * sizeof(uint32_t)),
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!p->pixels)
        {
            *p = (struct source_part){0};
            return ESP_ERR_NO_MEM;
        }
        for (unsigned y = 0; y < p->h; y++)
            for (unsigned x = 0; x < p->w; x++)
            {
                unsigned sx = m->out_x + ((p->x + x - m->in_x) * 2 + 1) * m->scale_x / 32;
                unsigned sy = m->out_y + ((p->y + y - m->in_y) * 2 + 1) * m->scale_y / 32;
                bool inside = sx >= r.x && sx < r.x + r.w && sy >= r.y && sy < r.y + r.h;
                /* The small picture is in pad pixels */
                p->pixels[y * p->w + x] = inside ? s_small[(sy - PAD_DY) / 2 * SMALL_W
                        + (sx - s_strip_dx[i]) / 2] : 0;
            }
    }
    e->map = *m;
    e->version = s_version;
    return ESP_OK;
}

esp_err_t p4_dsi_pad_source(uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_pad_map *map, uint32_t state, unsigned opacity)
{
    if (!(state & P4_VIRTUAL_PAD_VISIBLE))
        return ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t result = pad_ready(state);
    struct source_entry *e = NULL;
    for (unsigned i = 0; i < SOURCE_ENTRIES && !e; i++)
        if (!memcmp(&s_source[i].map, map, sizeof(*map)))
            e = &s_source[i];
    if (result == ESP_OK && (!e || e->version != s_version))
    {
        if (!e)
        {
            e = &s_source[s_source_next];
            s_source_next = (s_source_next + 1) % SOURCE_ENTRIES;
        }
        result = source_build(e, map);
        if (result != ESP_OK)
            memset(&e->map, 0, sizeof(e->map));
    }
    for (unsigned i = 0; result == ESP_OK && i < STRIPS; i++)
    {
        const struct source_part *p = &e->parts[i];
        if (!p->w)
            continue;
        const struct p4_dsi_overlay_crop crop = {p->pixels, p->w, p->h, 0, 0};
        result = p4_dsi_lcd_blend_source(frame, pic_w, pic_h, bytes, &crop, p->w, p->h, p->x, p->y,
                opacity);
    }
    xSemaphoreGive(s_lock);
    return result;
}

esp_err_t p4_dsi_pad_draw(uint16_t *frame, uint32_t state, unsigned opacity,
        unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    if (!(state & P4_VIRTUAL_PAD_VISIBLE))
        return ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t result = pad_ready(state);
    if (result == ESP_OK)
        result = draw_locked(frame, opacity, x0, x1, y0, y1);
    xSemaphoreGive(s_lock);
    return result;
}

/* Scales the strips again after a change, then blends them clipped */
static esp_err_t draw_locked(uint16_t *frame, unsigned opacity,
        unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    for (unsigned strip = 0; s_dirty && strip < STRIPS; strip++)
    {
        esp_err_t result = p4_dsi_lcd_pad_scale(s_small, SMALL_W, SMALL_H, &s_strip_rects[strip],
                s_strips[strip]);
        if (result != ESP_OK)
            return result;
    }
    s_dirty = false;
    for (unsigned strip = 0; strip < STRIPS; strip++)
    {
        esp_err_t result = pad_blend(frame, strip, opacity, x0, x1, y0, y1);
        if (result != ESP_OK)
            return result;
    }
    return ESP_OK;
}

void p4_dsi_pad_touch(struct p4_touch_contact *contacts, bool visible)
{
#if LCD_WIDTH != PAD_W || LCD_HEIGHT != PAD_H
    /* Hidden, the shown positions stay (the double tap compares them). */
    if (!visible)
        return;
    for (unsigned i = 0; i < P4_TOUCH_CONTACTS; i++)
    {
        struct p4_touch_contact *c = &contacts[i];
        int strip = -1;

        if (!c->down)
            continue;
        for (unsigned s = 0; s < STRIPS && strip < 0; s++)
        {
            struct rect r = strip_shown(s);
            if (c->x >= r.x && c->x < r.x + r.w && c->y >= r.y && c->y < r.y + r.h)
                strip = s;
        }
        /* Outside the strips: a pad pixel without a button, away from the
           D-pad and the face buttons */
        if (strip < 0)
        {
            c->x = PAD_W / 2;
            c->y = PAD_H / 2;
            continue;
        }
        c->x -= s_strip_dx[strip];
        c->y -= PAD_DY;
    }
#else
    /* The panel is the pad's: as shown */
    (void)contacts;
    (void)visible;
#endif
}

unsigned p4_dsi_pad_opacity(void)
{
    return atomic_load_explicit(&s_opacity, memory_order_relaxed);
}

void p4_dsi_pad_set_opacity(unsigned percent, void (*changed)(void))
{
    if (percent != 25 && percent != 50 && percent != 100)
        return;
    if (atomic_exchange_explicit(&s_opacity, percent, memory_order_relaxed) != percent &&
            changed)
        changed();
}

void p4_dsi_pad_shutdown(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    shutdown_locked();
    xSemaphoreGive(s_lock);
}

static void shutdown_locked(void)
{
    for (unsigned i = 0; i < SOURCE_ENTRIES; i++)
    {
        for (unsigned j = 0; j < STRIPS; j++)
            heap_caps_free(s_source[i].parts[j].pixels);
        memset(&s_source[i], 0, sizeof(s_source[i]));
    }
    for (unsigned i = 0; i < STRIPS; i++)
    {
        heap_caps_free(s_strips[i]);
        s_strips[i] = NULL;
    }
    heap_caps_free(s_small);
    s_small = NULL;
}
