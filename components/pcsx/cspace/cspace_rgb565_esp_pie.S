/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* BGR555 to RGB565 with ESP PIE (RISC-V XespV), eight pixels per 128-bit
   register.
   ESP.VSLD.16 saturates left shifts, so red is masked and shifted in
   32-bit lanes by SAR instead. */

	.section .rodata.bgr555_to_rgb565_esp_pie, "a"
	.balign 16
consts:
	.rept 8
	.hword -10		/* ESP.VSLD.16 shift right 10 */
	.endr
	.rept 8
	.hword 0x001f
	.endr
	.rept 8
	.hword 0x03e0
	.endr

/* void bgr555_to_rgb565_esp_pie(void *dst, const void *src, int pixels)
   dst and src are 16-byte aligned; pixels is a positive multiple of 8. */
	.text
	.balign 4
	.global bgr555_to_rgb565_esp_pie
	.type bgr555_to_rgb565_esp_pie, @function
bgr555_to_rgb565_esp_pie:
	la	a3, consts
	esp.vld.128.ip	q5, a3, 16
	esp.vld.128.ip	q6, a3, 16
	esp.vld.128.ip	q7, a3, 16
	li	a3, 11
	esp.movx.w.sar	a3
1:
	esp.vld.128.ip	q0, a1, 16
	esp.andq	q1, q0, q6
	esp.vsld.16	q2, q0, q5
	esp.vsl.32	q1, q1
	esp.andq	q0, q0, q7
	esp.andq	q2, q2, q6
	esp.vadd.u16	q0, q0, q0
	esp.orq	q1, q1, q2
	esp.orq	q0, q0, q1
	addi	a2, a2, -8
	esp.vst.128.ip	q0, a0, 16
	bnez	a2, 1b
	ret
	.size bgr555_to_rgb565_esp_pie, . - bgr555_to_rgb565_esp_pie
