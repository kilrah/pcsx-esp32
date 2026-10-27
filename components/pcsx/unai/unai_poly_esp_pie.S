/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* first in iram0_text, ahead of code whose size changes often */
#ifdef UNAI_ROWS_IL
#define UNAI_HOT_TEXT .text
#else
#define UNAI_HOT_TEXT .section .iram1.unai_poly_esp_pie, "ax", @progbits
#endif


/* 4 bpp spans with dithered Gouraud lighting with ESP PIE (RISC-V XespV),
   eight pixels per pass in 16-bit lanes. See unai_poly.c for the layout of
   the state and the value ranges. */

/* unsigned unai_poly_4bpp_gd_esp_pie(uint16_t *dst, unsigned groups,
                                      struct gd_pie *st)
   dst: 4-byte aligned. st: 16-byte aligned. Draws up to groups passes of
   eight pixels and returns the passes drawn; it stops before a pass with a
   transparent texel. Clobbers q0-q7 and SAR (caller-saved; the FreeRTOS
   port saves them per task). CFG is per core and not saved per task: the
   pass clears its rounding mode (FLOOR) for the right shifts and writes the
   configuration read at entry back on return. Saves s0, s1, s3, s4 and
   s8-s11 (and s2 with padded VRAM rows). Calls nothing. A full pass
   before the last full pass may read the texels of the next full pass
   before it stores its own, so the caller checks that the pixels from dst
   hold no CLUT entry and no texel of the window.

   unsigned unai_poly_4bpp_gd_esp_pie_k(uint16_t *dst, unsigned groups,
                                        struct gd_pie *st, unsigned k)
   The same with k (a3) in 3..8: the last pass draws k pixels when k <= 7,
   all passes are full when k = 8. Returns the pixels drawn; a last pass
   with a transparent texel among its k pixels is not drawn. The pixels
   past k read no texel and are not stored. */

/* Byte offsets in struct gd_pie: 18 vector rows in the order of use, the
   rows 0x1f, 0xff and -8, the lights (stepped in place), the scalars. */
#define ST_CONST	(18 * 16)
#define ST_LIGHTS	(21 * 16)
#define ST_TBA		(24 * 16)
#define ST_CBA		(ST_TBA + 4)
#define ST_U		(ST_TBA + 8)
#define ST_V		(ST_TBA + 12)
#define ST_UINC		(ST_TBA + 16)
#define ST_VINC		(ST_TBA + 20)
#define ST_UMASK	(ST_TBA + 24)
#define ST_VMASK	(ST_TBA + 28)

/* CFG bits 7:4: vxrm, the rounding mode of instructions with rm = DYNAMIC */
#define CFG_VXRM	0xf0

/* Registers of the PIE instructions: a0 dst, a2 st, a3 row pointer, a4 and
   a5 scratch, s0 0 and s1 0x7fff (clamp). The texel loop uses t0 u, t1 v,
   t2 u step, t3 v step, t4 u mask, t5 v mask, t6 texture base, a6 CLUT, a7
   passes drawn. */

/* CLUT color of the next pixel to reg (a3 or a4); leaves on a transparent
   texel. */
.macro texel reg
	srli	a4, t0, 11
	and	a4, a4, t4
	and	a5, t1, t5
#ifdef PCSX_VRAM_STRIDE
	/* texel row in VRAM rows of 1056 halfwords: v + v / 32 */
	srli	s2, a5, 5
	add	a5, a5, s2
#endif
	add	a4, a4, t6
	add	a4, a4, a5
	lbu	a4, 0(a4)
	srli	a5, t0, 8
	andi	a5, a5, 4
	srl	a4, a4, a5
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	\reg, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	beqz	\reg, 9f
.endm

/* Pixels 2j and 2j + 1 to 32-bit lane j of q0 */
.macro pair j
	texel	a3
	texel	a4
	slli	a4, a4, 16
	or	a3, a3, a4
	esp.movi.32.q	q0, a3, \j
.endm

