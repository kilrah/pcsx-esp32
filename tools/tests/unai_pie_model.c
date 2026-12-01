/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* unai_poly.c with its PIE passes replaced by a C model of
   unai_poly_esp_pie.S: the same state offsets, row order and lane
   operations, with saturating 16-bit lanes. LOGICAL=1 models right shifts
   of esp.vsld.16 as logical, else arithmetic; the pass must match the C
   loop with either. Runs unai_poly_check() on host. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "unai_poly.c"

#ifndef LOGICAL
#define LOGICAL 0
#endif

/* CFG as the pass leaves it. CFG_BROKEN 1: the pass keeps the caller's
   rounding mode and rounds right shifts up in modes 1-6; 2: it does not
   write CFG back. */
#ifndef CFG_BROKEN
#define CFG_BROKEN 0
#endif
static uint32_t cfg = 0x103;

uint32_t pie_cfg_read(void)
{
	return cfg;
}

void pie_cfg_write(uint32_t v)
{
	cfg = v & PIE_CFG_WRITABLE;
}

typedef struct { int16_t l[8]; } vec;

static int16_t sat16(int32_t x)
{
	return x > 32767 ? 32767 : x < -32768 ? -32768 : (int16_t)x;
}

static vec vld(const uint8_t *st, unsigned *off)
{
	vec v;
	memcpy(&v, st + *off, 16);
	*off += 16;
	return v;
}

static vec vsld(vec x, vec s)
{
	vec r;
	for (int i = 0; i < 8; i++) {
		int sh = s.l[i];
		if (sh >= 0) {
			r.l[i] = sat16((int32_t)x.l[i] << sh);
			continue;
		}
		int32_t up = (cfg & PIE_CFG_VXRM) && (cfg & PIE_CFG_VXRM) != 0x70 ? (1 << -sh) - 1 : 0;
		r.l[i] = LOGICAL ? (int16_t)(((uint16_t)x.l[i] + up) >> -sh) :
			(int16_t)((x.l[i] + up) >> -sh);
	}
	return r;
}

#define LANES(name, expr) \
static vec name(vec a, vec b) \
{ \
	vec r; \
	for (int i = 0; i < 8; i++) { \
		int32_t x = a.l[i], y = b.l[i]; \
		uint32_t ux = (uint16_t)a.l[i], uy = (uint16_t)b.l[i]; \
		(void)x; (void)y; (void)ux; (void)uy; \
		r.l[i] = (int16_t)(expr); \
	} \
	return r; \
}
LANES(andq, x & y)
LANES(orq, x | y)
LANES(xorq, x ^ y)
LANES(vmul, sat16(x * y))
LANES(vadds, sat16(x + y))
LANES(vaddu, ux + uy > 0xffff ? 0xffff : ux + uy)
LANES(vsubu, ux < uy ? 0 : ux - uy)

static vec vsat(vec x, int16_t lo, int16_t hi)
{
	for (int i = 0; i < 8; i++)
		x.l[i] = x.l[i] < lo ? lo : x.l[i] > hi ? hi : x.l[i];
	return x;
}

/* One component: lights in memory at *loff, stepped and stored back */
static vec component(uint8_t *st, unsigned *off, unsigned *loff, vec s, vec k1f, vec kff,
	vec m8, int shift)
{
	vec light;
	memcpy(&light, st + *loff, 16);
	vec f = shift ? andq(vsld(s, vld(st, off)), k1f) : andq(s, k1f);
	vec l = andq(vsld(light, m8), kff);
	vec p = vmul(f, l);
	light = vaddu(light, vld(st, off));
	light = vsubu(light, vld(st, off));
	memcpy(st + *loff, &light, 16);
	*loff += 16;
	p = vadds(p, vld(st, off));
	p = vsat(p, 0, 4095);
	p = vsld(p, vld(st, off));
	return shift ? vsld(p, vld(st, off)) : p;
}

/* blend8 of unai_poly_esp_pie.S: lanes with bit 15 blended over dst with
   blending mode 0, the others as they are */
static void blend8(uint16_t *dst, vec *q1, int bm)
{
	for (int k = 0; k < 8; k++) {
		uint32_t s = (uint16_t)q1->l[k], d = dst[k], o;

		if (!(s & 0x8000))
			continue;
		(void)bm;
		o = ((d & 0x7bde) + (s & 0x7bde)) >> 1;
		q1->l[k] = (int16_t)(o | 0x8000);
	}
}

