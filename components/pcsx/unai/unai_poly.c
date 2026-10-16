/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* UNAI polygon spans as gpuPolySpanFn() draws them: flat and dithered
   Gouraud untextured, and 4 bpp with dithered flat or Gouraud lighting. For
   flat lighting each CLUT color, light and dither value gives one output
   color, so the colors are kept in a table filled on first use. */

#include <stdint.h>
#include <string.h>

#include "unai_poly.h"

typedef uint32_t __attribute__((may_alias)) u32a;

#define LIT_ON		0x80000000u	/* entry holds an output color */
#define LIT_SKIP	0x40000000u	/* transparent color */

int unai_poly_checked;

/* The renderer has one caller at a time. The table stays valid while the
   light and all 16 CLUT colors stay the same; later spans of the command
   that checked them skip the check. */
static struct {
	int32_t e[8 * 16];	/* [dither row * 16 + CLUT index]; 0: not filled */
	int32_t *rows[4][4][4];	/* [y & 3][x & 3]: e rows of pixels x..x+3 */
	const int16_t (*dither)[4];
	uint16_t clut[16] __attribute__((aligned(4)));
	uint32_t bgr;
	int valid;
} lit;

static inline int32_t clamp5(int32_t x)
{
	return x < 0 ? 0 : x > 31 ? 31 : x;
}

/* gpuLightingTXTDither() of CLUT color s with dither value dv */
static inline int32_t lit_color(uint32_t s, int32_t r, int32_t g, int32_t b, int32_t dv)
{
	return (int32_t)(LIT_ON | clamp5((r + dv) >> 7) | clamp5((g + dv * 32) >> 12) << 5 |
		clamp5((b + dv * 1024) >> 17) << 10 | (s & 0x8000));
}

/* Fill color c in rows {0,1,4,5} or {2,3,6,7}, including row.
   The other half stays empty until used. */
static __attribute__((noinline)) int32_t lit_fill(const int32_t *row, unsigned c)
{
	uint32_t s = lit.clut[c];
	/* Start of the row with the same k & 2 as row: (k & 2) * 16 */
	int32_t start = (int32_t)(row - lit.e) & 32;
	int32_t *e = lit.e + start + c;

	if (!s) {
		e[0] = e[16] = e[64] = e[80] = (int32_t)LIT_SKIP;
	} else {
		int32_t r = (s & 0x001f) * (lit.bgr & 0xff), g = (s & 0x03e0) * ((lit.bgr >> 8) & 0xff),
			b = (s & 0x7c00) * ((lit.bgr >> 16) & 0xff), dv = start - 64;
		e[0] = lit_color(s, r, g, b, dv);
		e[16] = lit_color(s, r, g, b, dv + 16);
		e[64] = lit_color(s, r, g, b, dv + 64);
		e[80] = lit_color(s, r, g, b, dv + 80);
	}
	return row[c];
}

/* cba is 32-byte aligned in vram */
static void lit_use(const uint16_t *cba, uint32_t bgr)
{
	const u32a *c = (const u32a *)cba, *k = (const u32a *)lit.clut;
	uint32_t d = lit.bgr ^ bgr;
	int i;

#pragma GCC unroll 8
	for (i = 0; i < 8; i++)
		d |= c[i] ^ k[i];
	if (lit.valid && !d)
		return;
	memcpy(lit.clut, cba, sizeof(lit.clut));
	memset(lit.e, 0, sizeof(lit.e));
	lit.bgr = bgr;
	lit.valid = 1;
}

static void lit_rows(const int16_t (*dither)[4])
{
	int y, x, i;

	for (y = 0; y < 4; y++)
		for (x = 0; x < 4; x++)
			for (i = 0; i < 4; i++)
				lit.rows[y][x][i] = lit.e + ((dither[y][(x + i) & 3] >> 4) + 4) * 16;
	lit.dither = dither;
}

/* gpuBlending<mode, false>(src, dst) | 0x8000 for modes 1 and 3 */
static inline uint32_t blend(int mode, uint32_t src, uint32_t dst)
{
	uint32_t sum, carries;

	dst &= 0x7fff;
	src = mode == 3 ? (src >> 2) & 0x1ce7 : src & 0x7fff;
	sum = src + dst;
	carries = (sum - ((src ^ dst) & 0x0421)) & 0x8420;
	return (sum - carries) | (carries - (carries >> 5)) | 0x8000;
}

