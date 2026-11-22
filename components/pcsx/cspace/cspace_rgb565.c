/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* BGR555 to RGB565 conversion, two pixels per 32-bit word. */

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_PCSX_RV32REC) && CONFIG_PCSX_RV32REC
#include "../rv32rec/rv32rec_gte.h"
#define GTE_PIE_USED()	rv32rec_gte_pie_used()
#else
#define GTE_PIE_USED()	((void)0)
#endif
#include <stdint.h>

#include "../core/frontend/cspace.h"

typedef uint32_t __attribute__((may_alias)) u32a;

static inline uint32_t to_rgb565(uint32_t p)
{
	return (p & 0x001f001f) << 11 | (p & 0x03e003e0) << 1 | (p >> 10 & 0x001f001f);
}

#ifdef PCSX_CSPACE_ESP_PIE
#include <string.h>

#include "pie_cfg.h"
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_log.h"
#define LOGI(...) ESP_LOGI("cspace", __VA_ARGS__)
#define LOGE(...) ESP_LOGE("cspace", __VA_ARGS__)
#else
#include <stdio.h>
#define EXT_RAM_BSS_ATTR
#define LOGI(...) (printf(__VA_ARGS__), putchar('\n'))
#define LOGE LOGI
#endif

/* dst and src are 16-byte aligned; pixels is a positive multiple of 8. */
void bgr555_to_rgb565_esp_pie(void *dst, const void *src, int pixels);

/* -1 before the check, then 1 if it passed */
static int pie_ok = -1;

/* The kernel against to_rgb565() in each rounding mode, on the first
   conversion; conversions have one caller at a time. */
static int pie_check(void)
{
	static EXT_RAM_BSS_ATTR uint16_t src[64] __attribute__((aligned(16)));
	static EXT_RAM_BSS_ATTR uint16_t dst[64 + 8] __attribute__((aligned(16)));
	uint32_t seed = 1;

	for (unsigned m = 0; m < 8; m++) {
		for (int i = 0; i < 64; i++) {
			seed = seed * 1664525 + 1013904223;
			src[i] = (uint16_t)(seed >> 16);
		}
		memset(dst, 0xa5, sizeof(dst));
		uint32_t cfg = pie_cfg_check_begin(m);
		bgr555_to_rgb565_esp_pie(dst, src, 64);
		GTE_PIE_USED();
		if (!pie_cfg_check_end(cfg, m)) {
			LOGE("PIE check failed: mode %u: CFG changed", m);
			return 0;
		}
		for (int i = 0; i < 64 + 8; i++) {
			uint16_t want = i < 64 ? (uint16_t)to_rgb565(src[i]) : 0xa5a5;

			if (dst[i] != want) {
				LOGE("PIE check failed: mode %u pixel %d: %04x, expected %04x", m, i,
					dst[i], want);
				return 0;
			}
		}
	}
	LOGI("PIE check passed: 8 rounding modes, CFG restored");
	return 1;
}
#endif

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
		if (__builtin_expect(pie_ok < 0, 0))
			pie_ok = pie_check();
		if (pie_ok && !(((uintptr_t)d ^ (uintptr_t)s) & 15)) {
			for (; pixels >= 2 && ((uintptr_t)d & 15); pixels -= 2)
				*d++ = to_rgb565(*s++);
			int n = pixels & ~7;
			if (n) {
				bgr555_to_rgb565_esp_pie(d, s, n);
				GTE_PIE_USED();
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
