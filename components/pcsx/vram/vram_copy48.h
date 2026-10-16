/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef VRAM_COPY48_H
#define VRAM_COPY48_H

#ifdef __cplusplus
extern "C" {
#endif

/* Copies 48 bytes; dst and src 16-byte aligned. The caller's task must stay
   on one core (the FreeRTOS port saves PIE registers lazily per core). */
void vram_copy48_esp_pie(void *dst, const void *src);

#ifdef __cplusplus
}
#endif

#endif
