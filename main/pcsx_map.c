/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Align core memory allocations to 64 KiB to keep their cache-set
   placement stable when other PSRAM data moves. */

#include "pcsx_map.h"

#include <stddef.h>
#include <stdint.h>

#include "../libpcsxcore/psxmem_map.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"

#ifndef MAP_FAILED
#define MAP_FAILED ((void *)-1)
#endif
#define MAP_ALIGN (64 * 1024)

/* Use PSRAM above the configured malloc threshold. */
#ifdef CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
#define MAP_INTERNAL_MAX CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
#else
#define MAP_INTERNAL_MAX SIZE_MAX
#endif

static void *map(unsigned long addr, size_t size, enum psxMapTag tag, int *can_retry_addr)
{
    uint32_t caps = size > MAP_INTERNAL_MAX
            ? MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT : MALLOC_CAP_DEFAULT;
    void *ptr = heap_caps_aligned_calloc(MAP_ALIGN, 1, size, caps);

    (void)addr;
    *can_retry_addr = 0;
    if (ptr && (tag == MAP_TAG_RAM || tag == MAP_TAG_VRAM))
        ESP_LOGI("pcsx", "PS1 %s at %p", tag == MAP_TAG_RAM ? "RAM" : "VRAM", ptr);
    return ptr ? ptr : MAP_FAILED;
}

static void unmap(void *ptr, size_t size, enum psxMapTag tag)
{
    (void)size;
    (void)tag;
    heap_caps_free(ptr);
}

void pcsx_map_init(void)
{
    psxMapHook = map;
    psxUnmapHook = unmap;
}
