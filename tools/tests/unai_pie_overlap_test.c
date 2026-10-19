/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Spans whose destination is their CLUT or their texels, through
   unai_poly_span() with the C model of the vector pass: the result must be
   the C loop's, where each pixel reads its source after the writes before
   it. After the auxiliary review probe (pie-gd-aux-review). */

#define main model_main
#include "unai_pie_model.c"
#undef main

static int overlap(int texture, int start)
{
	static uint16_t a[128] __attribute__((aligned(32)));
	static uint16_t b[128] __attribute__((aligned(32)));
	static uint16_t ca[16] __attribute__((aligned(32)));
	static uint16_t cb[16] __attribute__((aligned(32)));
	static uint8_t tex[32];
	static const int16_t dither[4][4];

	memset(tex, 0x11, sizeof(tex));
	for (unsigned i = 0; i < 128; i++)
		a[i] = b[i] = texture ? 0x1111 : 0x7fff;
	for (unsigned i = 0; i < 16; i++)
		ca[i] = cb[i] = i == 1 ? 0x1232 : 0x7fff;
	/* the texture or the CLUT at the destination, from pixel start */
	struct unai_poly_inn ia = {
		.tba = texture ? (const uint8_t *)a : tex,
		.cba = texture ? ca : a,
		.mask_v00u = 1,
		.gcol = { texture ? 0x80008000 : 0x40004000, texture ? 0x8000 : 0x4000 },
	};
	struct unai_poly_inn ib = ia;

	ib.tba = texture ? (const uint8_t *)b : tex;
	ib.cba = texture ? cb : b;
	pie_checked = 1;
	pie_rows();
	pie_ok = 0;
	int ra = unai_poly_span(0x2a1, a + start, 24, &ia, dither, 0);
	pie_ok = 1;
	int rb = unai_poly_span(0x2a1, b + start, 24, &ib, dither, 0);
	if (ra != 1 || rb != 1) {
		printf("FAIL %s overlap from %d: not drawn (%d, %d)\n", texture ? "texture" : "CLUT",
			start, ra, rb);
		return 1;
	}
	for (unsigned i = 0; i < 128; i++)
		if (a[i] != b[i]) {
			printf("FAIL %s overlap from %d: pixel %u: %04x, expected %04x\n",
				texture ? "texture" : "CLUT", start, i, b[i], a[i]);
			return 1;
		}
	return 0;
}

int main(void)
{
	int failed = 0;

	/* aligned and unaligned starts, the source at the start or inside */
	for (int start = 0; start < 4; start++)
		failed += overlap(0, start) + overlap(1, start);
	if (failed)
		return 1;
	printf("PASS overlapping spans\n");
	return 0;
}
