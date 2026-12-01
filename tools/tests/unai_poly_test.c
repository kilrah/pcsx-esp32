/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Compare polygon spans with C copies of gpuPolySpanFn(). Spans share VRAM
   and lighting tables across command boundaries. Test both gcol_t add widths
   and VRAM rows of 1024 or PCSX_VRAM_STRIDE halfwords. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unai_poly.h"

#ifndef UNAI_GCOL_64
#define UNAI_GCOL_64 (SIZE_MAX > 0xffffffffu)
#endif

#ifdef PCSX_VRAM_STRIDE
#define W PCSX_VRAM_STRIDE
#else
#define W 1024
#endif
#define H 512
/* Texture rows may run past the last VRAM row, as in the renderer. */
#define WORDS (W * (H + 256))

static uint16_t vram_a[WORDS] __attribute__((aligned(64)));
static uint16_t vram_b[WORDS] __attribute__((aligned(64)));
static int16_t dlut[4][4];
/* dlut transposed: another dither table */
static int16_t dlut_t[4][4];
static uint32_t dlut32[4];
static uint32_t seed = 12345;

static const uint8_t tmask[32] = {
	255, 7, 15, 7, 31, 7, 15, 7, 63, 7, 15, 7, 31, 7, 15, 7,
	127, 7, 15, 7, 31, 7, 15, 7, 63, 7, 15, 7, 31, 7, 15, 7
};

static uint32_t rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return seed;
}

/* Byte offset of texel row offset tv, counted in 2048-byte rows */
static uint32_t trow(uint32_t tv)
{
	return tv / 2048 * (W * 2) + tv % 2048;
}

static int32_t clamp_c(int32_t x)
{
	return x < 0 ? 0 : x > 31 ? 31 : x;
}

/* gpuLightingTXTDitherRGB(); shifts of negative values written as products */
static uint16_t light(uint16_t s, uint8_t r, uint8_t g, uint8_t b, int dv)
{
	int32_t r3 = (s & 0x001f) * r + dv, g3 = (s & 0x03e0) * g + dv * 32,
		b3 = (s & 0x7c00) * b + dv * 1024;

	return clamp_c(r3 >> 7) | clamp_c(g3 >> 12) << 5 | clamp_c(b3 >> 17) << 10 | (s & 0x8000);
}

/* gpuBlendingGeneric<mode, false>() */
static uint16_t blend(int mode, uint32_t s, uint32_t d)
{
	uint32_t sum, carries;

	if (mode == 0)
		return ((d & 0x7bde) + (s & 0x7bde)) >> 1;
	d &= 0x7fff;
	if (mode == 2) {
		uint32_t diff = d - (s & 0x7fff) + 0x8420;
		uint32_t borrows = (diff - ((d ^ (s & 0x7fff)) & 0x8420)) & 0x8420;
		return (diff - borrows) & (borrows - (borrows >> 5));
	}
	s = mode == 3 ? (s >> 2) & 0x1ce7 : s & 0x7fff;
	sum = s + d;
	carries = (sum - ((s ^ d) & 0x0421)) & 0x8420;
	return (sum - carries) | (carries - (carries >> 5));
}

/* gpuPolySpanFn<0x221>, with blending mode 0..3 or -1 */
static void ref(uint16_t *dst, uint32_t count, int y, const uint8_t *tba, const uint16_t *cba,
	uint32_t u, uint32_t v, int32_t u_inc, int32_t v_inc, uint32_t mask, uint32_t bgr, int mode,
	const int16_t (*dither)[4])
{
	v <<= 1;
	v_inc *= 2;
	do {
		uint32_t tu = (u >> 10) & mask, tv = v & (mask >> 13);
		uint16_t s = cba[(tba[trow(tv) + (tu >> 1)] >> ((tu & 1) << 2)) & 0xf];
		if (s) {
			s = light(s, bgr & 0xff, (bgr >> 8) & 0xff, (bgr >> 16) & 0xff,
				dither[y & 3][((uintptr_t)dst >> 1) & 3]);
			if (mode >= 0 && (s & 0x8000))
				s = blend(mode, s, *dst) | 0x8000;
			*dst = s;
		}
		dst++;
		u += u_inc;
		v += v_inc;
	} while (--count);
}

