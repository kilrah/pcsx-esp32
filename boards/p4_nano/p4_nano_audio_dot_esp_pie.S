/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The dot product of the WSOLA search, eight samples per vector. */

/* int32_t audio_dot_esp_pie(const int16_t *a, const int16_t *b, unsigned n)
   a is 16-byte aligned; b is 2-byte aligned, read in aligned 16-byte blocks
   up to the one after b[n - 1]; n is a positive multiple of 16; the sum
   fits in 32 bits. CFG is per core and not saved per task: the rounding
   mode and mis_ld are cleared (FLOOR; force-aligned loads, which
   esp.ld.128.usar.ip and esp.src.q need) and the configuration read at
   entry is written back. */

/* CFG bits 7:4: vxrm, the rounding mode of instructions with rm = DYNAMIC;
   bit 1: mis_ld */
#define CFG_CLEAR	0xf2
	.text
	.balign 4
	.global audio_dot_esp_pie
	.type audio_dot_esp_pie, @function
audio_dot_esp_pie:
	esp.movx.r.cfg	a5
	andi	a4, a5, ~CFG_CLEAR
	esp.movx.w.cfg	a4
	esp.zero.xacc
	srli	a2, a2, 4		/* pairs of vectors */
	esp.ld.128.usar.ip	q1, a1, 16	/* SAR_BYTE: the offset of b */
1:
	esp.ld.128.usar.ip	q2, a1, 16
	esp.vld.128.ip	q0, a0, 16
	esp.src.q	q3, q1, q2		/* b[0-7] of this vector */
	esp.vmulas.s16.xacc	q0, q3
	esp.ld.128.usar.ip	q1, a1, 16
	esp.vld.128.ip	q0, a0, 16
	esp.src.q	q3, q2, q1
	esp.vmulas.s16.xacc	q0, q3
	addi	a2, a2, -1
	bnez	a2, 1b
	li	a3, 0
	esp.srs.s.xacc	a0, a3
	esp.movx.w.cfg	a5
	ret
	.size audio_dot_esp_pie, . - audio_dot_esp_pie
