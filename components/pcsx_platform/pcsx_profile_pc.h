/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PROFILE_PC_H
#define PCSX_PROFILE_PC_H

#include "sdkconfig.h"

/* Program counter samples in frame ranges; see pcsx_profile_pc.c. All calls
   come from the frontend task. */
#if CONFIG_PCSX_PROFILE_PC
/* Prepares tables for ranges and the sampling timers. On failure, sampling
   stays off and a warning is logged. */
void pcsx_profile_pc_init(unsigned ranges);
/* Clears the range's tables and starts sampling into them. */
void pcsx_profile_pc_begin(unsigned range);
void pcsx_profile_pc_end(void);
/* Logs the range's samples with tag before each line. */
void pcsx_profile_pc_log(const char *tag, unsigned range);
#else
static inline void pcsx_profile_pc_init(unsigned ranges) { (void)ranges; }
static inline void pcsx_profile_pc_begin(unsigned range) { (void)range; }
static inline void pcsx_profile_pc_end(void) {}
static inline void pcsx_profile_pc_log(const char *tag, unsigned range)
{
    (void)tag;
    (void)range;
}
#endif

#endif
