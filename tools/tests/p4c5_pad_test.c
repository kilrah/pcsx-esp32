/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* P4C5 pad pictures: after any sequence of presses, the small picture
   equals the one drawn from scratch for the buttons (both rotations), so a
   region's drawing leaves the others as they were; the strips are scaled
   again only after a change; a frame takes one blend per strip. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_dsi_pad.c"

int mock_mutex;
void mock_before_take(void)
{
}

void *heap_caps_malloc(size_t size, unsigned caps)
{
    return malloc(size);
}
void heap_caps_free(void *p)
{
    free(p);
}
void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    return malloc(size);
}
static unsigned blends, scales;
struct source_blend { unsigned x, y, w, h; const uint32_t *pixels; };
static struct source_blend source_blends[8];
static unsigned source_count;
esp_err_t p4_dsi_lcd_blend_source(uint16_t *frame, unsigned pic_w, unsigned pic_h, size_t bytes,
        const struct p4_dsi_overlay_crop *crop, unsigned width, unsigned height, unsigned x,
        unsigned y, unsigned opacity)
{
    if (source_count < 8)
        source_blends[source_count] = (struct source_blend){x, y, width, height, crop->pixels};
    source_count++;
    assert(crop->x + width <= crop->pitch && crop->y + height <= crop->rows);
    assert(x + width <= pic_w && y + height <= pic_h && (size_t)pic_w * pic_h * 2 <= bytes);
    return ESP_OK;
}
esp_err_t p4_dsi_lcd_pad_scale(const uint32_t *small, unsigned small_w, unsigned small_h,
        const struct p4_pad_rect *r, uint32_t *strip)
{
    assert(small_w == SMALL_W && small_h == SMALL_H);
    assert(r->x % 2 == 0 && r->y % 2 == 0 && r->width % 2 == 0 && r->height % 2 == 0);
    assert((r->x + r->width) / 2 <= small_w && (r->y + r->height) / 2 <= small_h);
    scales++;
    return ESP_OK;
}
esp_err_t p4_dsi_lcd_blend_crop(uint16_t *frame, const struct p4_dsi_overlay_crop *crop,
        unsigned width, unsigned height, unsigned x, unsigned y, unsigned opacity)
{
    assert(crop->x + width <= crop->pitch && crop->y + height <= crop->rows);
    assert(x + width <= 480 && y + height <= 800);
    blends++;
    return ESP_OK;
}

/* The button subsets of a region, in an order where each step changes one
   button, then back to none */
static unsigned subsets(uint32_t buttons, uint32_t *out)
{
    uint32_t bits[32];
    unsigned n = 0, count = 0;

    for (unsigned b = 0; b < 32; b++)
        if (buttons & 1u << b)
            bits[n++] = 1u << b;
    for (unsigned g = 0; g < 1u << n; g++)
    {
        unsigned gray = g ^ g >> 1;
        uint32_t mask = 0;
        for (unsigned b = 0; b < n; b++)
            if (gray & 1u << b)
                mask |= bits[b];
        out[count++] = mask;
    }
    out[count++] = 0;
    return count;
}

int main(void)
{
    static uint32_t masks[64];
    unsigned checked = 0;

    p4_dsi_pad_init();
    assert(pad_prepare() == ESP_OK);
    for (unsigned region = 0; region < P4_PAD_REGIONS; region++)
    {
        uint32_t *strip = s_small;
        size_t bytes = SMALL_W * SMALL_H * sizeof(uint32_t);
        uint32_t *want = malloc(bytes);
        unsigned count = subsets(p4_pad_region_buttons[region], masks);

        for (unsigned i = 0; i < count; i++)
        {
            pad_build(region, masks[i]);
            memcpy(want, strip, bytes);
            /* the same mask reached by presses from the released picture */
            pad_build(region, 0);
            for (unsigned k = 0; k <= i; k++)
                pad_update(region, masks[k]);
            assert(s_masks[region] == masks[i]);
            assert(!memcmp(want, strip, bytes));
            /* and from the picture of the step before */
            if (i)
            {
                pad_build(region, masks[i - 1]);
                pad_update(region, masks[i]);
                assert(!memcmp(want, strip, bytes));
            }
            checked++;
        }
        free(want);
    }
    /* one blend per strip, whole panel and the 640 x 480 game area of the rotated panel */
    static uint16_t frame[480 * 800];
    blends = scales = 0;
    assert(p4_dsi_pad_draw(frame, P4_VIRTUAL_PAD_VISIBLE, 25, 0, 480, 0, 800) == ESP_OK);
    assert(blends == STRIPS && scales == STRIPS);
    blends = scales = 0;
    assert(p4_dsi_pad_draw(frame, P4_VIRTUAL_PAD_VISIBLE, 25, 0, 480, 80, 720) == ESP_OK);
    assert(blends == STRIPS && scales == 0);
    assert(p4_dsi_pad_draw(frame, P4_VIRTUAL_PAD_VISIBLE | BUTTON(START), 25, 0, 480, 80, 720) == ESP_OK);
    assert(scales == STRIPS);
    /* A 320x240 source shown 2x at x 80: each strip over the game at the
       source size, sampled from the small picture; kept until the pad changes */
    static uint16_t source[320 * 240];
    const struct p4_dsi_pad_map map = {0, 0, 320, 240, 80, 0, 32, 32};
    source_count = 0;
    assert(p4_dsi_pad_source(source, 320, 240, sizeof(source), &map, P4_VIRTUAL_PAD_VISIBLE, 25)
            == ESP_OK);
    assert(source_count == STRIPS);
    /* left: shown x 80..216, y 0..454 -> source 0..68, 0..227; right: 568..720 ->
       244..320; MENU: 358..442, 0..52 -> 139..181, 0..26 */
    assert(source_blends[0].x == 0 && source_blends[0].w == 68 && source_blends[0].h == 227);
    assert(source_blends[1].x == 244 && source_blends[1].w == 76 && source_blends[1].h == 232);
    assert(source_blends[2].x == 139 && source_blends[2].w == 42 && source_blends[2].h == 26);
    /* source (x, y) samples shown (81 + 2x, 1 + 2y), small (40 + x, y) */
    for (unsigned y = 0; y < 227; y++)
        for (unsigned x = 0; x < 68; x++)
            assert(source_blends[0].pixels[y * 68 + x] == s_small[y * SMALL_W + 40 + x]);
    const uint32_t *kept = source_blends[0].pixels;
    source_count = 0;
    assert(p4_dsi_pad_source(source, 320, 240, sizeof(source), &map, P4_VIRTUAL_PAD_VISIBLE, 25)
            == ESP_OK);
    assert(source_count == STRIPS && source_blends[0].pixels == kept);
    /* A press makes them again */
    source_count = 0;
    assert(p4_dsi_pad_source(source, 320, 240, sizeof(source), &map,
            P4_VIRTUAL_PAD_VISIBLE | BUTTON(SELECT), 25) == ESP_OK);
    assert(source_count == STRIPS);
    p4_dsi_pad_shutdown();
    for (unsigned i = 0; i < STRIPS; i++)
        assert(!s_strips[i]);
    assert(!s_small);
    printf("P4C5_PAD PASS: %u masks\n", checked);
    return 0;
}
