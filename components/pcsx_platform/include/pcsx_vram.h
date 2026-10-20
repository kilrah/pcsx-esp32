/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_VRAM_H
#define PCSX_VRAM_H

#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

/* Halfwords from one VRAM row to the next in memory (the core's
   PCSX_VRAM_STRIDE, set by components/pcsx/CMakeLists.txt). The logical VRAM
   is 1024 x 512. */
#if CONFIG_PCSX_VRAM_PAD
#define PCSX_VRAM_ROW 1056
#else
#define PCSX_VRAM_ROW 1024
#endif
#define PCSX_VRAM_BYTES (PCSX_VRAM_ROW * 512 * 2)

#endif
