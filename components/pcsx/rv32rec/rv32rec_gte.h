/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RV32REC_GTE_H
#define RV32REC_GTE_H

#include "../core/libpcsxcore/gte.h"

/* The handler generated code calls for a GTE command, or NULL for gte.c's.
   Results and FLAG are the same as gte.c's. */
gte_handler *rv32rec_gte_handler(u32 code);
/* The same with no FLAG result (MVMVA only; FLAG must be dead), or NULL */
gte_handler *rv32rec_gte_handler_nf(u32 code);

/* Matrices (bits 0-2: rotation, light, colour) and vectors (bits 3-5: TR,
   BK, FC) found in range since the last change. CP2C 0-23 change only
   through CTC2 and state loads: generated CTC2 clears it, gte.c's CTC2
   calls rv32rec_gte_ctc2() (GTE_CTC2_HOOK, interpreter and helpers), and
   flushes clear it after resets and state loads. */
extern u32 rv32rec_gte_known;

/* GTE_CTC2_HOOK: gte.c's CTC2 wrote control register reg. */
void rv32rec_gte_ctc2(int reg);

static inline void rv32rec_gte_forget(void)
{
	rv32rec_gte_known = 0;
}

#ifdef RV32REC_STATS
/* Commands these handlers passed to gte.c, and range checks they ran */
extern u32 rv32rec_gte_slow, rv32rec_gte_checks;
#endif

#endif