/* gcol_t adds: one 64-bit add where size_t is 64-bit, else two 32-bit adds */
static void gcol_add(uint32_t *c0, uint32_t *c1, uint32_t i0, uint32_t i1)
{
	if (UNAI_GCOL_64) {
		uint64_t raw = ((uint64_t)*c1 << 32 | *c0) + ((uint64_t)i1 << 32 | i0);
		*c0 = (uint32_t)raw;
		*c1 = (uint32_t)(raw >> 32);
	} else {
		*c0 += i0;
		*c1 += i1;
	}
}

/* gpuPolySpanFn<0x281 | mask set> */
static void ref_g(uint16_t *dst, uint32_t count, int y, uint32_t c0, uint32_t c1,
	uint32_t i0, uint32_t i1, uint16_t mask)
{
	uint32_t rot = ((uintptr_t)dst & 6) << 2, dv = dlut32[y & 3];

	dv = (dv >> rot) | (dv << ((32 - rot) & 31));
	do {
		int dt = (int8_t)dv * 16;
		*dst++ = (clamp_c(((int32_t)(c0 & 0xffff) + dt) >> 11) |
			clamp_c(((int32_t)(c0 >> 16) + dt) >> 11) << 5 |
			clamp_c(((int32_t)(c1 & 0xffff) + dt) >> 11) << 10) | mask;
		dv = (dv >> 8) | (dv << 24);
		gcol_add(&c0, &c1, i0, i1);
	} while (--count);
}

/* gpuPolySpanFn<0x2a1 | mask set>, or 0x2a3 / 0x2ab with blending mode bm */
static void ref_gtb(uint16_t *dst, uint32_t count, int y, const uint8_t *tba,
	const uint16_t *cba, uint32_t u, uint32_t v, int32_t u_inc, int32_t v_inc, uint32_t mask,
	uint32_t c0, uint32_t c1, uint32_t i0, uint32_t i1, uint16_t maskset, int bm)
{
	v <<= 1;
	v_inc *= 2;
	do {
		uint32_t tu = (u >> 10) & mask, tv = v & (mask >> 13);
		uint16_t s = cba[(tba[trow(tv) + (tu >> 1)] >> ((tu & 1) << 2)) & 0xf];
		if (s) {
			uint16_t o = light(s, (c0 & 0xffff) >> 8, c0 >> 24, (c1 & 0xffff) >> 8,
				(int8_t)dlut[y & 3][((uintptr_t)dst >> 1) & 3]);
			if (bm >= 0 && (o & 0x8000))
				o = blend(bm, o, *dst) | 0x8000;
			*dst = o | maskset;
		}
		dst++;
		u += u_inc;
		v += v_inc;
		gcol_add(&c0, &c1, i0, i1);
	} while (--count);
}

static void ref_gt(uint16_t *dst, uint32_t count, int y, const uint8_t *tba, const uint16_t *cba,
	uint32_t u, uint32_t v, int32_t u_inc, int32_t v_inc, uint32_t mask, uint32_t c0,
	uint32_t c1, uint32_t i0, uint32_t i1, uint16_t maskset)
{
	ref_gtb(dst, count, y, tba, cba, u, v, u_inc, v_inc, mask, c0, c1, i0, i1, maskset, -1);
}

/* Compare the changed row each time and all VRAM every 256 spans. */
static int differs(const char *name, long i, int y)
{
	if ((i & 255) && !memcmp(vram_a + y * W, vram_b + y * W, W * 2))
		return 0;
	for (int k = 0; k < W * H; k++)
		if (vram_a[k] != vram_b[k]) {
			printf("FAIL %s span %ld: first difference at %d,%d: %04x, port %04x\n", name, i,
				k % W, k / W, vram_a[k], vram_b[k]);
			return 1;
		}
	return 0;
}

/* Packed 8.10 Gouraud color and step as gpuPackGouraudCol(Inc)(); colors in
   [lo, hi) or, when edge is set, near the no-clamp limits of the spans. */
static void gcol(uint32_t c[2], uint32_t inc[2], int32_t lim, int32_t lo, int32_t hi, int edge)
{
	int32_t col[3], d[3];

	for (int i = 0; i < 3; i++) {
		col[i] = lo + (int32_t)(rnd() % (uint32_t)(hi - lo));
		if (edge)
			col[i] = ((rnd() & 1) ? 1024 << 2 : 64767 << 2) + (int32_t)(rnd() % 4096) - 2048;
		d[i] = (int32_t)(rnd() % (2 * lim + 1)) - lim;
	}
	c[0] = (uint16_t)(col[0] >> 2) | (uint32_t)(uint16_t)(col[1] >> 2) << 16;
	c[1] = (uint16_t)(col[2] >> 2);
	inc[0] = (uint16_t)((d[0] >> 2) + (d[0] < 0)) |
		(uint32_t)(uint16_t)((d[1] >> 2) + (d[1] < 0)) << 16;
	inc[1] = (uint16_t)((d[2] >> 2) + (d[2] < 0));
}

