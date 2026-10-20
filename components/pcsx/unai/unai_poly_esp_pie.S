/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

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
   configuration read at entry back on return. Saves s0 and s1 (and s2
   with padded VRAM rows). Calls nothing. */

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

	.text
	.balign 4
	.global unai_poly_4bpp_gd_esp_pie
	.type unai_poly_4bpp_gd_esp_pie, @function
unai_poly_4bpp_gd_esp_pie:
	li	a7, 0
	beqz	a1, 7f
	addi	sp, sp, -16
	sw	s0, 0(sp)
	sw	s1, 4(sp)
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
1:
	pair	0
	pair	1
	pair	2
	pair	3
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
	esp.movi.32.a	q1, a4, 0
	sw	a4, 0(a0)
	esp.movi.32.a	q1, a4, 1
	sw	a4, 4(a0)
	esp.movi.32.a	q1, a4, 2
	sw	a4, 8(a0)
	esp.movi.32.a	q1, a4, 3
	sw	a4, 12(a0)
	addi	a0, a0, 16
	addi	a7, a7, 1
	bne	a7, a1, 1b
9:	/* transparent texel: this pass stays to the C loop */
	lw	a4, 8(sp)
	esp.movx.w.cfg	a4
	lw	s0, 0(sp)
	lw	s1, 4(sp)
#ifdef PCSX_VRAM_STRIDE
	lw	s2, 12(sp)
#endif
	addi	sp, sp, 16
7:
	mv	a0, a7
	ret
	.size unai_poly_4bpp_gd_esp_pie, . - unai_poly_4bpp_gd_esp_pie
