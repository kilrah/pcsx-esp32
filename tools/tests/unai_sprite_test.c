/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "unai_sprite.h"

#define ROW 1024
#define VRAM_WORDS (ROW * 512)

/* Texture rows may run past the last VRAM row, as in the renderer. */
static uint16_t vram_a[VRAM_WORDS + ROW * 256], vram_b[VRAM_WORDS + ROW * 256];
static uint16_t vram_0[VRAM_WORDS + ROW * 256], vram_c[VRAM_WORDS + ROW * 256];

/* The function as of 6b448837 (unai_sprite_old.c), for return values and
   VRAM to compare directly. */
int unai_sprite_fast_old(uint16_t *vram, uint16_t *dst, uint32_t count,
	const uint8_t *tba, const uint16_t *cba, uint32_t u, uint32_t v,
	int32_t y0, int32_t y1, uint32_t ilace, uint32_t mask_v00u, int bpp);
static uint32_t seed = 12345;

static uint32_t rnd(void)
{
	seed = seed * 1103515245 + 12345;
	return seed >> 8;
}

/* gpuSpriteDriverFn() for CF 0x20 and 0x40, copied by hand from
   gpu_inner.h */
static void reference(uint16_t *vram, uint32_t doff, uint32_t count, uint32_t toff,
	uint32_t coff, uint32_t u_, uint32_t v0, int32_t y0, int32_t y1,
	uint32_t li, uint32_t mask_v00u, int bpp)
{
	uint16_t *pPixel = vram + doff;
	const uint8_t *pTxt_base = (const uint8_t *)(vram + toff);
	const uint16_t *CBA_ = vram + coff;
	uint32_t u0_mask = mask_v00u & 0xff, v0_mask = mask_v00u >> 24;

	for (; y0 < y1; ++y0, pPixel += ROW, ++v0) {
		const uint8_t *pTxt = pTxt_base + ((v0 & v0_mask) * 2048);
		uint16_t *pDst = pPixel;
		uint32_t u0 = u_, count1 = count;

		if (y0 & li)
			continue;
		do {
			uint16_t uSrc;
			if (bpp == 4) {
				uint8_t rgb = pTxt[(u0 & u0_mask) >> 1];
				uSrc = CBA_[(rgb >> ((u0 & 1) << 2)) & 0xf];
			} else
				uSrc = CBA_[pTxt[u0 & u0_mask]];
			if (uSrc)
				*pDst = uSrc;
			u0++;
			pDst++;
		} while (--count1);
	}
}

/* Runs the reference, the function and the old function on copies of
   vram_0; returns the function's result. All three must agree: the same
   return value, the reference's VRAM when drawn, vram_0 when not. */
static int check(int bpp, uint32_t doff, uint32_t count, uint32_t toff, uint32_t coff,
	uint32_t u, uint32_t v, int32_t y0, int32_t y1, uint32_t li, uint32_t mask)
{
	int done, old;

	memcpy(vram_a, vram_0, sizeof(vram_0));
	memcpy(vram_b, vram_0, sizeof(vram_0));
	memcpy(vram_c, vram_0, sizeof(vram_0));
	reference(vram_a, doff, count, toff, coff, u, v, y0, y1, li, mask, bpp);
	done = unai_sprite_fast(vram_b, vram_b + doff, count, (const uint8_t *)(vram_b + toff),
		vram_b + coff, u, v, y0, y1, li, mask, bpp);
	old = unai_sprite_fast_old(vram_c, vram_c + doff, count, (const uint8_t *)(vram_c + toff),
		vram_c + coff, u, v, y0, y1, li, mask, bpp);
	assert(done == old);
	assert(!memcmp(vram_b, vram_c, sizeof(vram_b)));
	assert(!memcmp(done ? vram_a : vram_0, vram_b, sizeof(vram_b)));
	return done;
}

#define TEX (300 * ROW)		/* texture rows 300-331 */
#define CLUT (400 * ROW + 32)	/* CLUT row 400 */
#define DST (10 * ROW)		/* destination rows 10-41 */