/* One component into q3: field of q0 (shift row first if shift), light
   from memory at a5 (stepped and stored back), times, dither, clamp at 0,
   >> 7 and the left shift row if shift. Independent work sits between
   dependent instructions. Rows: [shift], step +, step -, dither, -7,
   [left shift]. */
.macro component shift
	esp.vld.128.ip	q4, a5, 0
.if \shift
	esp.vld.128.ip	q2, a3, 16
	esp.vsld.16	q3, q0, q2
	esp.vsld.16	q2, q4, q7
	esp.andq	q3, q3, q5
.else
	esp.vsld.16	q2, q4, q7
	esp.andq	q3, q0, q5
.endif
	esp.andq	q2, q2, q6
	esp.vmul.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vadd.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vsub.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vst.128.ip	q4, a5, 16
	esp.vadd.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vsat.s16	q3, q3, s0, s1
	esp.vsld.16	q3, q3, q2
.if \shift
	esp.vld.128.ip	q2, a3, 16
	esp.vsld.16	q3, q3, q2
.endif
.endm

/* Texel of lane n of the partial pass to reg, or 1 (any opaque value; not
   stored) when n >= k. */
.macro texel_k reg, n
	lw	a5, 16(sp)
	li	a4, \n
	bltu	a4, a5, 1f
	li	\reg, 1
	j	2f
1:	texel	\reg
2:
.endm

/* The lighting of the eight pixels in q0 to q1 (st at a2) */
.macro light8
	mv	a3, a2
	addi	a5, a2, ST_LIGHTS
	component 0
	esp.orq	q1, q3, q3		/* red */
	component 5
	esp.orq	q1, q1, q3		/* green */
	component 10
	esp.vld.128.ip	q2, a3, 16	/* 0x8000 */
	esp.orq	q1, q1, q3		/* blue */
	esp.andq	q3, q0, q2
	esp.vld.128.ip	q2, a3, 16	/* mask bit */
	esp.orq	q1, q1, q3
	esp.orq	q1, q1, q2
.endm

	UNAI_HOT_TEXT
	.balign 4
	.global unai_poly_4bpp_gd_esp_pie
	.type unai_poly_4bpp_gd_esp_pie, @function
unai_poly_4bpp_gd_esp_pie:
	li	a3, 0
	.global unai_poly_4bpp_gd_esp_pie_k
unai_poly_4bpp_gd_esp_pie_k:
	li	a7, 0
	beqz	a1, 7f
	addi	sp, sp, -48
	sw	s0, 0(sp)
	sw	s1, 4(sp)
	sw	a3, 16(sp)
	sw	s3, 20(sp)
	sw	s4, 24(sp)
	sw	s8, 28(sp)
	sw	s9, 32(sp)
	sw	s10, 36(sp)
	sw	s11, 40(sp)
#ifdef PCSX_VRAM_STRIDE
	sw	s2, 12(sp)
#endif
	esp.movx.r.cfg	a4
	sw	a4, 8(sp)
	andi	a4, a4, ~CFG_VXRM
	esp.movx.w.cfg	a4
	li	s0, 0
	li	s1, 0x7fff
	li	a4, 0
	esp.movx.w.sar	a4
	addi	a3, a2, ST_CONST
	esp.vld.128.ip	q5, a3, 16	/* 0x1f */
	esp.vld.128.ip	q6, a3, 16	/* 0xff */
	esp.vld.128.ip	q7, a3, 16	/* -8 */
	lw	t6, ST_TBA(a2)
	lw	a6, ST_CBA(a2)
	lw	t0, ST_U(a2)
	lw	t1, ST_V(a2)
	lw	t2, ST_UINC(a2)
	lw	t3, ST_VINC(a2)
	lw	t4, ST_UMASK(a2)
	lw	t5, ST_VMASK(a2)
	/* a partial last pass (3 <= k <= 7) is not one of the full passes */
	lw	a4, 16(sp)
	addi	a4, a4, -3
	li	a5, 5
	bgeu	a4, a5, 3f
	addi	a1, a1, -1
