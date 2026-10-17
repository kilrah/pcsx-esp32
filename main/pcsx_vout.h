/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_VOUT_H
#define PCSX_VOUT_H

#include <stdbool.h>

/* Converts frames on the GPU thread when the board takes them. */
void pcsx_vout_init(void);
/* Called with the GPU worker idle after loading a state. */
void pcsx_vout_reset(void);
bool pcsx_vout_async(void);
/* True if frames were converted since the last call; gives the last size. */
bool pcsx_vout_frames(unsigned *width, unsigned *height);

#endif
