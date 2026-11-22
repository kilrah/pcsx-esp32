/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* UNAI polygon spans as gpuPolySpanFn() draws them: flat and dithered
   Gouraud untextured, and 4 bpp with dithered flat or Gouraud lighting. For
   flat lighting each CLUT color, light and dither value gives one output
   color, so the colors are kept in a table filled on first use. */

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_PCSX_RV32REC) && CONFIG_PCSX_RV32REC
#include "../rv32rec/rv32rec_gte.h"
#define GTE_PIE_USED()	rv32rec_gte_pie_used()
#else
#define GTE_PIE_USED()	((void)0)
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "unai_poly.h"
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

#ifdef PCSX_UNAI_PIE
#include <stdlib.h>
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "pie_cfg.h"
#define NOW() esp_cpu_get_cycle_count()
#define LOGI(...) ESP_LOGI("unai_poly", __VA_ARGS__)
#define LOGE(...) ESP_LOGE("unai_poly", __VA_ARGS__)
#endif
#ifndef EXT_RAM_BSS_ATTR
#define EXT_RAM_BSS_ATTR
#endif

/* Hot GPU C code after the asm GPU code at the front of iram0_text (link
   order, CMakeLists.txt): code whose size changes often does not move it */
#ifdef ESP_PLATFORM
#define UNAI_HOT_C __attribute__((section(".iram1.unai_poly_c")))
#else
#define UNAI_HOT_C
#endif
#ifdef CONFIG_PCSX_IRAM_MORE_HOT
#define UNAI_MORE_HOT_C UNAI_HOT_C
#else
#define UNAI_MORE_HOT_C
#endif

typedef uint32_t __attribute__((may_alias)) u32a;

#define LIT_ON		0x80000000u	/* entry holds an output color */
#define LIT_SKIP	0x40000000u	/* transparent color */

int unai_poly_checked;

/* The renderer has one caller at a time. The table stays valid while the
   light and all 16 CLUT colors stay the same; later spans of the command
   that checked them skip the check. */
struct lit_table {
	int32_t e[8 * 16];	/* [dither row * 16 + CLUT index]; 0: not filled */
	/* start + CLUT index of the fills since the last clear, or 64 + start
	   for all colors of the half; each half and color is filled once, so
	   2 x 16 at most */
	uint8_t filled[32];
	int nfilled;
	int32_t *rows[4][4][4];	/* [y & 3][x & 3]: e rows of pixels x..x+3 */
	const int16_t (*dither)[4];
	uint16_t clut[16] __attribute__((aligned(16)));
	uint32_t bgr;
	int valid;
} __attribute__((aligned(16)));
/* nonzero: the rows assembly fills a half with PIE */
EXT_RAM_BSS_ATTR int unai_poly_fill_pie;
/* zeroes the rows of a half filled by the PIE fill (unai_poly_rows.S) */
void unai_poly_lit_clear(int32_t *e);
static struct lit_table lit;
#ifdef PCSX_UNAI_ROWS_ASM
/* Tables of the raw kinds: light 0x808080 and dither value 0 give the
   CLUT color; every row points at the dither row of value 0 (row 4). The
   rows assembly draws with blending mode 0 when its table is
   unai_poly_lit_blend0. */
static struct lit_table lit_raw;
struct lit_table unai_poly_lit_blend0;
#endif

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

	lit.filled[lit.nfilled++] = start + c;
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
static UNAI_HOT_C void lit_use_table(struct lit_table *t, const uint16_t *cba, uint32_t bgr)
{
	const u32a *c = (const u32a *)cba, *k = (const u32a *)t->clut;
	uint32_t d = t->bgr ^ bgr;
	int i;

#pragma GCC unroll 8
	for (i = 0; i < 8; i++)
		d |= c[i] ^ k[i];
	if (t->valid && !d)
		return;
	memcpy(t->clut, cba, sizeof(t->clut));
	/* only the entries filled since the last clear */
	for (int i = 0; i < t->nfilled; i++) {
		int32_t *e = t->e + (t->filled[i] & 63);
#if defined(PCSX_UNAI_ROWS_ASM) && defined(PCSX_UNAI_PIE)
		if (t->filled[i] & 64) {
			unai_poly_lit_clear(e);
			GTE_PIE_USED();
		} else
#endif
		{
			e[0] = e[16] = e[64] = e[80] = 0;
		}
	}
	t->nfilled = 0;
	t->bgr = bgr;
	t->valid = 1;
}

static void lit_use(const uint16_t *cba, uint32_t bgr)
{
	lit_use_table(&lit, cba, bgr);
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
	uint32_t t_ = tba[((u >> 11) & umask) + UNAI_TEXEL_ROW(v & vmask)] >> ((u >> 8) & 4) & 15; \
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

/* PIX() with the texel row fixed at trow (v does not change along the span) */
#define PIX_ROW(row) do { \
	uint32_t t_ = trow[(u >> 11) & umask] >> ((u >> 8) & 4) & 15; \
	int32_t e_ = (row)[t_]; \
	if (__builtin_expect(e_ >= 0, 0)) \
		e_ = e_ ? e_ : lit_fill(row, t_); \
	if (e_ < 0) \
		*dst = (uint16_t)e_; \
	dst++; u += u_inc; \
} while (0)

/* mode: 0 without blending, else the blending mode 1 or 3; v and v_inc
   in bytes, umask and vmask as below */