3:	beqz	a1, 4f
	pair	0
	pair	1
	pair	2
	pair	3
	addi	a1, a1, -1
	beqz	a1, 2f
1:	/* this pass's lighting with the next pass's texels (s8-s11; a
	   transparent one leaves s3 zero), then this pass's stores */
	mv	a3, a2
	addi	a5, a2, ST_LIGHTS
	esp.vld.128.ip	q4, a5, 0
	srli	a4, t0, 11
	esp.vsld.16	q2, q4, q7
	esp.andq	q3, q0, q5
	esp.andq	q2, q2, q6
	esp.vmul.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	and	a4, a4, t4
	esp.vadd.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	and	s4, t1, t5
	esp.vsub.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vst.128.ip	q4, a5, 16
	esp.vadd.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vsat.s16	q3, q3, s0, s1
	esp.vsld.16	q3, q3, q2
	esp.orq	q1, q3, q3
	esp.vld.128.ip	q4, a5, 0
	esp.vld.128.ip	q2, a3, 16
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
	esp.vsld.16	q3, q0, q2
	esp.vsld.16	q2, q4, q7
	esp.andq	q3, q3, q5
	esp.andq	q2, q2, q6
	esp.vmul.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	esp.vadd.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	add	a4, a4, t6
	esp.vsub.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vst.128.ip	q4, a5, 16
	esp.vadd.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vsat.s16	q3, q3, s0, s1
	esp.vsld.16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	add	a4, a4, s4
	esp.vsld.16	q3, q3, q2
	esp.orq	q1, q1, q3
	esp.vld.128.ip	q4, a5, 0
	esp.vld.128.ip	q2, a3, 16
	lbu	a4, 0(a4)
	esp.vsld.16	q3, q0, q2
	esp.vsld.16	q2, q4, q7
	esp.andq	q3, q3, q5
	esp.andq	q2, q2, q6
	esp.vmul.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	srli	s4, t0, 8
	esp.vadd.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	andi	s4, s4, 4
	esp.vsub.u16	q4, q4, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vst.128.ip	q4, a5, 16
	esp.vadd.s16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	esp.vsat.s16	q3, q3, s0, s1
	esp.vsld.16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	srl	a4, a4, s4
	esp.vsld.16	q3, q3, q2
	esp.vld.128.ip	q2, a3, 16
	esp.orq	q1, q1, q3
	esp.andq	q3, q0, q2
	esp.vld.128.ip	q2, a3, 16
	esp.orq	q1, q1, q3
	esp.orq	q1, q1, q2
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	s8, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	mv	s3, s8
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	a4, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, a4
	slli	a4, a4, 16
	or	s8, s8, a4
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	s9, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, s9
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	a4, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, a4
	slli	a4, a4, 16
	or	s9, s9, a4
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	s10, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, s10
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	a4, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, a4
	slli	a4, a4, 16
	or	s10, s10, a4
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	s11, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, s11
	srli	a4, t0, 11
	and	a4, a4, t4
	and	s4, t1, t5
#ifdef PCSX_VRAM_STRIDE
	srli	s2, s4, 5
#endif
#ifdef PCSX_VRAM_STRIDE
	add	s4, s4, s2
#endif
	add	a4, a4, t6
	add	a4, a4, s4
	lbu	a4, 0(a4)
	srli	s4, t0, 8
	andi	s4, s4, 4
	srl	a4, a4, s4
	andi	a4, a4, 15
	sh1add	a4, a4, a6
	lhu	a4, 0(a4)
	add	t0, t0, t2
	add	t1, t1, t3
	minu	s3, s3, a4
	slli	a4, a4, 16
	or	s11, s11, a4
	esp.movi.32.a	q1, a4, 0
	esp.movi.32.a	q1, a5, 1
	sw	a4, 0(a0)
	esp.movi.32.a	q1, a4, 2
	sw	a5, 4(a0)
	esp.movi.32.a	q1, a5, 3
	sw	a4, 8(a0)
	esp.movi.32.q	q0, s8, 0
	sw	a5, 12(a0)
	esp.movi.32.q	q0, s9, 1
	esp.movi.32.q	q0, s10, 2
	esp.movi.32.q	q0, s11, 3
	addi	a0, a0, 16
	addi	a7, a7, 1
	beqz	s3, 9f			/* the next pass is not drawn */
	bne	a7, a1, 1b
