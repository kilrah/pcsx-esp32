/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Pair form of unai_poly_esp_pie.S with lighting per pair (pcsx_gpu_approx
   and pcsx_gpu_approx_light): unai_poly_4bpp_gd_esp_pie_a2 and _k_a2 draw
   passes of 16 pixels; pixel 2j + 1 is a copy of pixel 2j. */
#define UNAI_PIE_A2
#include "unai_poly_esp_pie.S"