static inline __attribute__((always_inline)) void span_uv(int mode, uint16_t *dst,
	uint32_t count, const uint8_t *tba, uint32_t u, uint32_t v, int32_t u_inc, int32_t v_inc,
	uint32_t umask, uint32_t vmask, int y)
{
	int32_t *const *rows = lit.rows[y & 3][((uintptr_t)dst >> 1) & 3];
	int32_t *r0 = rows[0], *r1 = rows[1], *r2 = rows[2], *r3 = rows[3];

	if (!mode && !v_inc) {
		/* one texel row for the whole span */
		const uint8_t *trow = tba + UNAI_TEXEL_ROW(v & vmask);

		for (; count >= 4; count -= 4) {
			PIX_ROW(r0);
			PIX_ROW(r1);
			PIX_ROW(r2);
			PIX_ROW(r3);
		}
		if (count) {
			PIX_ROW(r0);
			if (count > 1) {
				PIX_ROW(r1);
				if (count > 2)
					PIX_ROW(r2);
			}
		}
		return;
	}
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

static inline __attribute__((always_inline)) void span(int mode, uint16_t *dst,
	uint32_t count, const struct unai_poly_inn *inn, int y)
{
	/* (u >> 10) & mask, as a byte offset; v in bytes as gpuPolySpanFn() */
	span_uv(mode, dst, count, inn->tba, inn->u, inn->v << 1, inn->u_inc, inn->v_inc * 2,
		(inn->mask_v00u & 0xff) >> 1, inn->mask_v00u >> 13, y);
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

#ifdef PCSX_UNAI_ROWS_ASM
/* unai_poly_rows.S: offsets there */
struct unai_rows_rv {
	uint16_t *base;
	int32_t n, x3, x4, u3, v3, dx3, dx4, du3, dv3, xmin, xmax, du, dv;
	const uint8_t *tba;
	uint32_t umask, vmask;
	int32_t *const *rows;
	int32_t y, step, step_bytes;
	void *lit;
};
/* unai_poly_rows_il.S */
struct unai_rows_rv_il {
	struct unai_rows_rv r;
	int32_t drew;		/* nonzero after a row with pixels */
};
_Static_assert(sizeof(void *) != 4 || (offsetof(struct unai_rows_rv, lit) == 84 &&
	offsetof(struct unai_rows_rv_il, drew) == 88 &&
	offsetof(struct lit_table, filled) == 512 && offsetof(struct lit_table, nfilled) == 544 &&
	offsetof(struct lit_table, clut) == 816 && offsetof(struct lit_table, bgr) == 848),
	"unai_rows_rv and lit offsets");

void unai_poly_4bpp_ld_rows_rv(const struct unai_rows_rv *st);
void unai_poly_4bpp_ld_rows_rv_il(struct unai_rows_rv_il *st);
#endif

/* il: the bob and weave form (phase, and 2 when a row had pixels); mode:
   0 without blending, else the blending mode 1 or 3 (C rows only) */
static inline __attribute__((always_inline)) int ld_rows(const struct unai_poly_rows *r,
	uint32_t phase, const struct unai_poly_inn *inn, const int16_t (*dither)[4], const int il,
	const int mode)
{
	if (r->skip > 1)
		return 0;
	if (!unai_poly_checked) {
		if (!(inn->mask_v00u & 1))
			return 0;
		lit_use(inn->cba, inn->bgr0888);
		if (lit.dither != dither)
			lit_rows(dither);
		unai_poly_checked = 1;
	}
	const uint8_t *tba = inn->tba;
	int32_t du = inn->u_inc, dv = inn->v_inc;
	uint32_t umask = (inn->mask_v00u & 0xff) >> 1, vmask = inn->mask_v00u >> 13;
	int32_t x3 = r->x3, x4 = r->x4, u3 = r->u3, v3 = r->v3;
	int32_t dx3 = r->dx3, dx4 = r->dx4, du3 = r->du3, dv3 = r->dv3;
	int32_t xmin = r->xmin, xmax = r->xmax, y = r->ya, n = r->rows;
	uint32_t step = r->skip + 1;
	uint16_t *base = r->base;

	/* the rows that skip keeps, as gpuDrawPolyFT() with 22.10 fixed point */
	while ((y ^ phase) & r->skip) {
		if (!--n)
			return 1;
		y++;
		base += UNAI_ROW_BYTES / 2;
		x3 += dx3;
		x4 += dx4;
		u3 += du3;
		v3 += dv3;
	}
	n = (n + r->skip) >> r->skip;
	dx3 *= step;
	dx4 *= step;
	du3 *= step;
	dv3 *= step;
#ifdef PCSX_UNAI_ROWS_ASM
	if (!mode && il) {
		struct unai_rows_rv_il st = { { base, n, x3, x4, u3, v3, dx3, dx4, du3, dv3, xmin, xmax,
			du, dv, tba, umask, vmask, &lit.rows[0][0][0], y, (int32_t)step,
			(int32_t)(step * UNAI_ROW_BYTES), &lit }, 0 };
		unai_poly_4bpp_ld_rows_rv_il(&st);
		return st.drew ? 2 : 1;
	}
	if (!mode) {
		struct unai_rows_rv st = { base, n, x3, x4, u3, v3, dx3, dx4, du3, dv3, xmin, xmax,
			du, dv, tba, umask, vmask, &lit.rows[0][0][0], y, (int32_t)step,
			(int32_t)(step * UNAI_ROW_BYTES), &lit };
		unai_poly_4bpp_ld_rows_rv(&st);
		return 1;
	}
#endif
	int drew = 0;

	for (; n; n--, y += step, base += step * (UNAI_ROW_BYTES / 2),
	     x3 += dx3, x4 += dx4, u3 += du3, v3 += dv3) {
		int32_t xa = (x3 + 1023) >> 10, xb = (x4 + 1023) >> 10;
		int32_t f = (int32_t)((uint32_t)xa << 10) - x3;
		uint32_t u = u3, v = v3;
		/* products wrap as in the core loop on the target */
		if (f) {
			u += (int32_t)((uint32_t)du * f) >> 10;
			v += (int32_t)((uint32_t)dv * f) >> 10;
		}
		u += 512;
		v += 512;
		if (xmin > xa) {
			u += (uint32_t)du * (xmin - xa);
			v += (uint32_t)dv * (xmin - xa);
			xa = xmin;
		}
		if (xb > xmax)
			xb = xmax;
		if (xb > xa) {
			span_uv(mode, base + xa, xb - xa, tba, u, v << 1, du, dv * 2, umask, vmask, y);
			drew = il;
		}
	}
	return drew ? 2 : 1;
}

int unai_poly_4bpp_ld_rows(const struct unai_poly_rows *r, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4])
{
	return ld_rows(r, 0, inn, dither, 0, 0);
}

int unai_poly_4bpp_ld_rows_il(const struct unai_poly_rows_il *r, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4])
{
	return ld_rows(&r->r, r->phase, inn, dither, 1, 0);
}