/* Keep command settings fixed across spans. Every 32 commands, draw through
   the port, fall back on an unsupported window, then change all CLUT colors
   at the same address and light. Overlapping spans may change the CLUT
   within a command. */
static int flat(long n)
{
	uint32_t cx = 0, cy = 0, bgr = 0, tp = 0, mask = 0xff0000ff;
	const int16_t (*dither)[4] = dlut;
	long refreshed = 0;

	for (long i = 0, cmd = 0; i < n; cmd++) {
		uint32_t r = rnd(), q = rnd();
		int step = (int)(cmd % 32), drawn = 0;
		unai_poly_checked = 0;
		if (step == 0 || step > 2) {
			if (i == 0 || (r & 3) == 0) {
				cx = (rnd() % 64) * 16;
				cy = rnd() % H;
			}
			if (i == 0 || (r & 0xc) == 0)
				bgr = (q >> 24) & 1 ? 0x808080 : q & 0xffffff;
			if (i == 0 || (r & 0x30) == 0)
				tp = (rnd() % 16) * 64 + (rnd() & 1) * 256 * W;
			if ((r & 0x1c0) == 0)
				dither = dither == dlut ? dlut_t : dlut;
		}
		if (i == 0 || (r & 0x600) == 0 || step == 1)
			mask = (q & 0x3000) == 0 ? 0xff0000ff :
				(uint32_t)tmask[rnd() % 32] | (uint32_t)tmask[rnd() % 32] << 24;
		/* An even U mask requires fallback. */
		uint32_t wmask = step == 1 || (step > 2 && (r & 0x780000) == 0) ? mask & ~1u : mask;
		int mode = (int)(rnd() % 5) - 1;
		if ((r & 0xe000) == 0 || (r & 0x70000) == 0 || step == 2) {
			/* new CLUT colors (some zero, some with the mask bit) or one changed */
			for (int k = 0; k < 16; k++)
				if ((r & 0xe000) == 0 || step == 2 || k == (int)(q & 15)) {
					uint32_t c = rnd();
					vram_a[cy * W + cx + k] = vram_b[cy * W + cx + k] = (c & 3) ? c >> 8 : 0;
				}
		}
		for (int spans = 1 + (int)(rnd() % 8); spans && i < n; spans--, i++) {
			int y = rnd() % H, smode = mode;
			uint32_t x = rnd() % W, count = 1 + rnd() % ((q & 3) ? 64 : 700), t = rnd();
			if (step != 0 && step != 2 && (t & 0x3c) == 0) {
				/* a span over its CLUT */
				y = cy;
				x = cx + rnd() % 64;
				x = x >= 48 ? x - 48 : 0;
				count = 1 + rnd() % 64;
			}
			if (x + count > W)
				count = W - x;
			uint32_t u = rnd() & 0x3ffff, v = rnd() & 0x3ffff;
			int32_t ui = (int32_t)(rnd() % 4096) - 2048, vi = (int32_t)(rnd() % 4096) - 2048;
			if ((t & 0x300) == 0)
				vi = 0;
			if ((t & 0xc00) == 0)
				ui = 1024, vi = 0;
			if (step != 0 && step != 2 && (t & 0x7000) == 0) {
				/* one texel row, a few pixels, U falling and wrapping in
				   the window; often over its own texels */
				vi = 0;
				ui = -(int32_t)(1 + rnd() % 2048);
				count = 1 + rnd() % 5;
				smode = -1;
				if (t & 0x8000) {
					y = (int)(tp / W + (((v << 1) & (wmask >> 13)) >> 11));
					x = tp % W + (((u >> 10) & wmask & 0xff) >> 2);
					x = x >= 2 ? x - 2 : 0;
				}
				if (x + count > W)
					count = W - x;
			}
			ref(vram_a + y * W + x, count, y, (const uint8_t *)(vram_a + tp),
				vram_a + cy * W + cx, u, v, ui, vi, wmask, bgr, smode, dither);
			struct unai_poly_inn inn = {
				.tba = (const uint8_t *)(vram_b + tp), .cba = vram_b + cy * W + cx,
				.u = u, .v = v, .mask_v00u = wmask, .u_inc = ui, .v_inc = vi, .bgr0888 = bgr,
			};
			if (unai_poly_4bpp_ld(vram_b + y * W + x, count, &inn, dither, y, smode)) {
				if (!(wmask & 1)) {
					printf("FAIL 4bpp flat light span %ld: window %08x drawn\n", i,
						(unsigned)wmask);
					return 1;
				}
				drawn = 1;
			} else
				ref(vram_b + y * W + x, count, y, inn.tba, inn.cba, u, v, ui, vi, wmask, bgr,
					smode, dither);
			if (differs("4bpp flat light", i, y))
				return 1;
		}
		refreshed += step == 2 && drawn;
	}
	/* Require port coverage after a window fallback and CLUT change. */
	if (n >= 3000 && !refreshed) {
		printf("FAIL 4bpp flat light: no port command after a window fallback\n");
		return 1;
	}
	return 0;
}

