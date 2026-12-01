/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Flat-lit 8 bpp rows with GPU Approx: random halves through
   unai_poly_8bpp_ld_rows() and, with pcsx_gpu_approx on, at random
   unai_poly_8bpp_lp_rows() (tables per dither pair; the core takes it
   then, the other only where the mode changes during a command) against a
   reference of the pair rule. With
   pcsx_gpu_approx off, or a texel step over it, each pixel takes its own
   texel as gpuDrawPolyFT(); else each pixel pair of a VRAM word takes the
   texel of its first pixel (a first odd and a last even pixel alone). Every
   pixel keeps its own dither value. Build with -DPCSX_GPU_APPROX. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unai_poly.h"

int pcsx_gpu_approx;
int pcsx_gpu_approx_light;

#define ROW (UNAI_ROW_BYTES / 2)
#define H 512
#define WORDS (ROW * H)

static uint16_t vram_a[WORDS] __attribute__((aligned(64)));
static uint16_t vram_b[WORDS] __attribute__((aligned(64)));
static int16_t dither[4][4];

static uint32_t seed = 7;

static uint32_t rnd(void)
{
	seed = seed * 1103515245u + 12345u;
	return seed >> 8;
}

static int32_t clamp5(int32_t x)
{
	return x < 0 ? 0 : x > 31 ? 31 : x;
}

/* gpuLightingTXTDither() */
static uint16_t light(uint32_t s, uint32_t bgr, int32_t dv)
{
	int32_t r = (int32_t)(s & 0x1f) * (int32_t)(bgr & 0xff) + dv;
	int32_t g = (int32_t)((s >> 5) & 0x1f) * (int32_t)((bgr >> 8) & 0xff) + dv;
	int32_t b = (int32_t)((s >> 10) & 0x1f) * (int32_t)((bgr >> 16) & 0xff) + dv;

	return (uint16_t)(clamp5(r >> 7) | clamp5(g >> 7) << 5 | clamp5(b >> 7) << 10 | (s & 0x8000));
}

int main(int argc, char **argv)
{
	long n = argc > 1 ? atol(argv[1]) : 20000;
	static const int8_t m[4][4] = {
		{ -4,  0, -3,  1 }, {  2, -2,  3, -1 }, { -3,  1, -4,  0 }, {  3, -1,  2, -2 }
	};
	long paired = 0, single = 0;
	uint32_t bgr = 0;

	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++)
			dither[i][j] = (int16_t)(m[i][j] * 16);
	for (int i = 0; i < WORDS; i++)
		vram_a[i] = vram_b[i] = (uint16_t)rnd();
	for (long i = 0; i < n; i++) {
		static const int steps[] = {0, -1, 600};
		int step = steps[rnd() % 3];
		/* texture page at the top, CLUT in row 300, drawing below row 320 */
		uint32_t tp = (rnd() % 8) * 64, cy = 300, cx = (rnd() % 4) * 256;
		/* the light of the half before at times: the tables kept over a
		   change of step */
		uint32_t new_bgr = rnd() & 0xffffff, mask = rnd() & 3 ? 0xff0000ff : 0xf00000f0;
		if (i == 0 || rnd() & 1)
			bgr = new_bgr;
		int32_t du = (int32_t)(rnd() % 2048) - 1024, dv = (int32_t)(rnd() % 2048) - 1024;
		int32_t x = (int32_t)(rnd() % 900), w = 1 + (int32_t)(rnd() % 100), y = 320 + (int32_t)(rnd() % 180);
		int32_t rows = 1 + (int32_t)(rnd() % 4), du3 = (int32_t)(rnd() % 4096) - 2048;
		int32_t dv3 = (int32_t)(rnd() % 4096) - 2048;
		uint32_t u3 = rnd() & 0x3ffff, v3 = rnd() & 0x3ffff;
		if (rnd() & 1)
			du = dv = 0;
		pcsx_gpu_approx = step;
		struct unai_poly_inn inn = {
			.tba = (const uint8_t *)(vram_b + tp), .cba = vram_b + cy * ROW + cx,
			.mask_v00u = mask, .u_inc = du, .v_inc = dv, .bgr0888 = bgr,
		};
		struct unai_poly_rows r = {
			vram_b + y * ROW, y, rows, x << 10, 0, (x + w) << 10, 0,
			(int32_t)u3, du3, (int32_t)v3, dv3, 0, 1024, 0,
		};
		/* the rows take any half once its light is in the tables */
		int drew = step && rnd() & 1 ? unai_poly_8bpp_lp_rows(&r, &inn, dither) :
			unai_poly_8bpp_ld_rows(&r, &inn, dither);
		if (!drew) {
			if (w * rows >= 64) {
				printf("FAIL half %ld not drawn\n", i);
				return 1;
			}
			continue;
		}
		int pairs = step && (step == -1 || (abs(du) <= step && abs(dv) <= step));
		const uint8_t *tba = (const uint8_t *)(vram_a + tp);
		const uint16_t *cba = vram_a + cy * ROW + cx;
		uint32_t umask = mask & 0xff, vmask = mask >> 13;
		for (int32_t k = 0; k < rows; k++) {
			uint16_t *d = vram_a + (y + k) * ROW + x;
			uint32_t u = u3 + (uint32_t)(k * du3) + 512, v = (v3 + (uint32_t)(k * dv3) + 512) << 1;
			for (int32_t j = 0; j < w; j++) {
				/* the texel of the pair's first pixel */
				int32_t first = pairs && j > 0 && ((uintptr_t)(d + j) & 2) ? j - 1 : j;
				uint32_t uj = u + (uint32_t)(first * du), vj = v + (uint32_t)(first * dv * 2);
				uint32_t s = cba[tba[((uj >> 10) & umask) + UNAI_TEXEL_ROW(vj & vmask)]];
				if (s)
					d[j] = light(s, bgr, dither[(y + k) & 3][((uintptr_t)(d + j) >> 1) & 3]);
			}
		}
		paired += pairs;
		single += !pairs;
		if (memcmp(vram_a, vram_b, sizeof(vram_a))) {
			for (int k = 0; k < WORDS; k++)
				if (vram_a[k] != vram_b[k]) {
					printf("FAIL half %ld (pairs %d, step %d, du %d, dv %d): %d,%d: %04x, expected %04x\n",
						i, pairs, step, du, dv, k % ROW, k / ROW, vram_b[k], vram_a[k]);
					return 1;
				}
		}
	}
	if (!paired || !single) {
		printf("FAIL no %s halves\n", paired ? "single" : "pair");
		return 1;
	}
	printf("PASS %ld halves, %ld with pairs\n", paired + single, paired);
	return 0;
}