/* The blended rows with the mode fixed */
static __attribute__((noinline)) UNAI_MORE_HOT_C int lb_rows1(const struct unai_poly_rows *r,
	const struct unai_poly_inn *inn, const int16_t (*dither)[4])
{
	return ld_rows(r, 0, inn, dither, 0, 1);
}

static __attribute__((noinline)) UNAI_MORE_HOT_C int lb_rows3(const struct unai_poly_rows *r,
	const struct unai_poly_inn *inn, const int16_t (*dither)[4])
{
	return ld_rows(r, 0, inn, dither, 0, 3);
}

int unai_poly_4bpp_lb_rows(const struct unai_poly_rows *r, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int mode)
{
	return mode == 1 ? lb_rows1(r, inn, dither) : lb_rows3(r, inn, dither);
}

#ifdef PCSX_UNAI_ROWS_ASM
_Static_assert(sizeof(void *) != 4 || (offsetof(struct unai_poly_ft_cmd, skip) == 40 &&
	offsetof(struct unai_poly_ft_cmd, inn) == 64 && offsetof(struct unai_poly_ft_cmd, stride) == 68 &&
	offsetof(struct unai_poly_ft_cmd, phase) == 80 && offsetof(struct unai_poly_ft_cmd, drew) == 84 &&
	offsetof(struct unai_poly_inn, u_inc) == 24),
	"unai_poly_ft_cmd offsets");

int unai_poly_ft_rv(const struct unai_poly_ft_cmd *c);
int unai_poly_ft_rv_il(struct unai_poly_ft_cmd *c);

/* From unai_poly_ft_rv() before the first half with rows, as
   unai_poly_4bpp_ld_rows() checks the table there */
UNAI_HOT_C void unai_poly_ft_lit(const struct unai_poly_ft_cmd *c)
{
	if (c->kind != UNAI_FT_LIT) {
		/* the core draws raw texels without the light table */
		lit_use_table(c->lit, c->inn->cba, 0x808080);
		return;
	}
	if (!unai_poly_checked) {
		lit_use(c->inn->cba, c->inn->bgr0888);
		if (lit.dither != c->dither)
			lit_rows(c->dither);
		unai_poly_checked = 1;
	}
}

static inline __attribute__((always_inline)) int poly_ft(struct unai_poly_ft_cmd *c,
	struct unai_poly_inn *inn, const int16_t (*dither)[4], const int il)
{
	if (c->skip > 1 || !(inn->mask_v00u & 1))
		return 0;
	c->dither = dither;
	c->tba = inn->tba;
	c->umask = (inn->mask_v00u & 0xff) >> 1;
	c->vmask = inn->mask_v00u >> 13;
	if (c->kind == UNAI_FT_LIT) {
		c->rows = &lit.rows[0][0][0];
		c->lit = &lit;
	} else {
		struct lit_table *t = c->kind == UNAI_FT_RAW ? &lit_raw : &unai_poly_lit_blend0;

		if (!t->rows[0][0][0])
			for (int i = 0; i < 64; i++)
				(&t->rows[0][0][0])[i] = t->e + 4 * 16;
		c->rows = &t->rows[0][0][0];
		c->lit = t;
	}
	c->inn = inn;
	if (!il)
		return unai_poly_ft_rv(c);
	c->drew = 0;
	int r = unai_poly_ft_rv_il(c);
	return r && c->drew ? 2 : r;
}

UNAI_HOT_C int unai_poly_ft(struct unai_poly_ft_cmd *c, struct unai_poly_inn *inn,
	const int16_t (*dither)[4])
{
	return poly_ft(c, inn, dither, 0);
}

int unai_poly_ft_il(struct unai_poly_ft_cmd *c, struct unai_poly_inn *inn,
	const int16_t (*dither)[4])
{
	return poly_ft(c, inn, dither, 1);
}
#endif


UNAI_HOT_C void unai_poly_fill(uint16_t *dst, uint32_t count, uint32_t color)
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

#ifdef PCSX_UNAI_PIE
static int gouraud_pie(uint16_t *dst, uint32_t count, uint32_t c0, uint32_t c1,
	uint32_t i0, uint32_t i1, const int16_t *dl, uint32_t mask);
#endif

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
#ifdef PCSX_UNAI_PIE
	/* From 24 pixels on, the steps of 8 pixels fit in 16 bits */
	if (count >= 24 && gouraud_pie(dst, count, c0, c1, i0, i1, dl, mask))
		return 1;
#endif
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

#ifdef PCSX_UNAI_PIE
/* State of unai_poly_4bpp_gd_esp_pie(): rows in the order the pass reads
   them, then 0x1f, 0xff and -8, the lights (stepped in place) and the
   scalars. Per component the rows are [shift], step +, step -, dither, -7,
   [left shift]. */
enum {
	ROW_R = 0, ROW_G = 4, ROW_B = 10, ROW_HIGH = 16, ROW_MASK = 17, ROWS = 18
};

struct gd_pie {
	int16_t row[ROWS][8];
	int16_t konst[3][8];
	uint16_t light[3][8];
	const uint8_t *tba;
	const uint16_t *cba;
	uint32_t u, v;
	int32_t u_inc, v_inc;
	uint32_t umask, vmask;
#ifdef PCSX_GPU_APPROX
	/* the pair pass with lighting per pair (unai_poly_esp_pie_a2.S): rows
	   and lights in the layout above, set by the pass from the ones above */
	int16_t a2_row[ROWS][8];
	int16_t a2_spare[3][8];
	uint16_t a2_light[3][8];
#endif
} __attribute__((aligned(16)));

/* offsets in unai_poly_esp_pie.S */
_Static_assert(offsetof(struct gd_pie, konst) == 18 * 16, "gd_pie constants");
_Static_assert(offsetof(struct gd_pie, light) == 21 * 16, "gd_pie lights");
_Static_assert(offsetof(struct gd_pie, tba) == 24 * 16, "gd_pie scalars");
_Static_assert(sizeof(void *) != 4 || offsetof(struct gd_pie, vmask) == 24 * 16 + 28,
	"gd_pie scalars");
#ifdef PCSX_GPU_APPROX
_Static_assert(sizeof(void *) != 4 || offsetof(struct gd_pie, a2_row) == 26 * 16, "gd_pie a2 rows");
#endif

