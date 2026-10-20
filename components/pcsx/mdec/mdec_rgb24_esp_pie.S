/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* MDEC macroblock to RGB24 with ESP PIE (RISC-V XespV), four pixels per
   128-bit register in 32-bit lanes. See mdec_rgb24.c for the value range. */

/* int mdec_rgb24_esp_pie(unsigned char *image, const int32_t *y,
                          const int32_t *k)
   image: 768 bytes, 4-byte aligned. y: Y1-Y4, 64 values each, 16-byte
   aligned. k: R, G and B terms of the 64 chroma samples, 16-byte aligned.
   Each byte is clamp((Y * 1024 + k) >> 20, 0, 255). Returns 0 without
   writing image if a Y value is outside [-2^19, 2^19].
   Clobbers q0-q7 and SAR (caller-saved; the FreeRTOS port saves them per
   task) and uses a 144-byte stack frame. CFG is per core and not saved per
   task: the rounding mode is cleared (FLOOR) for the right shifts, and the
   configuration read at entry is written back. Calls nothing. */

/* Stack frame: three 16-byte channel rows, then 64 bytes of RGBX pixels,
   the guard lanes and CFG at entry. */
#define ROW_R 0
#define ROW_G 16
#define ROW_B 32
#define RGBX 48
#define LANES 112
#define SAVED_CFG 128
#define FRAME 144

/* CFG bits 7:4: vxrm, the rounding mode of instructions with rm = DYNAMIC */
#define CFG_VXRM 0xf0

/* PIE instructions take x8-x15 only: a0 SAR value, a1 = 0 and a2 = 255
   for saturation, a3 Y, a4 chroma terms, a5 scratch pointer. The other
   values live in t registers: t6 image, t5 Y blocks, t4 terms, t3 row. */

/* One channel of eight pixels: chroma terms at a4 + off, Y << 10 in q0, q1;
   eight result bytes to the stack at row. */
.macro channel off, row
	addi	a5, a4, \off
	esp.vld.128.ip	q2, a5, 0
	esp.orq	q3, q2, q2
	esp.vzip.32	q2, q3		/* each term for its two pixels */
	esp.vadd.s32	q2, q2, q0
	esp.vadd.s32	q3, q3, q1
	esp.vsr.s32	q2, q2
	esp.vsr.s32	q3, q3
	esp.vsat.s32	q2, q2, a1, a2
	esp.vsat.s32	q3, q3, a1, a2
	esp.vunzip.16	q2, q3		/* low halves */
	esp.vunzip.8	q2, q3		/* low bytes */
	addi	a5, sp, \row
	esp.vst.l.64.ip	q2, a5, 0
.endm

/* Eight pixels: Y at a3, chroma terms at a4, bytes at column col. */
.macro half col
	esp.vld.128.ip	q0, a3, 16
	esp.vld.128.ip	q1, a3, 16
	li	a0, 10
	esp.movx.w.sar	a0
	esp.vsl.s32	q0, q0		/* signed: vsl.32 is unsigned saturating */
	esp.vsl.s32	q1, q1
	li	a0, 20
	esp.movx.w.sar	a0
	channel	0, ROW_R + \col
	channel	256, ROW_G + \col
	channel	512, ROW_B + \col
.endm

	.text
	.balign 4
	.global mdec_rgb24_esp_pie
	.type mdec_rgb24_esp_pie, @function
mdec_rgb24_esp_pie:
	addi	sp, sp, -FRAME
	esp.movx.r.cfg	a5
	sw	a5, SAVED_CFG(sp)
	andi	a5, a5, ~CFG_VXRM
	esp.movx.w.cfg	a5
	mv	t6, a0
	mv	t5, a1
	mv	t4, a2
	/* All Y within the limit, before any store? */
	mv	a5, t5
	esp.vld.128.ip	q6, a5, 0
	esp.orq	q7, q6, q6
	li	t0, 64
3:
	esp.vld.128.ip	q0, a5, 16
	esp.vmax.s32	q6, q6, q0
	esp.vmin.s32	q7, q7, q0
	addi	t0, t0, -1
	bnez	t0, 3b
	addi	a5, sp, LANES
	esp.vst.128.ip	q6, a5, 0
	lui	t1, 0x80		/* 2^19 */
	li	a0, 0
	.irp lane, 0, 4, 8, 12
	lw	t0, \lane(a5)
	blt	t1, t0, 2f
	.endr
	esp.vst.128.ip	q7, a5, 0
	neg	t1, t1
	.irp lane, 0, 4, 8, 12
	lw	t0, \lane(a5)
	blt	t0, t1, 2f
	.endr

	li	a1, 0
	li	a2, 255
	li	t3, 0			/* row */
1:
	/* Y row: block (row / 8) * 2, line row % 8 */
	srli	t0, t3, 3
	slli	t0, t0, 9
	andi	t1, t3, 7
	slli	t1, t1, 5
	add	a3, t5, t0
	add	a3, a3, t1
	/* Chroma line row / 2 */
	srli	t0, t3, 1
	slli	t0, t0, 5
	add	a4, t4, t0
	half	0
	/* The right block and chroma samples 4-7 */
	addi	a3, a3, 256 - 32
	addi	a4, a4, 16
	half	8

	/* R, G, B bytes to RGBX words */
	mv	a5, sp
	esp.vld.128.ip	q2, a5, 16
	esp.vld.128.ip	q3, a5, 16
	esp.vld.128.ip	q4, a5, 16
	esp.zero.q	q5
	esp.vzip.8	q2, q3		/* R G pairs */
	esp.vzip.8	q4, q5		/* B 0 pairs */
	esp.vzip.16	q2, q4		/* pixels 0-3, 4-7 */
	esp.vzip.16	q3, q5		/* pixels 8-11, 12-15 */
	addi	a5, sp, RGBX
	esp.vst.128.ip	q2, a5, 16
	esp.vst.128.ip	q4, a5, 16
	esp.vst.128.ip	q3, a5, 16
	esp.vst.128.ip	q5, a5, 16

	/* Four RGBX pixels to three words */
	addi	a5, sp, RGBX
	.rept 4
	lw	t0, 0(a5)
	lw	t1, 4(a5)
	lw	t2, 8(a5)
	lw	a3, 12(a5)
	slli	a7, t1, 24
	or	a7, a7, t0
	sw	a7, 0(t6)
	srli	a7, t1, 8
	slli	t1, t2, 16
	or	a7, a7, t1
	sw	a7, 4(t6)
	srli	a7, t2, 16
	slli	t1, a3, 8
	or	a7, a7, t1
	sw	a7, 8(t6)
	addi	a5, a5, 16
	addi	t6, t6, 12
	.endr

	addi	t3, t3, 1
	li	t0, 16
	bne	t3, t0, 1b
	li	a0, 1
2:
	lw	a5, SAVED_CFG(sp)
	esp.movx.w.cfg	a5
	addi	sp, sp, FRAME
	ret
	.size mdec_rgb24_esp_pie, . - mdec_rgb24_esp_pie