/* One 4 bpp light table span through the port and the reference; count
   pixels from texel u0 of a texture row holding texels 0..15. */
static int lit_span(long i, int y, uint32_t x, uint32_t u0, uint32_t count, uint32_t cx,
	uint32_t cy, uint32_t tp, uint32_t bgr, int mode)
{
	uint32_t u = u0 << 10;

	ref(vram_a + y * W + x, count, y, (const uint8_t *)(vram_a + tp), vram_a + cy * W + cx,
		u, 0, 1024, 0, 0xff0000ff, bgr, mode, dlut);
	struct unai_poly_inn inn = {
		.tba = (const uint8_t *)(vram_b + tp), .cba = vram_b + cy * W + cx,
		.u = u, .v = 0, .mask_v00u = 0xff0000ff, .u_inc = 1024, .v_inc = 0, .bgr0888 = bgr,
	};
	if (!unai_poly_4bpp_ld(vram_b + y * W + x, count, &inn, dlut, y, mode)) {
		printf("FAIL light table span %ld: not drawn\n", i);
		return 1;
	}
	return differs("light table", i, y);
}

/* All 16 colors (transparent and mask bit included) in both table halves:
   16 spans over 4 rows. */
static int lit_all(long *i, uint32_t cx, uint32_t cy, uint32_t tp, uint32_t bgr, int mode)
{
	for (int y = 0; y < 4; y++)
		for (uint32_t x = 0; x < 4; x++)
			if (lit_span((*i)++, 200 + y, 64 + x * 32, 0, 16, cx, cy, tp, bgr, mode))
				return 1;
	return 0;
}

/* The light table at its limit, before other tests use it: an empty clear,
   a full table reused over commands, a light change, one CLUT color
   changed, and a clear of a partly filled table. */
static int lit_table(void)
{
	const uint32_t cx = 512, cy = 100, tp = 768 + 300 * W;
	long i = 0;
	uint32_t bgr = 0x808080;

	for (int k = 0; k < 16; k++) {
		uint16_t c = k ? (uint16_t)((rnd() & 0x7fff) | 1 | (k & 1) << 15) : 0;
		vram_a[cy * W + cx + k] = vram_b[cy * W + cx + k] = c;
	}
	for (int k = 0; k < 8; k++)
		((uint8_t *)(vram_a + tp))[k] = ((uint8_t *)(vram_b + tp))[k] =
			(uint8_t)(2 * k | (2 * k + 1) << 4);
	for (int cmd = 0; cmd < 4; cmd++) {
		unai_poly_checked = 0;
		if (lit_all(&i, cx, cy, tp, bgr, cmd & 1 ? 1 : -1) ||
		    lit_all(&i, cx, cy, tp, bgr, -1))
			return 1;
	}
	unai_poly_checked = 0;
	bgr = 0x4060a0;
	if (lit_all(&i, cx, cy, tp, bgr, -1))
		return 1;
	unai_poly_checked = 0;
	vram_a[cy * W + cx + 5] = vram_b[cy * W + cx + 5] ^= 0x0421;
	if (lit_all(&i, cx, cy, tp, bgr, 3))
		return 1;
	/* fill 3 colors in one half, then change the light */
	unai_poly_checked = 0;
	bgr = 0x20c040;
	if (lit_span(i++, 210, 64, 4, 3, cx, cy, tp, bgr, -1))
		return 1;
	unai_poly_checked = 0;
	bgr = 0x808080;
	return lit_all(&i, cx, cy, tp, bgr, -1);
}