unsigned unai_poly_4bpp_gd_esp_pie(uint16_t *dst, unsigned groups, struct gd_pie *st);
#ifdef PCSX_GPU_APPROX
/* unai_poly_esp_pie_ap.S: one texel per pixel pair */
unsigned unai_poly_4bpp_gd_esp_pie_ap(uint16_t *dst, unsigned groups, struct gd_pie *st);
unsigned unai_poly_4bpp_gd_esp_pie_k(uint16_t *dst, unsigned groups, struct gd_pie *st,
	unsigned k);
unsigned unai_poly_4bpp_gd_esp_pie_k_ap(uint16_t *dst, unsigned groups, struct gd_pie *st,
	unsigned k);
/* unai_poly_esp_pie_a2.S: also one lighting per pixel pair */
unsigned unai_poly_4bpp_gd_esp_pie_a2(uint16_t *dst, unsigned groups, struct gd_pie *st);
unsigned unai_poly_4bpp_gd_esp_pie_k_a2(uint16_t *dst, unsigned groups, struct gd_pie *st,
	unsigned k);
#endif

/* The state and the check's static buffers stay in PSRAM: internal RAM
   keeps the layout it has without the pass. */
static EXT_RAM_BSS_ATTR struct gd_pie gd_st;

/* State of unai_poly_gouraud_d_esp_pie(): r, g and b of pixels 0..7 minus
   0x8000, the dither values, 0x4210 | mask, then per pass the shift and
   mask rows of r, g and b and the steps of 8 pixels. */
struct gouraud_pie {
	int16_t r[8], g[8], b[8], d[8], k[8], row[6][8], step[3][8];
} __attribute__((aligned(16)));

void unai_poly_gouraud_d_esp_pie(uint16_t *dst, unsigned groups, const struct gouraud_pie *st,
	unsigned rest);

static EXT_RAM_BSS_ATTR struct gouraud_pie gp_st;
/* pie_ok: the pass is in use. The first span checks it on the drawing
   task; a mismatch keeps it off. With PCSX_GPU_APPROX pie_checked is 2
   during the check, which draws with the exact passes in every mode. */
static EXT_RAM_BSS_ATTR int pie_ok, pie_checked;

#ifndef CONFIG_PCSX_UNAI_PIE_OFF
#define CONFIG_PCSX_UNAI_PIE_OFF 0
#endif
/* Debug: read at run time, so that the code is the same with the pass off */
static volatile const int pie_off = CONFIG_PCSX_UNAI_PIE_OFF;

static void row_set(int16_t *row, int16_t value)
{
	for (int i = 0; i < 8; i++)
		row[i] = value;
}

static void pie_rows(void)
{
	row_set(gd_st.row[ROW_R + 3], -7);
	row_set(gd_st.row[ROW_G], -5);
	row_set(gd_st.row[ROW_G + 4], -7);
	row_set(gd_st.row[ROW_G + 5], 5);
	row_set(gd_st.row[ROW_B], -10);
	row_set(gd_st.row[ROW_B + 4], -7);
	row_set(gd_st.row[ROW_B + 5], 10);
	row_set(gd_st.row[ROW_HIGH], (int16_t)0x8000);
	row_set(gd_st.konst[0], 0x1f);
	row_set(gd_st.konst[1], 0xff);
	row_set(gd_st.konst[2], -8);
#ifdef PCSX_GPU_APPROX
	/* the constant rows of the pair pass */
	memcpy(gd_st.a2_row, gd_st.row, sizeof(gd_st.row));
#endif
	row_set(gp_st.row[0], -11);
	row_set(gp_st.row[1], 0x1f);
	row_set(gp_st.row[2], -6);
	row_set(gp_st.row[3], 0x3e0);
	row_set(gp_st.row[4], -1);
	row_set(gp_st.row[5], 0x7c00);
}

/* Draws an untextured Gouraud span with the pass: the first pixel in C when
   dst is not 4-byte aligned. Returns 0, drawing nothing, without the pass. */
static __attribute__((noinline)) int gouraud_pie(uint16_t *dst, uint32_t count, uint32_t c0,
	uint32_t c1, uint32_t i0, uint32_t i1, const int16_t *dl, uint32_t mask)
{
	u32a *st = (u32a *)&gp_st;
	unsigned x = ((uintptr_t)dst >> 1) & 3;

	if (__builtin_expect(!pie_checked, 0))
		unai_poly_check();
	if (!pie_ok)
		return 0;
	if ((uintptr_t)dst & 2) {
		uint32_t b = dl[x] * 16, rg = c0 + b * 0x10001;

		*dst++ = ((rg >> 11) & 0x1f) | ((rg >> 22) & 0x3e0) | (((c1 + b) >> 1) & 0x7c00) | mask;
		c0 += i0;
		c1 += i1;
		count--;
		x = (x + 1) & 3;
	}
	/* lanes as words of two pixels: r, g, b minus 0x8000, dither, XOR */
	uint32_t d01 = (uint16_t)(dl[x] * 16) | (uint32_t)dl[(x + 1) & 3] << 20;
	uint32_t d23 = (uint16_t)(dl[(x + 2) & 3] * 16) | (uint32_t)dl[(x + 3) & 3] << 20;
	for (int j = 0; j < 4; j++) {
		uint32_t a = c0 ^ 0x80008000, b = (c0 + i0) ^ 0x80008000;
		uint32_t e = c1 ^ 0x8000, f = (c1 + i1) ^ 0x8000;

		st[j] = (a & 0xffff) | b << 16;
		st[4 + j] = a >> 16 | (b & 0xffff0000);
		st[8 + j] = (e & 0xffff) | f << 16;
		st[12 + j] = j & 1 ? d23 : d01;
		st[16 + j] = (0x4210 | mask) * 0x10001;
		c0 += i0 * 2;
		c1 += i1 * 2;
	}
	/* steps of 8 pixels: c0 and c1 are now 8 pixels on */
	uint32_t sr = (uint16_t)(c0 - (uint16_t)gp_st.r[0] - 0x8000);
	uint32_t sg = (uint16_t)((c0 >> 16) - (uint16_t)gp_st.g[0] - 0x8000);
	uint32_t sb = (uint16_t)(c1 - (uint16_t)gp_st.b[0] - 0x8000);
	for (int j = 0; j < 4; j++) {
		st[44 + j] = sr * 0x10001;
		st[48 + j] = sg * 0x10001;
		st[52 + j] = sb * 0x10001;
	}
	unai_poly_gouraud_d_esp_pie(dst, count >> 3, &gp_st, count & 7);
	GTE_PIE_USED();
	return 1;
}