static void fixed_cases(void)
{
	uint16_t *clut = vram_0 + CLUT;
	uint8_t *tex = (uint8_t *)(vram_0 + TEX);
	int drawn = 0;

	for (size_t i = 0; i < sizeof(vram_0) / 2; i++)
		vram_0[i] = 0x1234 + (uint16_t)i;
	for (int i = 0; i < 2048 * 32; i++)
		tex[i] = (uint8_t)(i * 7 + (i >> 11));

	/* CLUT index 0 drawn, other indices zero, 0x8000 drawn; 4 and 8 bpp */
	for (int i = 0; i < 256; i++)
		clut[i] = i == 0 ? 0x7c1f : i % 5 == 1 ? 0 : i % 5 == 2 ? 0x8000 : 0x0421 * (i % 31);
	for (int bpp = 4; bpp <= 8; bpp += 4)
		drawn += check(bpp, DST, 64, TEX, CLUT, 0, 0, 10, 20, 0, 0xff0000ff);

	/* Every zero/nonzero pattern of four 4 bpp colors, at both word phases */
	for (int pattern = 0; pattern < 16; pattern++)
		for (uint32_t phase = 0; phase < 2; phase++) {
			for (int i = 0; i < 16; i++)
				clut[i] = (pattern >> (i & 3) & 1) ? 0x0400 + i : 0;
			for (int i = 0; i < 64; i++)
				tex[i] = (uint8_t)((2 * i & 3) | (2 * i + 1 & 3) << 4);
			drawn += check(4, DST + phase, 32, TEX, CLUT, 0, 0, 10, 11, 0, 0xff0000ff);
		}

	/* Counts 1-9 for the 4- and 2-pixel groups and their tails; even and odd
	   u (an odd u moves the word phase); both destination phases */
	for (int i = 0; i < 256; i++)
		clut[i] = i % 3 ? 0x1000 + i : 0;
	for (int bpp = 4; bpp <= 8; bpp += 4)
		for (uint32_t count = 1; count <= 9; count++)
			for (uint32_t u = 0; u < 4; u++)
				for (uint32_t phase = 0; phase < 2; phase++)
					drawn += check(bpp, DST + 100 + phase, count, TEX, CLUT, u, 3,
						10, 13, 0, 0xff0000ff);

	/* Texture window ends: spans that end at the last texel of a window
	   pass; one past it does not */
	for (int bpp = 4; bpp <= 8; bpp += 4) {
		drawn += check(bpp, DST, 16, TEX, CLUT, 240, 248, 10, 18, 0, 0xff0000ff);
		check(bpp, DST, 16, TEX, CLUT, 7, 0, 10, 11, 0, 0xff00000f);
		drawn += check(bpp, DST, 8, TEX, CLUT, 0, 0, 10, 18, 0, 0x0f000007);
	}
	/* Interlace: odd rows skipped */
	drawn += check(4, DST, 20, TEX, CLUT, 1, 0, 10, 20, 1, 0xff0000ff);
	/* The destination on the texture or the CLUT: not drawn, nothing written */
	assert(!check(4, TEX + 2, 16, TEX, CLUT, 0, 0, 300, 302, 0, 0xff0000ff));
	assert(!check(8, CLUT - 4, 16, TEX, CLUT, 0, 0, 400, 401, 0, 0xff0000ff));
	assert(drawn >= 150);
}

