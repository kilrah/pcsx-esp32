/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PROFILE_CALLS_H
#define PCSX_PROFILE_CALLS_H

#include "sdkconfig.h"

/* Calls of wrapped functions by call site in PC sample ranges; see
   pcsx_profile_calls.c. All calls come from the frontend task. */
#if CONFIG_PCSX_PROFILE_CALLS
/* Clears the counts and starts counting for range. */
void pcsx_profile_calls_begin(unsigned range);
void pcsx_profile_calls_end(void);
/* Logs the counts with tag before each line if they belong to range. */
void pcsx_profile_calls_log(const char *tag, unsigned range);
#else
static inline void pcsx_profile_calls_begin(unsigned range) { (void)range; }
static inline void pcsx_profile_calls_end(void) {}
static inline void pcsx_profile_calls_log(const char *tag, unsigned range)
{
    (void)tag;
    (void)range;
}
#endif

#endif
