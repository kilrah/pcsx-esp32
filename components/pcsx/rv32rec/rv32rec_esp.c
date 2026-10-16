/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Executable PSRAM for the RV32 recompiler. */

#include "rv32rec.h"

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

void *rv32rec_exec_alloc(size_t size)
{
	/* Cache maintenance works on whole lines. */
	void *code = heap_caps_aligned_alloc(256, size, MALLOC_CAP_SPIRAM);

	ESP_LOGI("rv32rec", "code cache %u KiB %s; PSRAM free %u KiB, largest %u KiB",
		(unsigned)(size / 1024), code ? "allocated" : "not allocated",
		(unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
		(unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
	return code;
}

void rv32rec_exec_free(void *code)
{
	heap_caps_free(code);
}

int rv32rec_exec_publish(void *code, size_t size)
{
	uintptr_t first = (uintptr_t)code, limit = first + size;
	size_t line = esp_cache_get_line_size_by_addr(code);

	if (line) {
		first &= ~(uintptr_t)(line - 1);
		limit = (limit + line - 1) & ~(uintptr_t)(line - 1);
	}
	if (esp_cache_msync((void *)first, limit - first,
			ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA) != ESP_OK)
		return 0;
	if (esp_cache_msync((void *)first, limit - first,
			ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_INST) != ESP_OK)
		return 0;
	/* Code is generated and run on the same core. */
	__asm__ volatile("fence.i" ::: "memory");
	return 1;
}

int64_t rv32rec_now_us(void)
{
	return esp_timer_get_time();
}