static int gouraud(long n)
{
	for (long i = 0; i < n; i++) {
		uint32_t q = rnd(), c[2], inc[2];
		int y = rnd() % H;
		uint32_t x = rnd() % W, count = 1 + rnd() % ((q & 3) ? 48 : 700);
		uint16_t ms = (q & 0x40) ? 0x8000 : 0;
		if (x + count > W)
			count = W - x;
		gcol(c, inc, (q & 4) ? 64 : 4096, (q & 8) ? 0 : 64 << 10, (q & 8) ? 256 << 10 : 192 << 10,
			(q & 0x380) == 0);
		if ((q & 0x30) == 0)
			c[1] |= rnd() << 16;
		if ((q & 0xc00) == 0) {
			/* r falls, so each r step carries into g: g rises by one per pixel
			   from just below the upper limit */
			c[0] = (32768 + rnd() % 16384) | (64767 - rnd() % 300) << 16;
			inc[0] = (uint16_t)-(int)(1 + rnd() % 16);
			count = 200 + rnd() % 500;
			x = rnd() % (W - count);
		}
		struct unai_poly_inn inn = {
			.gcol = {c[0], c[1]}, .ginc = {inc[0], inc[1]},
		};
		ref_g(vram_a + y * W + x, count, y, c[0], c[1], inc[0], inc[1], ms);
		if (!unai_poly_gouraud_d(vram_b + y * W + x, count, &inn, dlut, y, ms))
			ref_g(vram_b + y * W + x, count, y, c[0], c[1], inc[0], inc[1], ms);
		if (differs("Gouraud", i, y))
			return 1;
	}
	return 0;
}

static int gouraud_4bpp(long n)
{
	for (long i = 0; i < n; i++) {
		uint32_t q = rnd(), c[2], inc[2];
		int y = rnd() % H;
		uint32_t x = rnd() % W, count = 1 + rnd() % ((q & 3) ? 48 : 700);
		uint16_t ms = (q & 0x40) ? 0x8000 : 0;
		uint32_t cx = (rnd() % 64) * 16, cy = rnd() % H, tp = (rnd() % 16) * 64 + (rnd() & 1) * 256 * W;
		uint32_t mask = (uint32_t)tmask[rnd() % 32] | (uint32_t)tmask[rnd() % 32] << 24;
		uint32_t u = rnd() & 0x3ffff, v = rnd() & 0x3ffff;
		int32_t ui = (int32_t)(rnd() % 4096) - 2048, vi = (int32_t)(rnd() % 4096) - 2048;
		gcol(c, inc, (q & 4) ? 64 : 2048, 0, (q & 8) ? 256 << 10 : 129 << 10, 0);
		if ((q & 0x30) == 0) {
			/* a span over its CLUT */
			y = cy;
			x = cx + rnd() % 64;
			x = x >= 48 ? x - 48 : 0;
			count = 1 + rnd() % 64;
		}
		if (x + count > W)
			count = W - x;
		struct unai_poly_inn inn = {
			.tba = (const uint8_t *)(vram_b + tp), .cba = vram_b + cy * W + cx, .u = u, .v = v,
			.mask_v00u = mask, .u_inc = ui, .v_inc = vi, .gcol = {c[0], c[1]},
			.ginc = {inc[0], inc[1]},
		};
		ref_gt(vram_a + y * W + x, count, y, (const uint8_t *)(vram_a + tp), vram_a + cy * W + cx,
			u, v, ui, vi, mask, c[0], c[1], inc[0], inc[1], ms);
		if (!unai_poly_4bpp_gd(vram_b + y * W + x, count, &inn, dlut, y, ms))
			ref_gt(vram_b + y * W + x, count, y, inn.tba, inn.cba, u, v, ui, vi, mask, c[0], c[1],
				inc[0], inc[1], ms);
		if (differs("4bpp Gouraud light", i, y))
			return 1;
	}
	return 0;
}

/* unai_poly_span() for every cf UNAI_POLY_HAS() lists; only spans over their
   CLUT and Gouraud colors out of range may go back to the caller. */
