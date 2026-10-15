/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* BGR555 to RGB565 conversion, two pixels per 32-bit word. */

#include <stdint.h>

#include "../core/frontend/cspace.h"

typedef uint32_t __attribute__((may_alias)) u32a;

#ifdef PCSX_CSPACE_ESP_PIE
/* dst and src are 16-byte aligned; pixels is a positive multiple of 8. */
void bgr555_to_rgb565_esp_pie(void *dst, const void *src, int pixels);
#endif

static inline uint32_t to_rgb565(uint32_t p)
{
	return (p & 0x001f001f) << 11 | (p & 0x03e003e0) << 1 | (p >> 10 & 0x001f001f);
}

void bgr555_to_rgb565(void *dst_, const void *src_, int pixels)
{
	const uint16_t *src = src_;
	uint16_t *dst = dst_;

	if (pixels > 0 && ((uintptr_t)dst & 2)) {
		*dst++ = to_rgb565(*src++);
		pixels--;
	}
	u32a *d = (u32a *)dst;
	if (!((uintptr_t)src & 2)) {
		const u32a *s = (const u32a *)src;
#ifdef PCSX_CSPACE_ESP_PIE
		if (!(((uintptr_t)d ^ (uintptr_t)s) & 15)) {
			for (; pixels >= 2 && ((uintptr_t)d & 15); pixels -= 2)
				*d++ = to_rgb565(*s++);
			int n = pixels & ~7;
			if (n) {
				bgr555_to_rgb565_esp_pie(d, s, n);
				d += n / 2;
				s += n / 2;
				pixels -= n;
			}
		}
#endif
		for (; pixels >= 4; pixels -= 4, s += 2, d += 2) {
			uint32_t p0 = s[0], p1 = s[1];
			d[0] = to_rgb565(p0);
			d[1] = to_rgb565(p1);
		}
		if (pixels >= 2) {
			*d++ = to_rgb565(*s++);
			pixels -= 2;
		}
		src = (const uint16_t *)s;
	} else if (pixels >= 3) {
		/* Each output word takes the high half of one source word and the
		   low half of the next. Reads stop before the last pixel. */
		const u32a *s = (const u32a *)(src + 1);
		uint32_t prev = src[0];
		for (; pixels >= 3; pixels -= 2) {
			uint32_t next = *s++;
			*d++ = to_rgb565(prev | next << 16);
			prev = next >> 16;
		}
		src = (const uint16_t *)s - 1;
	}
	dst = (uint16_t *)d;
	for (; pixels > 0; pixels--)
		*dst++ = to_rgb565(*src++);
}
