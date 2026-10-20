/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MDEC_RGB24_H
#define MDEC_RGB24_H

#include <stdint.h>

/* Converts a decoded macroblock to 16x16 RGB24 pixels as yuv2rgb24() in
   mdec.c does. blk holds Cr, Cb and Y1-Y4, 64 values each. Returns 0,
   leaving image unchanged, when it cannot: before a passed
   mdec_rgb24_check(), blk not 16-byte aligned, image not 4-byte aligned,
   or a value outside [-2^19, 2^19]. Uses the vector registers and SAR;
   call it from a task, not from an interrupt. */
int mdec_rgb24(const int *blk, unsigned char *image);

/* Compares mdec_rgb24() with the core's C conversion and with a model of
   its 32-bit arithmetic on test blocks in each rounding mode, and logs the
   result and cycles per block. Each task that converts runs it once, one after the other.
   mdec_rgb24() works only while every check so far has passed; returns
   that state. */
int mdec_rgb24_check(void);

/* Macroblocks converted here, and those left to the C code after the
   check passed. */
void mdec_rgb24_counts(uint32_t *fast, uint32_t *fallback);

/* The core's C conversion in color mode, from mdec.c. */
void mdec_rgb24_core(int *blk, unsigned char *image);

#endif