static int entry(long n)
{
	int cfs[1024], ncf = 0;

	for (int c = 0; c < 1024; c++)
		if (UNAI_POLY_HAS(c))
			cfs[ncf++] = c;
	for (long i = 0; i < n; i++) {
		int cf = cfs[rnd() % ncf], y = rnd() % H, mode = cf & 2 ? (cf >> 3) & 3 : -1;
		uint32_t x = rnd() % W, count = 1 + rnd() % 300, c[2], inc[2];
		uint32_t cx = (rnd() % 64) * 16, cy = rnd() % H, tp = (rnd() % 16) * 64;
		uint16_t ms = (cf & 0x100) ? 0x8000 : 0;
		if (x + count > W)
			count = W - x;
		/* lights up to 255 for half the spans: the blended 0x2a3 spans take them */
		gcol(c, inc, 256, 0, rnd() & 1 ? 256 << 10 : 129 << 10, 0);
		struct unai_poly_inn in[2];
		for (int p = 0; p < 2; p++) {
			uint16_t *v = p ? vram_b : vram_a;
			in[p] = (struct unai_poly_inn){
				.tba = (const uint8_t *)(v + tp), .cba = v + cy * W + cx,
				.u = rnd() & 0x3ffff, .v = rnd() & 0x3ffff, .mask_v00u = 0xff0000ff,
				.u_inc = (int32_t)(rnd() % 4096) - 2048, .v_inc = (int32_t)(rnd() % 4096) - 2048,
				.bgr0888 = rnd() & 0xffffff, .gcol = {c[0], c[1]}, .ginc = {inc[0], inc[1]},
				.pixel = rnd() & (rnd() & 1 ? 0x7fff : 0xffff),
			};
			if (p) {
				/* same values in the second VRAM */
				in[1].u = in[0].u, in[1].v = in[0].v, in[1].u_inc = in[0].u_inc;
				in[1].v_inc = in[0].v_inc, in[1].bgr0888 = in[0].bgr0888, in[1].pixel = in[0].pixel;
			}
		}
		unai_poly_checked = 0;	/* each span is a new command */
		for (int p = 0; p < 2; p++) {
			uint16_t *d = (p ? vram_b : vram_a) + y * W + x;
			const struct unai_poly_inn *s = &in[p];
			if (p && unai_poly_span(cf, d, count, s, dlut, y))
				continue;
			/* flat blended spans with a color over 0x7fff go back */
			if (p && (cf & 0x80) == 0 && !(d < s->cba + 16 && s->cba < d + count) &&
			    !((cf & 0xe7) == 0x002 && (s->pixel & 0x8000))) {
				printf("FAIL cf %03x span %ld not drawn\n", cf, i);
				return 1;
			}
			if ((cf & 0xff) == 0)
				for (uint32_t k = 0; k < count; k++)
					d[k] = s->pixel | ms;
			else if ((cf & 0xe7) == 0x002)
				/* gpuBlendingGeneric<mode, true>(): the same as blend() for
				   colors under 0x8000 */
				for (uint32_t k = 0; k < count; k++)
					d[k] = blend(mode, s->pixel, d[k]) | ms;
			else if ((cf & 0x60) == 0)
				ref_g(d, count, y, s->gcol[0], s->gcol[1], s->ginc[0], s->ginc[1], ms);
			else if (cf & 0x80)
				ref_gtb(d, count, y, s->tba, s->cba, s->u, s->v, s->u_inc, s->v_inc,
					s->mask_v00u, s->gcol[0], s->gcol[1], s->ginc[0], s->ginc[1], ms,
					cf & 2 ? mode : -1);
			else
				ref(d, count, y, s->tba, s->cba, s->u, s->v, s->u_inc, s->v_inc,
					s->mask_v00u, s->bgr0888, mode, dlut);
		}
		if (differs("entry", i, y))
			return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	static const int8_t m[4][4] = {
		{ -4,  0, -3,  1 }, {  2, -2,  3, -1 }, { -3,  1, -4,  0 }, {  3, -1,  2, -2 }
	};
	long n = argc > 1 ? atol(argv[1]) : 50000;

	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++) {
			dlut[i][j] = m[i][j] * 16;
			dlut_t[j][i] = m[i][j] * 16;
			dlut32[i] |= ((uint32_t)(m[i][j] * 16) & 0xff) << j * 8;
		}
	for (int i = 0; i < WORDS; i++)
		vram_a[i] = vram_b[i] = rnd();
	if (lit_table() || flat(n) || gouraud(n) || gouraud_4bpp(n) || entry(n) || differs("final", 0, 0))
		return 1;
	printf("PASS %ld spans of each kind, gcol %d-bit adds\n", n, UNAI_GCOL_64 ? 64 : 32);
	return 0;
}
