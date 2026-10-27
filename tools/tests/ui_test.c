/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_ui.c: fills, tints, frames, the panel, dimming,
   text with "..." and clipping, the marquee timing, panel centering,
   shrinking, messages and pictures cut to the picture size. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "p4_ui.h"

/* The default picture size */
#define W 320
#define H 240

static uint16_t pixels[W * H];

static uint16_t at(int x, int y)
{
    return pixels[y * W + x];
}

/* Whether a character cell holds exactly the glyph in color on background */
static bool glyph_at(int x, int y, char c, uint16_t color, uint16_t background)
{
    const uint8_t *glyph = p4_font_glyph(c);

    for (int row = 0; row < P4_FONT_HEIGHT; row++)
        for (int col = 0; col < P4_FONT_WIDTH; col++)
            if (at(x + col, y + row) != (glyph[row] >> col & 1 ? color : background))
                return false;
    return true;
}

static void clear(uint16_t color)
{
    for (int i = 0; i < W * H; i++)
        pixels[i] = color;
}

int main(void)
{
    /* Blend: half way per channel, low bits dropped first */
    assert(p4_ui_blend(0xffff, 0x0000) == 0x7bef);
    assert(p4_ui_blend(0xf800, 0x07e0) == 0x7be0);
    assert(p4_ui_blend(0x1234, 0x1234) == (0x1234 & 0xf7de));

    clear(0);
    p4_ui_fill(pixels, 10, 20, 3, 2, 0xabcd);
    assert(at(10, 20) == 0xabcd && at(12, 21) == 0xabcd);
    assert(!at(9, 20) && !at(13, 20) && !at(10, 19) && !at(10, 22));
    p4_ui_tint(pixels, 10, 20, 4, 1, 0xffff);
    assert(at(10, 20) == p4_ui_blend(0xabcd, 0xffff) && at(13, 20) == 0x7bef);
    assert(at(10, 21) == 0xabcd);

    /* A frame touches only the rectangle's edge. */
    clear(0);
    p4_ui_frame(pixels, 5, 6, 10, 4, 0x1111);
    for (int x = 5; x < 15; x++)
        assert(at(x, 6) == 0x1111 && at(x, 9) == 0x1111);
    assert(at(5, 7) == 0x1111 && at(14, 8) == 0x1111 && !at(6, 7) && !at(13, 8));
    assert(!at(4, 6) && !at(15, 6) && !at(5, 5) && !at(5, 10));

    /* The panel: border, see-through inside, nothing outside */
    clear(0x8410);
    p4_ui_panel(pixels);
    assert(at(P4_UI_PANEL_X, P4_UI_PANEL_Y) == P4_UI_COLOR_BORDER);
    assert(at(P4_UI_PANEL_X + P4_UI_PANEL_W - 1,
            P4_UI_PANEL_Y + P4_UI_PANEL_H - 1) == P4_UI_COLOR_BORDER);
    assert(at(P4_UI_PANEL_X + 1, P4_UI_PANEL_Y + 1)
            == p4_ui_blend(0x8410, P4_UI_COLOR_PANEL));
    assert(at(P4_UI_PANEL_X - 1, P4_UI_PANEL_Y) == 0x8410);
    assert(at(P4_UI_PANEL_X, P4_UI_PANEL_Y + P4_UI_PANEL_H) == 0x8410);
    /* The panel lies between the 15-row status bars. */
    assert(P4_UI_PANEL_Y >= 15 && P4_UI_PANEL_Y + P4_UI_PANEL_H <= H - 15);

    /* Dimming halves every channel. */
    clear(0xffff);
    pixels[1] = 0xf800;
    pixels[2] = 0x07e0;
    p4_ui_dim(pixels);
    assert(pixels[0] == 0x7bef && pixels[1] == 0x7800 && pixels[2] == 0x03e0);
    assert(pixels[W * H - 1] == 0x7bef);

    /* Text: one glyph per cell, at most max_chars; longer text ends in "..." */
    clear(0);
    p4_ui_text(pixels, 3, 4, "Ab~", 10, 0xffff);
    assert(glyph_at(3, 4, 'A', 0xffff, 0) && glyph_at(10, 4, 'b', 0xffff, 0)
            && glyph_at(17, 4, '~', 0xffff, 0) && glyph_at(24, 4, ' ', 0xffff, 0));
    clear(0);
    p4_ui_text(pixels, 0, 0, "abcdefgh", 6, 0xffff);
    assert(glyph_at(0, 0, 'a', 0xffff, 0) && glyph_at(14, 0, 'c', 0xffff, 0));
    for (int i = 3; i < 6; i++)
        assert(glyph_at(i * P4_FONT_WIDTH, 0, '.', 0xffff, 0));
    assert(glyph_at(6 * P4_FONT_WIDTH, 0, ' ', 0xffff, 0));
    /* Exactly max_chars is not cut; other bytes show as '?'. */
    clear(0);
    p4_ui_text(pixels, 0, 0, "abcdef", 6, 0xffff);
    assert(glyph_at(35, 0, 'f', 0xffff, 0));
    clear(0);
    p4_ui_text(pixels, 0, 0, "\x01" "a\xc3\xa9" "b", 4, 0xffff);
    assert(glyph_at(0, 0, '?', 0xffff, 0) && glyph_at(7, 0, 'a', 0xffff, 0)
            && glyph_at(14, 0, '?', 0xffff, 0) && glyph_at(21, 0, 'b', 0xffff, 0));
    assert(p4_ui_text_width("") == 0 && p4_ui_text_width("abc") == 21);
    assert(p4_ui_text_width("a\xe2\x80\x94" "b") == 21);
    clear(0);
    p4_ui_text_clip(pixels, 0, 0, "\xc3\xa9" "x", 0, 14, 0xffff);
    assert(glyph_at(0, 0, '?', 0xffff, 0) && glyph_at(7, 0, 'x', 0xffff, 0));

    /* Clipped text shifts left and draws only inside its box. */
    clear(0);
    p4_ui_text_clip(pixels, 20, 30, "WWWW", 7, 14, 0xffff);
    assert(glyph_at(20, 30, 'W', 0xffff, 0) && glyph_at(27, 30, 'W', 0xffff, 0));
    for (int y = 30; y < 30 + P4_FONT_HEIGHT; y++)
        for (int x = 0; x < W; x++)
            if (x < 20 || x >= 34)
                assert(!at(x, y));
    clear(0);
    p4_ui_text_clip(pixels, 20, 30, "MM", 3, 14, 0xffff);
    const uint8_t *m = p4_font_glyph('M');
    for (int row = 0; row < P4_FONT_HEIGHT; row++)
        for (int col = 0; col < P4_FONT_WIDTH; col++)
        {
            int x = 20 - 3 + col;
            if (x >= 20)
                assert(at(x, 30 + row) == (m[row] >> col & 1 ? 0xffff : 0));
        }

    /* Marquee: waits 1 s, steps a pixel every 30 ms, waits at the end, restarts. */
    struct p4_ui_marquee marquee;
    p4_ui_marquee_reset(&marquee, 1000);
    assert(!p4_ui_marquee_step(&marquee, 100, 100, 5000000));
    assert(!p4_ui_marquee_step(&marquee, 103, 100, 1000000) && !marquee.offset);
    assert(p4_ui_marquee_step(&marquee, 103, 100, 1001000) && marquee.offset == 1);
    assert(!p4_ui_marquee_step(&marquee, 103, 100, 1030999));
    assert(p4_ui_marquee_step(&marquee, 103, 100, 1031000) && marquee.offset == 2);
    assert(p4_ui_marquee_step(&marquee, 103, 100, 1061000) && marquee.offset == 3);
    /* At the end it waits a second, then starts over and waits again. */
    assert(!p4_ui_marquee_step(&marquee, 103, 100, 2060999));
    assert(p4_ui_marquee_step(&marquee, 103, 100, 2061000) && !marquee.offset);
    assert(!p4_ui_marquee_step(&marquee, 103, 100, 3060999));

    /* At 400 x 240 the panel stays centered. Shrink keeps the top left pixel
       of each block. */
    static uint16_t panel[W * 2 * H * 2];
    p4_ui_set_size(400, 240);
    assert(P4_UI_PANEL_X == 60 && P4_UI_PANEL_Y == 16);
    p4_ui_set_size(160, 120);
    for (int i = 0; i < W * H * 4; i++)
        panel[i] = i;
    p4_ui_shrink(pixels, panel, 4);
    for (int y = 0; y < 120; y++)
        for (int x = 0; x < 160; x++)
            assert(pixels[y * 160 + x] == (uint16_t)((y * 4 * 640 + x * 4)));
    p4_ui_set_size(W, H);

    /* Message: two centered lines on a cleared frame narrower than its pitch */
    clear(0x1234);
    p4_ui_message(pixels, W * 2, 300, H, "SD", "Wait");
    assert(glyph_at(143, 104, 'S', 0xffff, 0) && glyph_at(150, 104, 'D', 0xffff, 0));
    for (int i = 0; i < 4; i++)
        assert(glyph_at(136 + i * P4_FONT_WIDTH, 123, "Wait"[i], 0xffff, 0));
    int lit = 0;
    for (int i = 0; i < W * H; i++)
    {
        assert(pixels[i] == 0 || pixels[i] == 0xffff);
        lit += pixels[i] != 0;
    }
    int bits = 0;
    for (const char *c = "SDWait"; *c; c++)
        for (int row = 0; row < P4_FONT_HEIGHT; row++)
            bits += __builtin_popcount(p4_font_glyph(*c)[row]);
    assert(lit == bits);

    /* A 120 x 90 picture, inside and cut at each edge */
    static uint16_t image[120 * 90];
    for (int i = 0; i < 120 * 90; i++)
        image[i] = 0x8000 | i;
    const int places[][2] = {{100, 70}, {-30, -20}, {W - 50, H - 40}, {-200, 10}, {W, 0}};
    for (unsigned k = 0; k < sizeof(places) / sizeof(places[0]); k++)
    {
        int x0 = places[k][0], y0 = places[k][1];
        clear(0x1234);
        p4_ui_image(pixels, x0, y0, 120, 90, image);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                bool inside = x >= x0 && x < x0 + 120 && y >= y0 && y < y0 + 90;
                assert(at(x, y) == (inside ? image[(y - y0) * 120 + x - x0] : 0x1234));
            }
    }
    printf("PASS\n");
    return 0;
}
