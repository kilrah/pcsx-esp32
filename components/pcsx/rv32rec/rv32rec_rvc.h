/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RV32REC_RVC_H
#define RV32REC_RVC_H

#include <stdint.h>

/* The 32-bit instruction a 16-bit RVC (C, Zcb) one stands for, or 0 for a reserved or
   unhandled encoding. */
uint32_t rv32rec_rvc_expand(uint16_t c);

/* The 16-bit form of a 32-bit instruction, or 0. Integer forms only. */
uint16_t rv32rec_rvc_compress(uint32_t w);

#endif
