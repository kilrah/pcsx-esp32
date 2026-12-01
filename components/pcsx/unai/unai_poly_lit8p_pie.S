/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* void unai_poly_lit8p_fill_pie(uint32_t (*t)[96], const struct unai_lit8_k *k,
                                 uint32_t need)
   The flat-lit 8 bpp light tables per dither pair: for each pair i with
   bit i of need, t[i] gets 32 entries per component c, entry s with
   clamp((s * light[c] + pdv[i][h]) >> 7, 0, 31) << 5c in half h for
   s = 0..31, the lanes of the two halves zipped. t and k are 16-byte
   aligned; see struct unai_lit8_k in unai_poly.h. Products s * light stay
   under 8000, so no lane add saturates; (x >> 7) clamped to 31 is (x
   clamped to 4095) >> 7 for x >= -128, and the rounding mode is FLOOR for
   the right shift. Clobbers q0-q7 and SAR; CFG and s0 are written back.
   Calls nothing. CONFIG_PCSX_GPU_APPROX only. */

#define CFG_VXRM	0xf0
/* struct unai_lit8_k */
#define K_S		0
#define K_RIGHT		64
#define K_POS		80
#define K_LIGHT		144
#define K_PDV		152

	.section .iram1.unai_poly_lit8p_pie, "ax", @progbits
	.balign 4
	.global unai_poly_lit8p_fill_pie
	.type unai_poly_lit8p_fill_pie, @function
unai_poly_lit8p_fill_pie:
	addi	sp, sp, -16
	esp.movx.r.cfg	a5
	sw	a5, 0(sp)
	sw	s0, 4(sp)
	andi	a5, a5, ~CFG_VXRM
	esp.movx.w.cfg	a5
	li	a5, 0
	esp.movx.w.sar	a5
	li	a3, 0
	li	a4, 4095
	addi	a5, a1, K_RIGHT
	esp.vld.128.ip	q4, a5, 0	/* -7 */
	addi	t4, a1, K_LIGHT
	addi	t5, a1, K_POS
	li	t3, 3			/* components left */
1:	/* products s * light of component c in q0-q3, its field shift in q5 */
	mv	a5, a1
	esp.vldbc.16.ip	q6, t4, 2
	esp.vld.128.ip	q0, a5, 16
	esp.vmul.s16	q0, q0, q6
	esp.vld.128.ip	q1, a5, 16
	esp.vmul.s16	q1, q1, q6
	esp.vld.128.ip	q2, a5, 16
	esp.vmul.s16	q2, q2, q6
	esp.vld.128.ip	q3, a5, 16
	esp.vmul.s16	q3, q3, q6
	esp.vld.128.ip	q5, t5, 16
	mv	a6, a2
	addi	a7, a1, K_PDV
	mv	t6, a0
/* the 4 entries of products qp at a5 and the next 4 at a5 + 16, a5
   advanced by 32; a7: the pair's dither values */
.macro	pair8 qp
	mv	s0, a7
	esp.vldbc.16.ip	q6, s0, 2
	esp.vadd.s16	q7, \qp, q6
	esp.vsat.s16	q7, q7, a3, a4
	esp.vsld.16	q7, q7, q4
	esp.vsld.16	q7, q7, q5
	esp.vldbc.16.ip	q6, s0, 0
	esp.vadd.s16	q6, \qp, q6
	esp.vsat.s16	q6, q6, a3, a4
	esp.vsld.16	q6, q6, q4
	esp.vsld.16	q6, q6, q5
	esp.vzip.16	q7, q6
	esp.vst.128.ip	q7, a5, 16
	esp.vst.128.ip	q6, a5, 16
.endm

2:	andi	t1, a6, 1
	beqz	t1, 3f
	mv	a5, t6
	pair8	q0
	pair8	q1
	pair8	q2
	pair8	q3
3:	srli	a6, a6, 1
	addi	a7, a7, 4
	addi	t6, t6, 384
	bnez	a6, 2b
	addi	a0, a0, 128		/* the next component's entries */
	addi	t3, t3, -1
	bnez	t3, 1b
	lw	a5, 0(sp)
	esp.movx.w.cfg	a5
	lw	s0, 4(sp)
	addi	sp, sp, 16
	ret
	.size unai_poly_lit8p_fill_pie, . - unai_poly_lit8p_fill_pie
