/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_CORE_TIME_H
#define PCSX_CORE_TIME_H

#include <stdint.h>

/* Hooks plugin/video callbacks and clears loading time after each game load. */
void pcsx_core_time_hook(void);
/* Records the units of one frame. core_us excludes board I/O. */
void pcsx_core_time_frame(uint32_t core_us);

#endif
