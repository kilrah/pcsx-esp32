/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Pair form of unai_poly_esp_pie.S (pcsx_gpu_approx): unai_poly_4bpp_gd_esp_pie_ap and
   _k_ap take the texel of pixel 2j for pixels 2j and 2j + 1; lighting per pixel. */
#define UNAI_PIE_AP
#include "unai_poly_esp_pie.S"