static unsigned pass(uint16_t *dst, unsigned groups, struct gd_pie *pst, int bm)
{
	uint8_t *st = (uint8_t *)pst;
	unsigned off = 18 * 16, done = 0;
	vec k1f = vld(st, &off), kff = vld(st, &off), m8 = vld(st, &off);
	const uint8_t *tex = pst->tba;
	const uint16_t *clut = pst->cba;
	uint32_t u = pst->u, v = pst->v, umask = pst->umask, vmask = pst->vmask;
	int32_t u_inc = pst->u_inc, v_inc = pst->v_inc;

	assert(!((uintptr_t)st & 15) && !((uintptr_t)dst & 3));
	for (; done < groups; done++) {
		vec s;
		for (int k = 0; k < 8; k++) {
			uint32_t t = tex[((u >> 11) & umask) + (v & vmask)] >> ((u >> 8) & 4) & 15;
			uint16_t c = clut[t];
			u += u_inc;
			v += v_inc;
			if (!c)
				return done;
			s.l[k] = (int16_t)c;
		}
		unsigned loff = 21 * 16;
		off = 0;
		vec q1 = component(st, &off, &loff, s, k1f, kff, m8, 0);
		q1 = orq(q1, component(st, &off, &loff, s, k1f, kff, m8, 1));
		q1 = orq(q1, component(st, &off, &loff, s, k1f, kff, m8, 1));
		q1 = orq(q1, andq(s, vld(st, &off)));
		q1 = orq(q1, vld(st, &off));
		assert(off == 18 * 16 && loff == 24 * 16);
		if (bm >= 0)
			blend8(dst, &q1, bm);
		memcpy(dst, &q1, 16);
		dst += 8;
	}
	return done;
}

/* Eight pixels of unai_poly_gouraud_d_esp_pie() from r, g, b and the rows */
static vec gpass(const uint8_t *st, vec r, vec g, vec b, vec d, vec k)
{
	unsigned off = 5 * 16;
	vec sh, mask, o;

	/* the shift and mask rows in the order the pass loads them */
	sh = vld(st, &off);
	mask = vld(st, &off);
	o = andq(vsld(vadds(r, d), sh), mask);
	sh = vld(st, &off);
	mask = vld(st, &off);
	o = orq(o, andq(vsld(vadds(g, d), sh), mask));
	sh = vld(st, &off);
	mask = vld(st, &off);
	o = orq(o, andq(vsld(vadds(b, d), sh), mask));
	return xorq(o, k);
}

void unai_poly_gouraud_d_esp_pie(uint16_t *dst, unsigned groups, const struct gouraud_pie *pst,
	unsigned rest)
{
	const uint8_t *st = (const uint8_t *)pst;
	unsigned off = 0;
	uint32_t entry = cfg;
	vec r = vld(st, &off), g = vld(st, &off), b = vld(st, &off), d = vld(st, &off);
	vec k = vld(st, &off);

	assert(!((uintptr_t)st & 15) && !((uintptr_t)dst & 3) && groups && rest < 8);
	if (CFG_BROKEN != 1)
		cfg &= ~PIE_CFG_VXRM;
	for (; groups; groups--, dst += 8) {
		vec o = gpass(st, r, g, b, d, k);
		memcpy(dst, &o, 16);
		off = 11 * 16;
		r = vadds(r, vld(st, &off));
		g = vadds(g, vld(st, &off));
		b = vadds(b, vld(st, &off));
	}
	if (rest) {
		vec o = gpass(st, r, g, b, d, k);
		memcpy(dst, &o, 2 * rest);
	}
	if (CFG_BROKEN != 2)
		cfg = entry;
}

/* the pass with the rounding mode FLOOR and CFG written back, as the entry
   of unai_poly_esp_pie.S; bm: the blending mode of the blended forms or -1 */
static unsigned entry_pass(uint16_t *dst, unsigned groups, struct gd_pie *pst, int bm)
{
	uint32_t entry = cfg;

	if (CFG_BROKEN != 1)
		cfg &= ~PIE_CFG_VXRM;
	unsigned done = pass(dst, groups, pst, bm);
	if (CFG_BROKEN != 2)
		cfg = entry;
	return done;
}

unsigned unai_poly_4bpp_gd_esp_pie(uint16_t *dst, unsigned groups, struct gd_pie *pst)
{
	return entry_pass(dst, groups, pst, -1);
}

