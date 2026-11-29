/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_VRAM_H
#define PCSX_VRAM_H

/* Halfwords from one VRAM row to the next in memory: 1024 and one 64-byte
   cache line, so that frame buffer and texture rows spread over all cache
   sets. The same as the core's PCSX_VRAM_STRIDE, which
   components/pcsx/CMakeLists.txt sets; host tests of the core's plain rows
   set PCSX_VRAM_STRIDE=1024. The logical VRAM is 1024 x 512. */
#ifdef PCSX_VRAM_STRIDE
#define PCSX_VRAM_ROW PCSX_VRAM_STRIDE
#else
#define PCSX_VRAM_ROW 1056
#endif
#define PCSX_VRAM_BYTES (PCSX_VRAM_ROW * 512 * 2)

#endif
