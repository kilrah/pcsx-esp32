/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cspace.h"

#define GUARD 16
#define FILL 0xa5a5

static uint16_t rgb565(uint16_t p)
{
    return (p & 0x1f) << 11 | (p & 0x3e0) << 1 | (p & 0x7c00) >> 10;
}

#ifdef PCSX_CSPACE_ESP_PIE
/* Scalar stand-in that checks the ESP PIE calling contract. */
static int esp_pie_calls;

void bgr555_to_rgb565_esp_pie(void *dst, const void *src, int pixels)
{
    assert(!((uintptr_t)dst & 15) && !((uintptr_t)src & 15));
    assert(pixels > 0 && !(pixels & 7));
    for (int i = 0; i < pixels; i++)
        ((uint16_t *)dst)[i] = rgb565(((const uint16_t *)src)[i]);
    esp_pie_calls++;
}
#endif

static uint16_t pattern(int i)
{
    return (uint16_t)(i * 40503u + 12345u);
}

/* The source ends at the end of its allocation, so reads past the last
   pixel fail under ASan. Writes outside the output change its guards. */
static void check(int src_ofs, int dst_ofs, int pixels)
{
    uint16_t *src_buf = malloc((src_ofs + pixels) * 2 + !pixels);
    uint16_t *dst_buf = malloc((GUARD * 2 + 8 + pixels) * 2);
    uint16_t *src = src_buf + src_ofs, *dst = dst_buf + GUARD + dst_ofs;
    int dst_len = GUARD * 2 + 8 + pixels;

    assert(src_buf && dst_buf);
    for (int i = 0; i < src_ofs + pixels; i++)
        src_buf[i] = pattern(i);
    for (int i = 0; i < dst_len; i++)
        dst_buf[i] = FILL;
    bgr555_to_rgb565(dst, src, pixels);
    for (int i = 0; i < dst_len; i++) {
        int x = i - GUARD - dst_ofs;
        uint16_t want = x >= 0 && x < pixels ? rgb565(src[x]) : FILL;
        assert(dst_buf[i] == want);
    }
    free(src_buf);
    free(dst_buf);
}

int main(void)
{
    static const int lengths[] = {63, 64, 65, 127, 128, 129, 367, 368, 369, 640};
    static uint16_t src[65536], dst[65536];

    /* Every input value, including bit 15, with distinct neighbours. */
    for (int i = 0; i < 65536; i++)
        src[i] = (uint16_t)(i * 40503u);
    bgr555_to_rgb565(dst, src, 65536);
    for (int i = 0; i < 65536; i++)
        assert(dst[i] == rgb565(src[i]));

    for (int s = 0; s < 8; s++)
        for (int d = 0; d < 8; d++) {
            for (int n = 0; n <= 40; n++)
                check(s, d, n);
            for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
                check(s, d, lengths[i]);
        }
#ifdef PCSX_CSPACE_ESP_PIE
    assert(esp_pie_calls > 0);
#endif
    return 0;
}