2:	/* the last full pass */
	light8
	/* two registers in turn: no store waits for its move */
	esp.movi.32.a	q1, a4, 0
	esp.movi.32.a	q1, a5, 1
	sw	a4, 0(a0)
	esp.movi.32.a	q1, a4, 2
	sw	a5, 4(a0)
	esp.movi.32.a	q1, a5, 3
	sw	a4, 8(a0)
	addi	a7, a7, 1
	sw	a5, 12(a0)
	addi	a0, a0, 16
4:	/* the partial pass: k pixels, stores of those only */
	lw	a4, 16(sp)
	addi	a4, a4, -3
	li	a5, 5
	bgeu	a4, a5, 8f
	texel	a3
	texel	a4
	slli	a4, a4, 16
	or	a3, a3, a4
	esp.movi.32.q	q0, a3, 0
	texel	a3
	texel_k	a4, 3
	slli	a4, a4, 16
	or	a3, a3, a4
	esp.movi.32.q	q0, a3, 1
	texel_k	a3, 4
	texel_k	a4, 5
	slli	a4, a4, 16
	or	a3, a3, a4
	esp.movi.32.q	q0, a3, 2
	texel_k	a3, 6
	li	a4, 1
	slli	a4, a4, 16
	or	a3, a3, a4
	esp.movi.32.q	q0, a3, 3
	light8
	lw	a5, 16(sp)
	esp.movi.32.a	q1, a4, 0
	sw	a4, 0(a0)
	esp.movi.32.a	q1, a4, 1
	li	a3, 4
	bltu	a5, a3, 5f		/* k = 3: pixel 2 alone */
	sw	a4, 4(a0)
	esp.movi.32.a	q1, a4, 2
	li	a3, 6
	bltu	a5, a3, 6f		/* k = 4, 5 */
	sw	a4, 8(a0)
	beq	a5, a3, 10f		/* k = 6 */
	esp.movi.32.a	q1, a4, 3	/* k = 7: pixel 6 alone */
	sh	a4, 12(a0)
	j	10f
5:	sh	a4, 4(a0)
	j	10f
6:	li	a3, 5
	bne	a5, a3, 10f		/* k = 4 */
	sh	a4, 8(a0)		/* k = 5: pixel 4 alone */
10:	/* pixels drawn: 8 per full pass and k */
	slli	a7, a7, 3
	add	a7, a7, a5
	j	11f
8:
9:	/* transparent texel: this pass stays to the C loop */
	lw	a4, 16(sp)
	beqz	a4, 11f			/* unai_poly_4bpp_gd_esp_pie(): passes */
	slli	a7, a7, 3
11:	lw	a4, 8(sp)
	esp.movx.w.cfg	a4
	lw	s0, 0(sp)
	lw	s1, 4(sp)
#ifdef PCSX_VRAM_STRIDE
	lw	s2, 12(sp)
#endif
	lw	s3, 20(sp)
	lw	s4, 24(sp)
	lw	s8, 28(sp)
	lw	s9, 32(sp)
	lw	s10, 36(sp)
	lw	s11, 40(sp)
	addi	sp, sp, 48
7:
	mv	a0, a7
	ret
	.size unai_poly_4bpp_gd_esp_pie, . - unai_poly_4bpp_gd_esp_pie

/* Eight pixels of the pass into q4 from q0-q3 and q7, with the rows at a4
   (a4 advances past the shift and mask rows) */
