/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Macroblocks of one MDEC output DMA on two cores; see mdec_split.h. */

#include "mdec_split.h"

#include <stddef.h>

#include "mdec_run.h"
#include "sdkconfig.h"

/* One DMA writes at most 2 MiB: 4096 RGB15 macroblocks */
#ifndef MDEC_SPLIT_MAX
#define MDEC_SPLIT_MAX 4096
#endif
/* RGB24 vector output uses word stores; each task writes only its own
   macroblocks. */
#define OUTPUT_ALIGN 4

/* In PSRAM (pcsx_memory.lf); read once per macroblock */
static const uint16_t *starts[MDEC_SPLIT_MAX + 1];

/* In internal RAM: the atomic index */
static struct
{
    uint8_t *image;
    int count, block;
    /* Next macroblock to take; shared by both tasks */
    int next;
    int worker_blocks;
} split;

static struct mdec_split_stats stats;

/* Decodes macroblocks until none is left; returns how many. */
static int take(void)
{
    int n = 0, i;

    while ((i = __atomic_fetch_add(&split.next, 1, __ATOMIC_RELAXED)) < split.count)
    {
        mdec_split_block(starts[i], split.image + (size_t)i * split.block);
        n++;
    }
    return n;
}

static void worker_part(void *unused)
{
    split.worker_blocks = take();
}

static enum mdec_split_reason check(const uint16_t *rl, uint8_t *image, int count, int block)
{
    uintptr_t out, out_end, in, in_end;

    if (count < CONFIG_PCSX_MDEC_SPLIT_MIN)
        return MDEC_SPLIT_SMALL;
    if (!mdec_run_can_fork())
        return MDEC_SPLIT_CORE;
    if ((uintptr_t)image % OUTPUT_ALIGN)
        return MDEC_SPLIT_ALIGN;
    if (count > MDEC_SPLIT_MAX)
        return MDEC_SPLIT_SIZE;
    if (!mdec_split_scan(rl, count, starts))
        return MDEC_SPLIT_SCAN;
    /* In order, a macroblock could read data that an earlier one wrote. */
    out = (uintptr_t)image;
    out_end = out + (size_t)count * block;
    in = (uintptr_t)starts[0];
    in_end = (uintptr_t)starts[count];
    if (out < in_end && in < out_end)
        return MDEC_SPLIT_OVERLAP;
    return MDEC_SPLIT_DONE;
}

int mdec_split(const uint16_t **rl, uint8_t *image, int count, int block)
{
    enum mdec_split_reason reason;
    int caller_blocks;

    if (count <= 0)
        return 0;
    reason = check(*rl, image, count, block);
    stats.calls[reason]++;
    if (reason != MDEC_SPLIT_DONE)
        return 0;
    split.image = image;
    split.count = count;
    split.block = block;
    split.next = 0;
    split.worker_blocks = 0;
    mdec_run_fork(worker_part, NULL);
    caller_blocks = take();
    mdec_run_join();
    stats.caller_blocks += caller_blocks;
    stats.worker_blocks += split.worker_blocks;
    *rl = starts[count];
    return count;
}

void mdec_split_stats(struct mdec_split_stats *out)
{
    *out = stats;
}

void mdec_split_reset(void)
{
    stats = (struct mdec_split_stats){0};
}