/* Two lanes per word: the per-span rows are stored as four words */
static inline uint32_t lanes(uint32_t lo, uint32_t hi)
{
	return (lo & 0xffff) | hi << 16;
}

static inline void row_words(int16_t *row, uint32_t w01, uint32_t w23)
{
	u32a *w = (u32a *)row;

	w[0] = w[2] = w01;
	w[1] = w[3] = w23;
}

/* Lights of pixels 0-7 from c and the step s, and the rows of 8 steps.
   The lights stay in 0..0x82ff, so with s < 0 every step of the low lane
   carries into the high lane: its step is one less. */
static inline void pie_light(uint16_t *light, int16_t *up, int16_t *down, uint32_t c,
	int32_t s)
{
	u32a *w = (u32a *)light;
	uint32_t p = lanes(c, c + (uint32_t)s);
	uint32_t step = lanes(2 * (uint32_t)s, 2 * (uint32_t)s - (s < 0));
	uint32_t s8 = (uint16_t)(8 * s) * 0x10001u, n8 = (uint16_t)(-8 * s) * 0x10001u;

	w[0] = p;
	w[1] = p += step;
	w[2] = p += step;
	w[3] = p + step;
	row_words(up, s < 0 ? 0 : s8, s < 0 ? 0 : s8);
	row_words(down, s < 0 ? n8 : 0, s < 0 ? n8 : 0);
}

/* Nonzero when the count pixels at dst may hold the CLUT or a texel of
   the span: bytes 0..umask of the rows r * UNAI_ROW_BYTES from tba, r * 2048
   <= vmask. The
   vector pass reads the sources of eight pixels before it writes them; the
   C loop reads each source after the writes before it. */
static int pie_overlap(const uint16_t *dst, uint32_t count, const uint8_t *tba,
	const uint16_t *cba, uint32_t umask, uint32_t vmask)
{
	uintptr_t d0 = (uintptr_t)dst, d1 = d0 + 2 * count, t = (uintptr_t)tba, off;
	uint32_t col;

	if (d0 < (uintptr_t)(cba + 16) && (uintptr_t)cba < d1)
		return 1;
	if (d1 <= t || d0 > t + UNAI_TEXEL_ROW(vmask) + umask)
		return 0;
	if (d0 <= t)
		return 1;
	/* columns col.. of row off / UNAI_ROW_BYTES, then from 0 in the next row */
	off = d0 - t;
	col = off % UNAI_ROW_BYTES;
	return col <= umask || (col + 2 * count > UNAI_ROW_BYTES &&
		off / UNAI_ROW_BYTES * UNAI_ROW_BYTES + UNAI_ROW_BYTES <= UNAI_TEXEL_ROW(vmask));
}

/* Pixels the vector pass draws from dst (4-byte aligned), a multiple of 8 */
static uint32_t gd_pie(uint16_t *dst, uint32_t count, const uint8_t *tba,
	const uint16_t *cba, uint32_t u, uint32_t v, int32_t u_inc, int32_t v_inc,
	uint32_t umask, uint32_t vmask, uint32_t c0, uint32_t c1, uint32_t i0, uint32_t i1,
	uint32_t dw, uint32_t mask)
{
	struct gd_pie *st = &gd_st;
	int32_t sr = (int16_t)i0, sg = (int16_t)((i0 >> 16) + (sr < 0)), sb = (int16_t)i1;

	uint32_t d01 = lanes((uint32_t)(int8_t)dw, (uint32_t)(int8_t)(dw >> 8));
	uint32_t d23 = lanes((uint32_t)(int8_t)(dw >> 16), (uint32_t)(int8_t)(dw >> 24));
	uint32_t m = (mask & 0xffff) * 0x10001u;

	row_words(st->row[ROW_R + 2], d01, d23);
	row_words(st->row[ROW_G + 3], d01, d23);
	row_words(st->row[ROW_B + 3], d01, d23);
	if (*(u32a *)st->row[ROW_MASK] != m)
		row_words(st->row[ROW_MASK], m, m);
	pie_light(st->light[0], st->row[ROW_R], st->row[ROW_R + 1], c0 & 0xffff, sr);
	pie_light(st->light[1], st->row[ROW_G + 1], st->row[ROW_G + 2], c0 >> 16, sg);
	pie_light(st->light[2], st->row[ROW_B + 1], st->row[ROW_B + 2], c1 & 0xffff, sb);
	st->tba = tba;
	st->cba = cba;
	st->u = u;
	st->v = v;
	st->u_inc = u_inc;
	st->v_inc = v_inc;
	st->umask = umask;
	st->vmask = vmask;
#ifdef PCSX_GPU_APPROX
	unsigned done = !__atomic_load_n(&pcsx_gpu_approx, __ATOMIC_RELAXED) || pie_checked != 1 ?
		unai_poly_4bpp_gd_esp_pie(dst, count >> 3, st) :
		__atomic_load_n(&pcsx_gpu_approx_light, __ATOMIC_RELAXED) ?
		unai_poly_4bpp_gd_esp_pie_a2(dst, count >> 3, st) :
		unai_poly_4bpp_gd_esp_pie_ap(dst, count >> 3, st);
#else
	unsigned done = unai_poly_4bpp_gd_esp_pie(dst, count >> 3, st);
#endif

	GTE_PIE_USED();
	return 8 * done;
}
#endif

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
#define GD_PIXEL() do { \
	/* gpuLightingTXTGouraudDither() on each component scaled to 0..31 */ \
	uint32_t s = cba[tba[((u >> 11) & umask) + UNAI_TEXEL_ROW(v & vmask)] >> ((u >> 8) & 4) & 15]; \
	int32_t d = (int8_t)dw; \
	if (s) { \
		int32_t r = (int32_t)((s & 0x1f) * ((c0 >> 8) & 0xff)) + d; \
		int32_t g = (int32_t)(((s >> 5) & 0x1f) * (c0 >> 24)) + d; \
		int32_t b = (int32_t)(((s >> 10) & 0x1f) * ((c1 >> 8) & 0xff)) + d; \
		*dst = max0(r) >> 7 | (max0(g) >> 7) << 5 | (max0(b) >> 7) << 10 | \
			(s & 0x8000) | mask; \
	} \
	dst++; \
	dw = dw >> 8 | dw << 24; \
	u += u_inc; \
	v += v_inc; \
	c0 += i0; \
	c1 += i1; \
} while (0)
#ifdef PCSX_UNAI_PIE
	/* Passes of 8 pixels from a 4-byte aligned pixel; the rest, and a pass
	   with a transparent texel, in C. The pass keeps the ranges checked
	   above: lights in 0..0x82ff, so the carry from r into g is the same
	   at every pixel. Setting up a span costs about one pass. A span over
	   its CLUT or texels stays in C. */
	if (__builtin_expect(!pie_checked, 0))
		unai_poly_check();
	if (pie_ok && count >= 16u + (((uintptr_t)dst >> 1) & 1) &&
	    !pie_overlap(dst, count, tba, cba, umask, vmask)) {
		if ((uintptr_t)dst & 2) {
			GD_PIXEL();
			count--;
		}
		uint32_t n = gd_pie(dst, count, tba, cba, u, v, u_inc, v_inc, umask, vmask, c0, c1,
			i0, i1, dw, mask);
		dst += n;
		u += u_inc * n;
		v += v_inc * n;
		c0 += i0 * n;
		c1 += i1 * n;
		count -= n;
		if (!count)
			return 1;
	}
