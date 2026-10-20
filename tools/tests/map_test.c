/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_map with stub heap calls: alignment, memory type, failure, free. */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../libpcsxcore/psxmem_map.h"
#include "esp_heap_caps.h"
#include "pcsx_map.h"

/* The core's hooks (psxmem.c) */
void *(*psxMapHook)(unsigned long addr, size_t size, enum psxMapTag tag, int *can_retry_addr);
void (*psxUnmapHook)(void *ptr, size_t size, enum psxMapTag tag);

static size_t last_align, last_size;
static uint32_t last_caps;
static int fail, freed;

void *heap_caps_aligned_calloc(size_t align, size_t n, size_t size, uint32_t caps)
{
    last_align = align;
    last_size = n * size;
    last_caps = caps;
    if (fail)
        return NULL;
    void *ptr = aligned_alloc(align, (n * size + align - 1) / align * align);
    if (ptr)
        memset(ptr, 0, n * size);
    return ptr;
}

void heap_caps_free(void *ptr)
{
    freed++;
    free(ptr);
}

int main(void)
{
    int retry = 1;

    pcsx_map_init();
    /* Main RAM, as psxMemInitMap asks for it */
    unsigned char *ram = psxMapHook(0x80000000, 0x210000, MAP_TAG_RAM, &retry);
    assert(ram != (void *)-1 && retry == 0);
    assert((uintptr_t)ram % (64 * 1024) == 0 && last_align == 64 * 1024);
    assert(last_size == 0x210000 && last_caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    for (size_t i = 0; i < 0x210000; i += 4096)
        assert(ram[i] == 0);
    psxUnmapHook(ram, 0x210000, MAP_TAG_RAM);
    assert(freed == 1);
    /* At or below malloc's internal limit: the default memory */
    void *small = psxMapHook(0, 16384, MAP_TAG_OTHER, &retry);
    assert(small != (void *)-1 && last_caps == MALLOC_CAP_DEFAULT);
    psxUnmapHook(small, 16384, MAP_TAG_OTHER);
    /* Video RAM, as gpulib's map_vram asks for it through the frontend */
    void *vram = psxMapHook(0, 1024 * 512 * 2 * 2 + 4096, MAP_TAG_VRAM, &retry);
    assert(vram != (void *)-1 && (uintptr_t)vram % (64 * 1024) == 0);
    assert(last_caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    psxUnmapHook(vram, 1024 * 512 * 2 * 2 + 4096, MAP_TAG_VRAM);
    fail = 1;
    assert(psxMapHook(0, 0x10000, MAP_TAG_OTHER, &retry) == (void *)-1);
    puts("PASS");
    return 0;
}