unsigned unai_poly_4bpp_gd_esp_pie_b0(uint16_t *dst, unsigned groups, struct gd_pie *pst)
{
	return entry_pass(dst, groups, pst, 0);
}

#ifdef PCSX_GPU_APPROX
/* GPU Approx: pair passes that differ from the C loop; the check must not
   draw with them in any mode */
int pcsx_gpu_approx, pcsx_gpu_approx_light;
static unsigned pair_calls;

static unsigned pair_pass(uint16_t *dst, unsigned groups)
{
	pair_calls++;
	for (unsigned i = 0; i < 8 * groups; i++)
		dst[i] = 0x1234;
	return groups;
}

unsigned unai_poly_4bpp_gd_esp_pie_ap(uint16_t *dst, unsigned groups, struct gd_pie *pst)
{
	(void)pst;
	return pair_pass(dst, groups);
}

unsigned unai_poly_4bpp_gd_esp_pie_a2(uint16_t *dst, unsigned groups, struct gd_pie *pst)
{
	(void)pst;
	return pair_pass(dst, groups);
}
#endif

/* unai_poly_lit8_pie.S: lanes of products, the dither value added,
   clamped to 0..4095, shifted right 7 and to the field */
void unai_poly_lit8_fill_pie(uint16_t (*t)[96], const struct unai_lit8_k *k, uint32_t need)
{
	for (int d = 0; d < 8; d++) {
		if (!(need >> d & 1))
			continue;
		for (int c = 0; c < 3; c++)
			for (int s = 0; s < 32; s++) {
				int32_t x = k->s[s] * k->light[c] + k->dv[d];
				x = x < 0 ? 0 : x > 4095 ? 4095 : x;
				t[d][c * 32 + s] = (uint16_t)((x >> -k->right[0]) << k->pos[c][0]);
			}
	}
}

/* The pair fill: the lanes of both dither values of the pair, zipped */
void unai_poly_lit8p_fill_pie(uint32_t (*t)[96], const struct unai_lit8_k *k, uint32_t need)
{
	for (int d = 0; d < 4; d++) {
		if (!(need >> d & 1))
			continue;
		for (int c = 0; c < 3; c++)
			for (int s = 0; s < 32; s++) {
				uint32_t e = 0;
				for (int h = 0; h < 2; h++) {
					int32_t x = k->s[s] * k->light[c] + k->pdv[d][h];
					x = x < 0 ? 0 : x > 4095 ? 4095 : x;
					e |= (uint32_t)(uint16_t)((x >> -k->right[0]) << k->pos[c][0]) << 16 * h;
				}
				t[d][c * 32 + s] = e;
			}
	}
}

int main(void)
{
#ifdef PCSX_GPU_APPROX
	/* steps of Off, Auto, Auto+ and Full with and without pair lighting,
	   set before the first span as the menu sets the saved mode */
	static const int modes[][2] = {{0, 0}, {512, 0}, {1024, 1}, {-1, 0}, {-1, 1}};
	for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		pcsx_gpu_approx = modes[i][0];
		pcsx_gpu_approx_light = modes[i][1];
		pie_checked = 0;
		pie_ok = 0;
		assert(unai_poly_check() == 1 && cfg == 0x103 && !pair_calls);
	}
	/* after the check a span takes the pair pass */
	{
		static uint16_t clut[16], out[64];
		static uint8_t tex[4 * UNAI_ROW_BYTES];
		struct unai_poly_inn inn = {0};
		int16_t dither[4][4] = {{0}};

		for (int i = 0; i < 16; i++)
			clut[i] = 0x7fff;
		inn.tba = tex;
		inn.cba = clut;
		inn.mask_v00u = 1;
		inn.gcol[0] = 0x40004000;
		inn.gcol[1] = 0x4000;
		assert(unai_poly_4bpp_gd(out, 32, &inn, dither, 0, 0) && pair_calls == 1);
	}
	printf("PASS unai PIE model with GPU Approx%s\n", LOGICAL ? " (logical right shifts)" : "");
	return 0;
#endif
#if CFG_BROKEN
	/* the check runs the pass in each rounding mode and restores CFG */
	assert(unai_poly_check() == 0 && cfg == 0x103);
	printf("PASS unai PIE model, CFG_BROKEN %d\n", CFG_BROKEN);
	return 0;
#endif
	/* the pass matched the C loop and is in use */
	assert(unai_poly_check() == 1 && cfg == 0x103);
	printf("PASS unai PIE model%s\n", LOGICAL ? " (logical right shifts)" : "");
	return 0;
}
