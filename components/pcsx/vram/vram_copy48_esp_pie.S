/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* 48-byte VRAM line write with ESP PIE (RISC-V XespV): three 128-bit loads,
   then three 128-bit stores. */

/* void vram_copy48_esp_pie(void *dst, const void *src)
   dst and src are 16-byte aligned (the vector loads and stores ignore the
   low four address bits). Reads src[0, 48) and writes dst[0, 48) only.
   Clobbers q0-q2 (caller-saved; the FreeRTOS port saves them per task).
   Calls nothing. */
	.text
	.balign 4
	.global vram_copy48_esp_pie
	.type vram_copy48_esp_pie, @function
vram_copy48_esp_pie:
	esp.vld.128.ip	q0, a1, 16
	esp.vld.128.ip	q1, a1, 16
	esp.vld.128.ip	q2, a1, 16
	esp.vst.128.ip	q0, a0, 16
	esp.vst.128.ip	q1, a0, 16
	esp.vst.128.ip	q2, a0, 16
	ret
	.size vram_copy48_esp_pie, . - vram_copy48_esp_pie