#define PIX(row) do { \
	uint32_t t_ = tba[((u >> 11) & umask) + (v & vmask)] >> ((u >> 8) & 4) & 15; \
	int32_t e_ = (row)[t_]; \
	if (__builtin_expect(e_ >= 0, 0)) \
		e_ = e_ ? e_ : lit_fill(row, t_); \
	if (e_ < 0) { \
		if (mode && (e_ & 0x8000)) \
			e_ = blend(mode, e_, *dst); \
		*dst = (uint16_t)e_; \
	} \
	dst++; u += u_inc; v += v_inc; \
} while (0)

/* mode: 0 without blending, else the blending mode 1 or 3 */
static inline __attribute__((always_inline)) void span(int mode, uint16_t *dst,
	uint32_t count, const struct unai_poly_inn *inn, int y)
{
	const uint8_t *tba = inn->tba;
	uint32_t u = inn->u, v = inn->v << 1;
	int32_t u_inc = inn->u_inc, v_inc = inn->v_inc * 2;
	/* (u >> 10) & mask, as a byte offset; v in bytes as gpuPolySpanFn() */
	uint32_t umask = (inn->mask_v00u & 0xff) >> 1, vmask = inn->mask_v00u >> 13;
	int32_t *const *rows = lit.rows[y & 3][((uintptr_t)dst >> 1) & 3];
	int32_t *r0 = rows[0], *r1 = rows[1], *r2 = rows[2], *r3 = rows[3];

	for (; count >= 4; count -= 4) {
		PIX(r0);
		PIX(r1);
		PIX(r2);
		PIX(r3);
	}
	if (count) {
		PIX(r0);
		if (count > 1) {
			PIX(r1);
			if (count > 2)
				PIX(r2);
		}
	}
}

static __attribute__((noinline)) void span_blend(int mode, uint16_t *dst,
	uint32_t count, const struct unai_poly_inn *inn, int y)
{
	if (!mode)
		__builtin_unreachable();
	span(mode, dst, count, inn, y);
}

int unai_poly_4bpp_ld(uint16_t *dst, uint32_t count, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int y, int mode)
{
	const uint16_t *cba = inn->cba;

	if ((mode != -1 && mode != 1 && mode != 3) || (dst < cba + 16 && cba < dst + count)) {
		/* The old path draws this span and may change the CLUT */
		unai_poly_checked = 0;
		return 0;
	}
	/* The light, CLUT and texture window of one command stay the same */
	if (!unai_poly_checked) {
		if (!(inn->mask_v00u & 1))
			return 0;
		lit_use(cba, inn->bgr0888);
		/* The dither values never change. */
		if (lit.dither != dither)
			lit_rows(dither);
		unai_poly_checked = 1;
	}
	if (mode < 0)
		span(0, dst, count, inn, y);
	else
		span_blend(mode, dst, count, inn, y);
	return 1;
}

void unai_poly_fill(uint16_t *dst, uint32_t count, uint32_t color)
{
	uint32_t pair = color | color << 16;

	if ((uintptr_t)dst & 2) {
		*dst++ = color;
		count--;
	}
	for (; count >= 8; count -= 8, dst += 8) {
		((u32a *)dst)[0] = pair;
		((u32a *)dst)[1] = pair;
		((u32a *)dst)[2] = pair;
		((u32a *)dst)[3] = pair;
	}
	for (; count >= 2; count -= 2, dst += 2)
		*(u32a *)dst = pair;
	if (count)
		*dst = color;
}

/* Gouraud steps as signed 16-bit digits of the packed step, with the carries
   gcol_t adds between components. gcol_t adds as one 64-bit value where
   size_t is 64-bit, so g also carries into b there. */
#ifndef UNAI_GCOL_64
#define UNAI_GCOL_64 (SIZE_MAX > 0xffffffffu)
#endif

/* Nonzero when v0 + i * s stays in [lo, hi] for i in [0, n) */
static inline int in_range(int32_t v0, int32_t s, uint32_t n, int32_t lo, int32_t hi)
{
	int32_t v1 = v0 + s * (int32_t)(n - 1);

	return v0 >= lo && v0 <= hi && v1 >= lo && v1 <= hi;
}

/* Nonzero when r, g and b of the Gouraud color stay in [lo, hi] over count
   pixels; then *i1 is the step of the second word. */
static inline int gcol_in_range(const struct unai_poly_inn *inn, uint32_t count,
	int32_t lo, int32_t hi, uint32_t *i1)
{
	uint32_t c0 = inn->gcol[0], c1 = inn->gcol[1], i0 = inn->ginc[0];
	int32_t sr = (int16_t)i0, t = (i0 >> 16) + (sr < 0), sg = (int16_t)t;
	int32_t sb = (int16_t)(inn->ginc[1] + (UNAI_GCOL_64 ? (uint32_t)(t - sg) >> 16 : 0));

	*i1 = UNAI_GCOL_64 ? (uint32_t)sb & 0xffff : inn->ginc[1];
	return in_range(c0 & 0xffff, sr, count, lo, hi) && in_range(c0 >> 16, sg, count, lo, hi) &&
		in_range(c1 & 0xffff, sb, count, lo, hi);
}

