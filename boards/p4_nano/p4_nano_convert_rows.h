/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Buffers mounted for one BitScrambler conversion; no ESP dependencies
   (host test). */

#ifndef P4_NANO_CONVERT_ROWS_H
#define P4_NANO_CONVERT_ROWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bytes per link item at buffer alignment 1 (gdma_link) */
#define CONVERT_ITEM_MAX 4095

struct convert_buffer
{
    uintptr_t start;
    size_t length;
};

/* TX: one buffer per VRAM row; rows wrap at the end of VRAM. Returns h. */
static inline int convert_tx_buffers(struct convert_buffer *out, uintptr_t vram,
        unsigned vram_bytes, unsigned offset, unsigned stride, size_t row_bytes, int h)
{
    for (int y = 0; y < h; y++)
        out[y] = (struct convert_buffer){vram + (offset + (size_t)y * stride) % vram_bytes,
            row_bytes};
    return h;
}

/* RX: one buffer per output row, or one buffer for all rows when range is
   set and the rows touch (pitch equals the row bytes), so no byte between
   rows is written. Returns the buffer count. */
static inline int convert_rx_buffers(struct convert_buffer *out, uintptr_t dst, size_t pitch,
        size_t row_bytes, int h, bool range)
{
    if (range && pitch == row_bytes)
    {
        out[0] = (struct convert_buffer){dst, row_bytes * h};
        return 1;
    }
    for (int y = 0; y < h; y++)
        out[y] = (struct convert_buffer){dst + (size_t)y * pitch, row_bytes};
    return h;
}

/* Link items the buffers take once split into CONVERT_ITEM_MAX pieces */
static inline unsigned convert_items(const struct convert_buffer *b, int n)
{
    unsigned items = 0;

    for (int i = 0; i < n; i++)
        items += (b[i].length + CONVERT_ITEM_MAX - 1) / CONVERT_ITEM_MAX;
    return items;
}

#endif
