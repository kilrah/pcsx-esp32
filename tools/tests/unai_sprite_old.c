/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* 4 and 8 bpp UNAI sprites without lighting, blending or mask bits, as
   gpuSpriteDriverFn() draws them, for spans that need no texture window
   masking and do not overlap their texture or CLUT. */

#include <string.h>

#include "unai_sprite.h"

#define ROW	1024	/* VRAM halfwords per row */

typedef uint32_t __attribute__((may_alias)) u32a;

/* Returns nonzero when every value in [lo, hi] keeps its bits under mask. */
static int unmasked(uint32_t lo, uint32_t hi, uint32_t mask)
{
	uint32_t diff = lo ^ hi, spread = diff ? (2u << (31 - __builtin_clz(diff))) - 1 : 0;

	return !((hi | spread) & ~mask);
}

/* Rectangles of rows [r0, r1) and byte columns [b0, b1). */
static int meet(int32_t r0, int32_t r1, int32_t b0, int32_t b1,
	int32_t s0, int32_t s1, int32_t c0, int32_t c1)
{
	return r0 < s1 && s0 < r1 && b0 < c1 && c0 < b1;
}

int unai_sprite_fast(uint16_t *vram, uint16_t *dst, uint32_t count,
	const uint8_t *tba, const uint16_t *cba, uint32_t u, uint32_t v,
	int32_t y0, int32_t y1, uint32_t ilace, uint32_t mask_v00u, int bpp)
{
	uint32_t u1 = u + count - 1, v1 = v + (uint32_t)(y1 - y0) - 1;
	int32_t doff = dst - vram, dr = doff / ROW, db = doff % ROW * 2;
	int32_t toff = (const uint16_t *)tba - vram, tr = toff / ROW + (int32_t)v;
	int32_t coff = cba - vram, cr = coff / ROW, cb = coff % ROW * 2;
	int32_t tb0, tb1, rows = y1 - y0;
	uint16_t clut[16];

	if (!unmasked(u, u1, mask_v00u & 0xff) || !unmasked(v, v1, mask_v00u >> 24))
		return 0;
	tb0 = toff % ROW * 2 + (int32_t)(bpp == 4 ? u / 2 : u);
	tb1 = toff % ROW * 2 + (int32_t)(bpp == 4 ? u1 / 2 : u1) + 1;
	/* Texture and CLUT bytes stay within their rows; the destination
	   meets neither, so the order of reads and writes does not matter. */
	if (tb1 > ROW * 2 || cb + (bpp == 4 ? 32 : 512) > ROW * 2
	    || meet(dr, dr + rows, db, db + 2 * (int32_t)count, tr, tr + rows, tb0, tb1)
	    || meet(dr, dr + rows, db, db + 2 * (int32_t)count, cr, cr + 1, cb,
		cb + (bpp == 4 ? 32 : 512)))
		return 0;

	if (bpp == 4)
		memcpy(clut, cba, sizeof(clut));
	for (; y0 < y1; y0++, dst += ROW, v++) {
		const uint8_t *t = tba + v * 2048;
		uint16_t *d = dst;
		uint32_t x = u, n = count;

		if (y0 & ilace)
			continue;
		if (bpp == 8) {
			for (t += x; n; n--, d++, t++) {
				uint16_t c = cba[*t];
				if (c)
					*d = c;
			}
			continue;
		}
		t += x / 2;
		/* An odd first texel is the high nibble. */
		if (x & 1) {
			uint16_t c = clut[*t++ >> 4];
			if (c)
				*d = c;
			d++;
			n--;
		}
		for (; n >= 2; n -= 2, d += 2, t++) {
			uint16_t c0 = clut[*t & 15], c1 = clut[*t >> 4];
			if (c0 && c1 && !((uintptr_t)d & 2))
				*(u32a *)d = c0 | (uint32_t)c1 << 16;
			else {
				if (c0)
					d[0] = c0;
				if (c1)
					d[1] = c1;
			}
		}
		if (n) {
			uint16_t c = clut[*t & 15];
			if (c)
				*d = c;
		}
	}
	return 1;
}