int unai_poly_gouraud_d(uint16_t *dst, uint32_t count, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int y, uint32_t mask)
{
	uint32_t c0 = inn->gcol[0], c1 = inn->gcol[1], i0 = inn->ginc[0], i1;
	const int16_t *dl = dither[y & 3];
	unsigned x = ((uintptr_t)dst >> 1) & 3;
	uint32_t d0, d1, d2, d3, b0, b1, b2, b3;

	/* With dither values -1024..768, components in this range need no clamp
	   and add the dither value to r and g at once. */
	if (!gcol_in_range(inn, count, 1024, 64767, &i1))
		return 0;
	b0 = dl[x] * 16;
	b1 = dl[(x + 1) & 3] * 16;
	b2 = dl[(x + 2) & 3] * 16;
	b3 = dl[(x + 3) & 3] * 16;
	d0 = b0 * 0x10001;
	d1 = b1 * 0x10001;
	d2 = b2 * 0x10001;
	d3 = b3 * 0x10001;
#define GPIX(d, b, o) do { \
	uint32_t rg_ = c0 + (d), b_ = c1 + (b); \
	dst[o] = ((rg_ >> 11) & 0x1f) | ((rg_ >> 22) & 0x3e0) | ((b_ >> 1) & 0x7c00) | mask; \
	c0 += i0; c1 += i1; \
} while (0)
	for (; count >= 4; count -= 4, dst += 4) {
		GPIX(d0, b0, 0);
		GPIX(d1, b1, 1);
		GPIX(d2, b2, 2);
		GPIX(d3, b3, 3);
	}
	for (; count; count--, dst++) {
		GPIX(d0, b0, 0);
		d0 = d1; b0 = b1;
		d1 = d2; b1 = b2;
	}
#undef GPIX
	return 1;
}

static inline int32_t max0(int32_t x)
{
	return x < 0 ? 0 : x;
}

int unai_poly_4bpp_gd(uint16_t *dst, uint32_t count, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int y, uint32_t mask)
{
	const uint8_t *tba = inn->tba;
	const uint16_t *cba = inn->cba;
	uint32_t u = inn->u, v = inn->v << 1;
	int32_t u_inc = inn->u_inc, v_inc = inn->v_inc * 2;
	uint32_t umask = (inn->mask_v00u & 0xff) >> 1, vmask = inn->mask_v00u >> 13;
	uint32_t c0 = inn->gcol[0], c1 = inn->gcol[1], i0 = inn->ginc[0], i1;
	const int16_t *dl = dither[y & 3];
	unsigned x = ((uintptr_t)dst >> 1) & 3;
	/* dither values of pixels x..x+3 as bytes, rotated once per pixel */
	uint32_t dw = (dl[x] & 0xff) | (dl[(x + 1) & 3] & 0xff) << 8 |
		(dl[(x + 2) & 3] & 0xff) << 16 | (uint32_t)dl[(x + 3) & 3] << 24;

	/* 8-bit lights up to 130 keep 31 * light + 48 below 4096: no upper clamp */
	if (!(inn->mask_v00u & 1) || !gcol_in_range(inn, count, 0, 0x82ff, &i1))
		return 0;
	do {
		/* gpuLightingTXTGouraudDither() on each component scaled to 0..31 */
		uint32_t s = cba[tba[((u >> 11) & umask) + (v & vmask)] >> ((u >> 8) & 4) & 15];
		int32_t d = (int8_t)dw;

		if (s) {
			int32_t r = (int32_t)((s & 0x1f) * ((c0 >> 8) & 0xff)) + d;
			int32_t g = (int32_t)(((s >> 5) & 0x1f) * (c0 >> 24)) + d;
			int32_t b = (int32_t)(((s >> 10) & 0x1f) * ((c1 >> 8) & 0xff)) + d;
			*dst = max0(r) >> 7 | (max0(g) >> 7) << 5 | (max0(b) >> 7) << 10 |
				(s & 0x8000) | mask;
		}
		dst++;
		dw = dw >> 8 | dw << 24;
		u += u_inc;
		v += v_inc;
		c0 += i0;
		c1 += i1;
	} while (--count);
	return 1;
}