#endif
	do
		GD_PIXEL();
	while (--count);
#undef GD_PIXEL
	return 1;
}

#ifdef PCSX_UNAI_ROWS_ASM
_Static_assert(sizeof(void *) != 4 || (offsetof(struct unai_poly_gt_cmd, inn) == 40 &&
	offsetof(struct unai_poly_gt_cmd, dw) == 44 && offsetof(struct unai_poly_gt_cmd, pie) == 60 &&
	offsetof(struct unai_poly_gt_cmd, tex_end) == 72 && offsetof(struct unai_poly_gt_cmd, phase) == 76 &&
	offsetof(struct unai_poly_gt_cmd, drew) == 80 &&
#ifdef PCSX_GPU_APPROX
	offsetof(struct unai_poly_gt_cmd, pie_k) == 84 &&
#endif
	offsetof(struct unai_poly_inn, u) == 8 &&
	offsetof(struct unai_poly_inn, gcol) == 40 && offsetof(struct unai_poly_inn, ginc) == 48),
	"unai_poly_gt_cmd offsets");

static inline __attribute__((always_inline)) void poly_gt(struct unai_poly_gt_cmd *c,
	const uint32_t dither_words[4], const int il)
{
	struct unai_poly_inn *inn = c->inn;

	for (int y = 0; y < 4; y++)
		c->dw[y] = dither_words[y];
	c->umask = (inn->mask_v00u & 0xff) >> 1;
	c->vmask = inn->mask_v00u >> 13;
	c->tex_end = UNAI_TEXEL_ROW(c->vmask) + c->umask;
	c->pie = 0;
	if (il)
		c->drew = 0;
#ifdef PCSX_UNAI_PIE
	if (__builtin_expect(!pie_checked, 0))
		unai_poly_check();
	if (pie_ok) {
		/* the rows set once per command; unai_poly_gt_rv() sets the rest */
		struct gd_pie *st = &gd_st;

		if (*(u32a *)st->row[ROW_MASK])
			row_words(st->row[ROW_MASK], 0, 0);
		st->tba = inn->tba;
		st->cba = inn->cba;
		st->umask = c->umask;
		st->vmask = c->vmask;
		c->pie = st;
#ifdef PCSX_GPU_APPROX
		/* the pass of this command's spans */
		c->pie_k = !__atomic_load_n(&pcsx_gpu_approx, __ATOMIC_RELAXED) ?
			(void *)unai_poly_4bpp_gd_esp_pie_k :
			__atomic_load_n(&pcsx_gpu_approx_light, __ATOMIC_RELAXED) ?
			(void *)unai_poly_4bpp_gd_esp_pie_k_a2 : (void *)unai_poly_4bpp_gd_esp_pie_k_ap;
#endif
	}
#endif
	if (il)
		unai_poly_gt_rv_il(c);
	else
		unai_poly_gt_rv(c);
}

void unai_poly_gt(struct unai_poly_gt_cmd *c, const uint32_t dither_words[4])
{
	poly_gt(c, dither_words, 0);
	GTE_PIE_USED();
}

void unai_poly_gt_il(struct unai_poly_gt_cmd *c, const uint32_t dither_words[4])
{
	poly_gt(c, dither_words, 1);
	GTE_PIE_USED();
}
#endif

#ifdef PCSX_UNAI_PIE
#define CHECK_ROW 2048
#define CHECK_TEX (4 * CHECK_ROW)
#define CHECK_PIXELS 104

static EXT_RAM_BSS_ATTR uint32_t seed;

static uint32_t next(void)
{
	seed = seed * 1664525 + 1013904223;
	return seed;
}

/* A start in 0..0x82ff and a step that keeps count pixels in range; the
   first spans take the ends. */
static void light(unsigned n, uint32_t count, uint32_t *c, int32_t *s)
{
	uint32_t a = n < 4 ? (n & 1 ? 0x82ff : 0) : next() % 0x8300;
	uint32_t b = n < 4 ? (n & 2 ? 0x82ff : 0) : next() % 0x8300;

	*c = a;
	*s = count > 1 ? ((int32_t)b - (int32_t)a) / (int32_t)(count - 1) : (int32_t)(next() % 512) - 256;
}

