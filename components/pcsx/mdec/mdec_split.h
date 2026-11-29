/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MDEC_SPLIT_H
#define MDEC_SPLIT_H

#include <stdint.h>

/* With CONFIG_PCSX_MDEC_RUN_SPLIT: the full macroblocks of one MDEC output
   DMA are decoded by the emulator task and the worker on CPU1 at the same
   time.
   - The emulator task scans the run-level data for the start of each
     macroblock, checks the conditions, then both take macroblocks from a
     shared index. Each writes only its macroblocks' output.
   - Conditions, checked before any macroblock is written: enough
     macroblocks (MDEC_SPLIT_MIN), a worker on another core, word-aligned
     output, the scan within guest RAM and the start table, and no overlap
     between the output and the run-level data. Else the core decodes them in order.
   - After the fork the call always ends with the join: no fallback, and no
     macroblock is decoded twice.
   - During the split both tasks only read the MDEC state, the tables and
     Config; the emulator task updates the run-level pointer after the
     join. */

/* Fewest full macroblocks in a split DMA */
#define MDEC_SPLIT_MIN 4

enum mdec_split_reason
{
    MDEC_SPLIT_DONE,
    MDEC_SPLIT_SMALL,
    MDEC_SPLIT_CORE,
    MDEC_SPLIT_ALIGN,
    MDEC_SPLIT_SIZE,
    MDEC_SPLIT_SCAN,
    MDEC_SPLIT_OVERLAP,
    MDEC_SPLIT_REASONS
};

struct mdec_split_stats
{
    /* DMA calls by result: split or the reason for the ordered path */
    uint32_t calls[MDEC_SPLIT_REASONS];
    /* Macroblocks decoded in split calls by each task */
    uint32_t caller_blocks, worker_blocks;
};

/* Called by the core for count full macroblocks of block bytes each from
   *rl into image. Returns count after decoding them and moving *rl past
   them, or 0 without writing anything. */
int mdec_split(const uint16_t **rl, uint8_t *image, int count, int block);

void mdec_split_stats(struct mdec_split_stats *stats);
void mdec_split_reset(void);

/* From mdec.c: the start of each of count macroblocks from rl and the end
   of the last in start[0..count], read as the decoder reads them; 0 if a
   read would leave guest RAM. */
int mdec_split_scan(const uint16_t *rl, int count, const uint16_t **start);
/* From mdec.c: decodes the macroblock at rl into image as the DMA does. */
void mdec_split_block(const uint16_t *rl, uint8_t *image);

#endif