.macro gpass
	esp.vld.128.ip	q6, a4, 16	/* -11 */
	esp.vadd.s16	q4, q0, q3
	esp.vadd.s16	q5, q1, q3
	esp.vsld.16	q4, q4, q6
	esp.vld.128.ip	q6, a4, 16	/* 0x1f */
	esp.andq	q4, q4, q6
	esp.vld.128.ip	q6, a4, 16	/* -6 */
	esp.vsld.16	q5, q5, q6
	esp.vld.128.ip	q6, a4, 16	/* 0x3e0 */
	esp.andq	q5, q5, q6
	esp.orq	q4, q4, q5
	esp.vadd.s16	q5, q2, q3
	esp.vld.128.ip	q6, a4, 16	/* -1 */
	esp.vsld.16	q5, q5, q6
	esp.vld.128.ip	q6, a4, 16	/* 0x7c00 */
	esp.andq	q5, q5, q6
	esp.orq	q4, q4, q5
	esp.xorq	q4, q4, q7
.endm

/* void unai_poly_gouraud_d_esp_pie(uint16_t *dst, unsigned groups,
                                    const struct gouraud_pie *st, unsigned rest)
   Untextured Gouraud spans with dithering as unai_poly_gouraud_d() draws
   them: groups passes of eight pixels, then rest (0..7) pixels. dst:
   4-byte aligned; groups > 0. st: 16-byte aligned; see unai_poly.c for
   the rows. Lanes hold r, g and b minus 0x8000, so the saturating adds
   never saturate; each component is shifted to its field and masked, which
   leaves the top bit of the field flipped whether the shift is arithmetic
   or logical, and one XOR undoes the flips and sets the mask bit. Clobbers
   q0-q7; CFG as unai_poly_4bpp_gd_esp_pie(). Calls nothing. */
	.balign 4
	.global unai_poly_gouraud_d_esp_pie
	.type unai_poly_gouraud_d_esp_pie, @function
unai_poly_gouraud_d_esp_pie:
	mv	t0, a3
	esp.movx.r.cfg	a5
	andi	a4, a5, ~CFG_VXRM
	esp.movx.w.cfg	a4
	mv	a3, a2
	mv	a2, a5
	esp.vld.128.ip	q0, a3, 16	/* r */
	esp.vld.128.ip	q1, a3, 16	/* g */
	esp.vld.128.ip	q2, a3, 16	/* b */
	esp.vld.128.ip	q3, a3, 16	/* dither */
	esp.vld.128.ip	q7, a3, 16	/* 0x4210 | mask */
1:
	mv	a4, a3
	gpass
	esp.vld.128.ip	q6, a4, 16	/* r step */
	esp.movi.32.a	q4, a5, 0
	sw	a5, 0(a0)
	esp.vadd.s16	q0, q0, q6
	esp.vld.128.ip	q6, a4, 16	/* g step */
	esp.movi.32.a	q4, a5, 1
	sw	a5, 4(a0)
	esp.vadd.s16	q1, q1, q6
	esp.vld.128.ip	q6, a4, 16	/* b step */
	esp.movi.32.a	q4, a5, 2
	sw	a5, 8(a0)
	esp.vadd.s16	q2, q2, q6
	esp.movi.32.a	q4, a5, 3
	sw	a5, 12(a0)
	addi	a0, a0, 16
	addi	a1, a1, -1
	bnez	a1, 1b
	beqz	t0, 9f
	/* the rest: one more pass, stored up to its last pixel */
	mv	a4, a3
	gpass
	li	t1, 1
	esp.movi.32.a	q4, a5, 0
	beq	t0, t1, 8f
	sw	a5, 0(a0)
	addi	a0, a0, 4
	li	t1, 3
	esp.movi.32.a	q4, a5, 1
	bltu	t0, t1, 9f
	beq	t0, t1, 8f
	sw	a5, 0(a0)
	addi	a0, a0, 4
	li	t1, 5
	esp.movi.32.a	q4, a5, 2
	bltu	t0, t1, 9f
	beq	t0, t1, 8f
	sw	a5, 0(a0)
	addi	a0, a0, 4
	li	t1, 7
	esp.movi.32.a	q4, a5, 3
	bltu	t0, t1, 9f
8:	sh	a5, 0(a0)
9:	esp.movx.w.cfg	a2
	ret
	.size unai_poly_gouraud_d_esp_pie, . - unai_poly_gouraud_d_esp_pie