/* Span n of the check into out[] at offset off; pie selects the path. */
static int check_span(unsigned n, const uint8_t *tex, uint16_t *clut, uint16_t *out, int pie,
	uint64_t *cycles, uint32_t *pixels)
{
	static const int16_t levels[8] = {-64, -48, -32, -16, 0, 16, 32, 48};
	static EXT_RAM_BSS_ATTR int16_t dither[4][4];
	static EXT_RAM_BSS_ATTR struct unai_poly_inn inn;
	static EXT_RAM_BSS_ATTR uint32_t count, off, mask;
	uint32_t cr, cg, cb;
	int32_t sr, sg, sb;

	if (!pie) {
		/* a new span; the PIE run repeats it */
		count = n < 8 ? 64 + n : n < 16 ? 16 + (n & 1) : 1 + next() % (CHECK_PIXELS - 8);
		off = next() & 3;
		mask = next() & 0x8000;
		for (int i = 0; i < 16; i++)
			clut[i] = n < 8 ? (n & 4 ? 0xffff : 0x7fff) : (uint16_t)(next() | 1);
		/* some spans with transparent texels */
		if (n >= 16 && !(n & 7))
			clut[next() & 15] = 0;
		for (int y = 0; y < 4; y++)
			for (int x = 0; x < 4; x++)
				dither[y][x] = n < 8 ? levels[n & 1 ? 7 : 0] : levels[next() & 7];
		light(n, count, &cr, &sr);
		light(n, count, &cg, &sg);
		light(n, count, &cb, &sb);
		memset(&inn, 0, sizeof(inn));
		inn.tba = tex;
		inn.cba = clut;
		inn.u = next();
		inn.v = next() & 0xfffff;
		inn.u_inc = (int32_t)(next() % 8192) - 4096;
		inn.v_inc = (int32_t)(next() % 2048) - 1024;
		inn.mask_v00u = 0x1800u << 13 | 0x3f << 1 | 1;
		inn.gcol[0] = cr | cg << 16;
		inn.gcol[1] = cb;
		inn.ginc[0] = (uint32_t)(uint16_t)sr | (uint32_t)(sg - (sr < 0)) << 16;
		inn.ginc[1] = (uint16_t)sb;
	}
	for (int i = 0; i < CHECK_PIXELS + 8; i++)
		out[i] = (uint16_t)(0xa5a5 + i);
	pie_ok = pie;
	uint32_t t = NOW();
	int done = unai_poly_4bpp_gd(out + 4 + off, count, &inn, dither, n & 3, mask);
	*cycles += NOW() - t;
	pie_ok = 0;
	*pixels += count;
	return done;
}

/* Untextured Gouraud span n of the check into out[] at offset off, 24 or
   more pixels in range; pie selects the path. */
static int check_gspan(unsigned n, uint16_t *out, int pie, uint64_t *cycles, uint32_t *pixels)
{
	static const int16_t levels[8] = {-64, -48, -32, -16, 0, 16, 32, 48};
	static EXT_RAM_BSS_ATTR int16_t dither[4][4];
	static EXT_RAM_BSS_ATTR struct unai_poly_inn inn;
	static EXT_RAM_BSS_ATTR uint32_t count, off, mask;

	if (!pie) {
		uint32_t c[3];
		int32_t s[3];

		count = 24 + next() % (CHECK_PIXELS - 24);
		off = next() & 3;
		mask = next() & 0x8000;
		for (int y = 0; y < 4; y++)
			for (int x = 0; x < 4; x++)
				dither[y][x] = levels[next() & 7];
		/* starts and ends in 1024..64767; the first spans take the ends */
		for (int k = 0; k < 3; k++) {
			uint32_t a = n < 4 ? (n & 1 ? 64767 : 1024) : 1024 + next() % 63744;
			uint32_t b = n < 4 ? (n & 2 ? 64767 : 1024) : 1024 + next() % 63744;

			c[k] = a;
			s[k] = ((int32_t)b - (int32_t)a) / (int32_t)(count - 1);
		}
		memset(&inn, 0, sizeof(inn));
		inn.gcol[0] = c[0] | c[1] << 16;
		inn.gcol[1] = c[2];
		inn.ginc[0] = (uint32_t)(uint16_t)s[0] | (uint32_t)(s[1] - (s[0] < 0)) << 16;
		inn.ginc[1] = (uint16_t)s[2];
	}
	for (int i = 0; i < CHECK_PIXELS + 8; i++)
		out[i] = (uint16_t)(0xa5a5 + i);
	pie_ok = pie;
	uint32_t t = NOW();
	int done = unai_poly_gouraud_d(out + 4 + off, count, &inn, dither, n & 3, mask);
	*cycles += NOW() - t;
	pie_ok = 0;
	*pixels += count;
	return done;
}

/* 1 when the passes matched the C loops on every span, 0 on a mismatch, -1
   without memory for the test texture. */