static void palette_cases(void)
{
	uint16_t *clut = vram_0 + CLUT;
	uint8_t *tex = (uint8_t *)(vram_0 + TEX);
	unsigned j;

	/* Exercise all 256 texel bytes over two rows. */
	memset(vram_0, 0x5a, sizeof(vram_0));
	for (j = 0; j < 256; j++)
		tex[(j / 128) * 2048 + j % 128] = j;
	memset(clut, 0, 32);
	assert(check(4, DST, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
	for (j = 0; j < 16; j++) {
		static const uint16_t colors[] = {0x8000, 0x0001, 0xffff, 0x1234, 0};
		for (unsigned k = 0; k < sizeof(colors) / sizeof(colors[0]); k++) {
			/* Change only this color at the same address, then repeat it. */
			clut[j] = colors[k];
			assert(check(4, DST, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
			assert(check(4, DST, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
		}
	}
	for (j = 0; j < 16; j++)
		clut[j] = j % 3 ? 0x8000 + j : 0;
	memcpy(clut + 64, clut, 32);
	/* Same colors at another address, then change either source. */
	assert(check(4, DST, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
	assert(check(4, DST, 256, TEX, CLUT + 64, 0, 0, 10, 12, 0, 0xff0000ff));
	clut[64 + 15] ^= 0xffff;
	assert(check(4, DST, 256, TEX, CLUT + 64, 0, 0, 10, 12, 0, 0xff0000ff));
	assert(check(4, DST, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
	/* Calls which do not use pairs must not leave stale palette data. */
	for (j = 0; j < 16; j++) {
		clut[j] ^= 0xffff;
		assert(check(4, DST, 3, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
		assert(check(4, DST + 1, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
		assert(check(8, DST, 32, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
		assert(!check(4, CLUT, 16, TEX, CLUT, 0, 0, 400, 401, 0, 0xff0000ff));
		assert(check(4, DST, 256, TEX, CLUT, 0, 0, 10, 12, 0, 0xff0000ff));
	}
}

int main(void)
{
	static const uint32_t masks[] = {0xff, 0xff, 0xf8, 0xdf, 0x0f, 0x7f};
	unsigned fast = 0, fallback = 0, near_fallback = 0;

	fixed_cases();
	palette_cases();

	/* Random spans (fixed seed). Transparent texels and CLUT entries: 0, and
	   0x8000, which is drawn. */
	for (size_t i = 0; i < sizeof(vram_0) / 2; i++)
		vram_0[i] = rnd() % 4 == 0 ? (rnd() & 1 ? 0 : 0x8000) : (uint16_t)rnd();
	for (int iter = 0; iter < 6000; iter++) {
		int bpp = rnd() & 1 ? 4 : 8;
		uint32_t count = 1 + rnd() % (iter & 1 ? 256 : 40);
		int32_t y0 = rnd() % 480, y1 = y0 + 1 + rnd() % 32;
		uint32_t x = rnd() % (ROW - count), doff;
		/* Most spans stay inside the texture window. */
		uint32_t u = rnd() % 4 ? rnd() % (257 - count) : rnd() % 256;
		uint32_t v = rnd() % 4 ? rnd() % 200 : rnd() % 256;
		uint32_t tx = rnd() % 960, ty = rnd() % 480, toff, coff;
		uint32_t mu = rnd() % 4 ? 0xff : masks[rnd() % 6];
		uint32_t mv = rnd() % 4 ? 0xff : masks[rnd() % 6];
		uint32_t li = rnd() % 4 == 0;
		int near = rnd() % 4 == 0;

		if (y1 > 512)
			y1 = 512;
		doff = y0 * ROW + x;
		/* Some textures and CLUTs are placed on the destination. */
		if (near) {
			tx = x + rnd() % 8;
			ty = y0 + rnd() % 4;
		}
		toff = ty * ROW + (tx & ~1u);
		coff = near && rnd() & 1 ? (uint32_t)(y0 + rnd() % 4) * ROW + (x & ~15u)
			: (rnd() % 512) * ROW + (rnd() % 64) * 16;
		if (coff + 256 > VRAM_WORDS)
			coff = 0;

		if (check(bpp, doff, count, toff, coff, u, v, y0, y1, li, mv << 24 | mu))
			fast++;
		else {
			fallback++;
			near_fallback += near;
		}
	}
	/* Both paths are exercised. */
	assert(fast > 1500 && fallback > 600 && near_fallback > 150);
	return 0;
}
