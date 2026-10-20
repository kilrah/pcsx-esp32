/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef UNAI_POLY_H
#define UNAI_POLY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* VRAM row in memory: PCSX_VRAM_STRIDE halfwords when the build pads rows,
   else 1024. UNAI_TEXEL_ROW() maps a texel row offset in 2048-byte rows
   (v & vmask) to memory. */
#ifdef PCSX_VRAM_STRIDE
#define UNAI_ROW_BYTES		(PCSX_VRAM_STRIDE * 2)
#define UNAI_TEXEL_ROW(b)	((b) + ((b) >> 5))
#else
#define UNAI_ROW_BYTES		2048
#define UNAI_TEXEL_ROW(b)	(b)
#endif

/* The start of gpu_unai_inner_t: texture page and CLUT in little-endian
   vram, 22.10 texture coordinates and steps, the 8-bit light, the Gouraud
   color and its step, and the flat color. */
struct __attribute__((may_alias)) unai_poly_inn {
	const uint8_t *tba;
	const uint16_t *cba;
	uint32_t u, v;
	uint32_t mask_v00u;
	uint32_t unused;
	int32_t u_inc, v_inc;
	uint8_t r5, g5, b5, pad5;
	uint32_t bgr0888;
	uint32_t gcol[2], ginc[2];	/* gcol_t: 5.11 r, g, b and 16 unused bits */
	uint16_t pixel;
};

/* Nonzero after a span checked its light table. The GP0 command loop
   clears it; spans of one command see no other VRAM writes. */
extern int unai_poly_checked;

/* Draws a span of row y of a 4 bpp polygon with flat lighting and
   dithering, without mask bits. mode is the blending mode 1 or 3, or -1
   for none; dither the 4x4 dither values. Returns 0, drawing nothing, for
   other modes, when the span overlaps its CLUT or when the texture window
   masks the lowest u bit. */
int unai_poly_4bpp_ld(uint16_t *dst, uint32_t count, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int y, int mode);

/* Draws a span of row y of an untextured Gouraud polygon with dithering,
   without blending or mask check; mask sets the mask bit. Returns 0,
   drawing nothing, when a color with dithering could leave 0..31. */
int unai_poly_gouraud_d(uint16_t *dst, uint32_t count, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int y, uint32_t mask);

/* Draws a span of row y of a 4 bpp polygon with dithered Gouraud lighting,
   without blending or mask check; mask sets the mask bit. Returns 0,
   drawing nothing, when the 8-bit light could pass 130 or the texture
   window masks the lowest u bit. */
int unai_poly_4bpp_gd(uint16_t *dst, uint32_t count, const struct unai_poly_inn *inn,
	const int16_t (*dither)[4], int y, uint32_t mask);

/* Compares the vector pass of unai_poly_4bpp_gd() with its C loop on test
   spans in each rounding mode and logs the result, the time and cycles per pixel. The first span
   runs it on the drawing task. The pass works only after it passed; a
   mismatch keeps it off. Returns 1 when it is in use, else 0. */
int unai_poly_check(void);

/* Draws count > 0 pixels of color, as a flat untextured polygon span
   without blending or mask check. */
void unai_poly_fill(uint16_t *dst, uint32_t count, uint32_t color);

/* cf is the gpuPolySpanFn() template value: bit 0 light, 1 blending,
   2 mask check, 3-4 blending mode, 5-6 texture mode, 7 Gouraud, 8 mask
   set, 9 dither. */

/* Nonzero for the cf values unai_poly_span() draws: 4 bpp with flat light
   and dither, unblended or with blending mode 1 or 3; flat untextured;
   dithered Gouraud untextured; 4 bpp with dithered Gouraud light. */
#define UNAI_POLY_HAS(cf) \
	((((cf) & 0x3e5) == 0x221 && ((cf) & 0xa) != 0x2) || ((cf) & 0xff) == 0 || \
	 ((cf) & 0x2ff) == 0x281 || ((cf) & 0x2ff) == 0x2a1)

/* Draws a span of row y for cf, or returns 0 to leave it to gpuPolySpanFn() */
static inline int unai_poly_span(int cf, uint16_t *dst, uint32_t count,
	const struct unai_poly_inn *inn, const int16_t (*dither)[4], int y)
{
	if ((cf & 0xff) == 0) {
		unai_poly_fill(dst, count, inn->pixel | (cf & 0x100 ? 0x8000 : 0));
		return 1;
	}
	if ((cf & 0x2ff) == 0x281)
		return unai_poly_gouraud_d(dst, count, inn, dither, y, cf & 0x100 ? 0x8000 : 0);
	if ((cf & 0x2ff) == 0x2a1)
		return unai_poly_4bpp_gd(dst, count, inn, dither, y, cf & 0x100 ? 0x8000 : 0);
	return unai_poly_4bpp_ld(dst, count, inn, dither, y, cf & 2 ? (cf >> 3) & 3 : -1);
}

#ifdef __cplusplus
}
#endif

#endif
