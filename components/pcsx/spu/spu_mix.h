/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SPU_MIX_H
#define SPU_MIX_H

/* Adds signed 16-bit samples to stereo sums, scaled by lv/rv and shifted by 14.
   Returns 0 without writing unless the boot check passed, both buffers are
   16-byte aligned, count is a positive multiple of 8, and volumes are 0-0x3fff.
   Uses vector registers and SAR; call from a task, not an interrupt. */
int spu_mix(int *sum, const int *src, int count, int lv, int rv);

/* Checks vector mixing against C in each rounding mode and logs the result.
   Returns whether PIE is enabled. Allocation failure skips this check; a
   mismatch keeps PIE disabled. */
int spu_mix_check(void);

#endif