static int check_once(unsigned spans)
{
	uint8_t *tex = malloc(CHECK_TEX);
	static EXT_RAM_BSS_ATTR uint16_t clut[16] __attribute__((aligned(32)));
	static EXT_RAM_BSS_ATTR uint16_t c_out[CHECK_PIXELS + 8] __attribute__((aligned(16)));
	static EXT_RAM_BSS_ATTR uint16_t pie_out[CHECK_PIXELS + 8] __attribute__((aligned(16)));
	uint64_t cycles[2] = {0};
	uint32_t pixels = 0, drawn = 0;
	int64_t start = esp_timer_get_time();
	int passed = 1;

	if (!tex) {
		LOGE("PIE check skipped: no memory; the C loop draws");
		return -1;
	}
	seed = 1;
	for (unsigned i = 0; i < CHECK_TEX; i++)
		tex[i] = (uint8_t)next();
	pie_rows();
	for (unsigned n = 0; n < spans; n++) {
		uint32_t dummy = 0;
		int c_done = check_span(n, tex, clut, c_out, 0, &cycles[0], &pixels);
		/* Each rounding mode in turn: the pass selects its own. */
		uint32_t cfg = pie_cfg_check_begin(n % 8);
		int pie_done = check_span(n, tex, clut, pie_out, 1, &cycles[1], &dummy);
		int kept = pie_cfg_check_end(cfg, n % 8);

		drawn += c_done;
		if (!passed || (kept && c_done == pie_done && !memcmp(c_out, pie_out, sizeof(c_out))))
			continue;
		if (!kept)
			LOGE("PIE check failed: span %u: CFG changed", n);
		for (unsigned i = 0; i < CHECK_PIXELS + 8; i++)
			if (c_out[i] != pie_out[i]) {
				LOGE("PIE check failed: span %u halfword %u: %04x, expected %04x (done %d/%d)",
					n, i, pie_out[i], c_out[i], pie_done, c_done);
				break;
			}
		passed = 0;
	}
	free(tex);
	uint64_t gcycles[2] = {0};
	uint32_t gpixels = 0;
	for (unsigned n = 0; n < spans; n++) {
		uint32_t dummy = 0;
		int c_done = check_gspan(n, c_out, 0, &gcycles[0], &gpixels);
		uint32_t cfg = pie_cfg_check_begin(n % 8);
		int pie_done = check_gspan(n, pie_out, 1, &gcycles[1], &dummy);
		int kept = pie_cfg_check_end(cfg, n % 8);

		if (!passed || (kept && c_done && pie_done && !memcmp(c_out, pie_out, sizeof(c_out))))
			continue;
		if (!kept)
			LOGE("PIE check failed: Gouraud span %u: CFG changed", n);
		for (unsigned i = 0; i < CHECK_PIXELS + 8; i++)
			if (c_out[i] != pie_out[i]) {
				LOGE("PIE check failed: Gouraud span %u halfword %u: %04x, expected %04x",
					n, i, pie_out[i], c_out[i]);
				break;
			}
		passed = 0;
	}
	LOGI("PIE check: %u untextured Gouraud spans, %u pixels; cycles per pixel C %u.%02u, "
		"vector %u.%02u", spans, (unsigned)gpixels,
		(unsigned)(gcycles[0] / gpixels), (unsigned)(gcycles[0] * 100 / gpixels % 100),
		(unsigned)(gcycles[1] / gpixels), (unsigned)(gcycles[1] * 100 / gpixels % 100));
	if (drawn < spans / 2) {
		LOGE("PIE check: %u of %u spans drawn", (unsigned)drawn, spans);
		return 0;
	}
	LOGI("PIE check: %u spans, %u pixels in %u us; cycles per pixel C %u.%02u, vector %u.%02u; "
		"8 rounding modes (%s)", spans, (unsigned)pixels, (unsigned)(esp_timer_get_time() - start),
		(unsigned)(cycles[0] / pixels), (unsigned)(cycles[0] * 100 / pixels % 100),
		(unsigned)(cycles[1] / pixels), (unsigned)(cycles[1] * 100 / pixels % 100),
		passed ? "passed" : "failed");
	return passed;
}
#endif

#if defined(PCSX_UNAI_ROWS_ASM) && defined(PCSX_UNAI_PIE)
int32_t unai_poly_fill_half_call(struct lit_table *t, int start);

/* The PIE fill of the rows assembly against lit_color(): both halves,
   lights at the range ends and mixed, CLUT colors 0, 0xffff, 0x8000,
   0x7fff and pseudo-random ones. Returns 1 when every entry matches. */
static int fill_check(void)
{
	static EXT_RAM_BSS_ATTR struct lit_table t;
	static const uint32_t bgrs[] = {0, 0x808080, 0xffffff, 0x01ff7f, 0x7f2a05, 0xfe0180};
	static const int rows[4] = {0, 16, 64, 80};
	uint32_t seed = 1, cycles = 0;
	unsigned fills = 0;

	for (unsigned k = 0; k < sizeof(bgrs) / sizeof(bgrs[0]); k++) {
		for (int start = 0; start <= 32; start += 32) {
			memset(&t, 0, sizeof(t));
			for (int c = 0; c < 16; c++) {
				seed = seed * 1103515245u + 12345u;
				t.clut[c] = c == 0 ? 0 : c == 1 ? 0xffff : c == 2 ? 0x8000 : c == 3 ? 0x7fff
					: (uint16_t)(seed >> 16);
			}
			t.bgr = bgrs[k];
			uint32_t t0 = NOW();
			unai_poly_fill_half_call(&t, start);
			cycles += NOW() - t0;
			fills++;
			if (t.nfilled != 1 || t.filled[0] != 64 + start) {
				LOGE("PIE fill check failed: light %06x half %d: filled list", (unsigned)t.bgr, start);
				return 0;
			}
			for (int c = 0; c < 16; c++) {
				uint32_t s = t.clut[c];
				int32_t r = (s & 0x001f) * (t.bgr & 0xff), g = (s & 0x03e0) * ((t.bgr >> 8) & 0xff),
					b = (s & 0x7c00) * ((t.bgr >> 16) & 0xff);

				for (int i = 0; i < 4; i++) {
					int32_t want = s ? lit_color(s, r, g, b, start - 64 + rows[i]) : (int32_t)LIT_SKIP;
					int32_t got = t.e[start + rows[i] + c], other = t.e[(32 - start) + rows[i] + c];

					if (got != want || other) {
						LOGE("PIE fill check failed: light %06x half %d color %d row %d: %08x, "
							"expected %08x", (unsigned)t.bgr, start, c, i, (unsigned)got,
							(unsigned)want);
						return 0;
					}
				}
			}
		}
	}
	LOGI("PIE fill check: %u fills, %u cycles each", fills, cycles / fills);
	return 1;
}
#endif

int unai_poly_check(void)
{
#ifdef PCSX_UNAI_PIE
	/* the check draws its spans through unai_poly_4bpp_gd() and
	   unai_poly_gouraud_d() */
#ifdef PCSX_GPU_APPROX
	pie_checked = 2;
#else
	pie_checked = 1;
#endif
#if CONFIG_PCSX_UNAI_PIE_LONG_CHECK
	int passed = check_once(100000);
#else
	int passed = check_once(64);
#endif
#ifdef PCSX_GPU_APPROX
	pie_checked = 1;
#endif
	pie_ok = passed > 0 && !pie_off;
#ifdef PCSX_UNAI_ROWS_ASM
	/* the rows assembly fills its light tables with PIE when this passes;
	   else with the scalar fill */
	unai_poly_fill_pie = pie_ok && fill_check();
#endif
	return pie_ok;
#else
	return 0;
#endif
}
