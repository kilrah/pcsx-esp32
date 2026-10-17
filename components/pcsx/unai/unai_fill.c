/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "unai_fill.h"

bool (*unai_fill)(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step);
