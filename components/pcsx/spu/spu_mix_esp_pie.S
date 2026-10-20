/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Mix eight signed 16-bit samples per pass: scale, interleave, widen,
   then add to the 32-bit stereo sums. */

/* void spu_mix_esp_pie(int *sum, const int *src, int count, int lv, int rv)
   sum and src are 16-byte aligned; count is a positive multiple of 8; src
   values are in the 16-bit range; lv and rv are 0-0x3fff. CFG is per core
   and not saved per task: the rounding mode is cleared (FLOOR) for the
   scaled products, and the configuration read at entry is written back. */

/* CFG bits 7:4: vxrm, the rounding mode of instructions with rm = DYNAMIC */
#define CFG_VXRM	0xf0
	.text
	.balign 4
	.global spu_mix_esp_pie
	.type spu_mix_esp_pie, @function
spu_mix_esp_pie:
	addi	sp, sp, -16
	esp.movx.r.cfg	a5
	sw	a5, 4(sp)
	andi	a5, a5, ~CFG_VXRM
	esp.movx.w.cfg	a5
	sh	a3, 0(sp)
	sh	a4, 2(sp)
	mv	a5, sp
	esp.vldbc.16.ip	q6, a5, 0
	addi	a5, a5, 2
	esp.vldbc.16.ip	q7, a5, 0
	li	a5, 14
	esp.movx.w.sar	a5
	mv	a5, a0		/* stores follow the loads of sum */
1:
	esp.vld.128.ip	q0, a1, 16
	esp.vld.128.ip	q1, a1, 16
	esp.vunzip.16	q0, q1		/* q0: samples 0-7 */
	esp.vmul.s16	q2, q0, q6	/* left */
	esp.vmul.s16	q3, q0, q7	/* right */
	esp.vzip.16	q2, q3		/* L0 R0 .. L3 R3 | L4 R4 .. L7 R7 */
	esp.vext.s16	q0, q1, q2
	esp.vext.s16	q2, q4, q3
	esp.vld.128.ip	q3, a0, 16
	esp.vld.128.ip	q5, a0, 16
	esp.vadd.s32	q0, q0, q3
	esp.vadd.s32	q1, q1, q5
	esp.vst.128.ip	q0, a5, 16
	esp.vst.128.ip	q1, a5, 16
	esp.vld.128.ip	q3, a0, 16
	esp.vld.128.ip	q5, a0, 16
	esp.vadd.s32	q2, q2, q3
	esp.vadd.s32	q4, q4, q5
	esp.vst.128.ip	q2, a5, 16
	esp.vst.128.ip	q4, a5, 16
	addi	a2, a2, -8
	bnez	a2, 1b
	lw	a5, 4(sp)
	esp.movx.w.cfg	a5
	addi	sp, sp, 16
	ret
	.size spu_mix_esp_pie, . - spu_mix_esp_pie
