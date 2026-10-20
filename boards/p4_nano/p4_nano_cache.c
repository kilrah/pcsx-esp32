/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* L1 data cache autoload for selected PSRAM areas, and VRAM on request. */

#include "p4_nano_cache.h"
#include "pcsx_board.h"

#include <stdint.h>

#include "esp_cache.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "soc/cache_reg.h"
#include "soc/ext_mem_defs.h"
#include "soc/soc.h"
#include "sdkconfig.h"

/* Trigger mode 0: misses; 2: misses and hits */
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_MISS_ONLY
#define AUTOLOAD_TRIGGER 0
#else
#define AUTOLOAD_TRIGGER 2
#endif
/* Sections 0 and 1 by the Kconfig choice; section 2 is VRAM on request. */
#define AREAS 2

static const char *TAG = "p4_nano_cache";
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t ctrl;
static int pauses;
static struct area
{
    uintptr_t start, end;
} areas[AREAS];
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_VRAM_GPU
/* Set with the other areas. The GPU thread changes vram_on under the lock;
   other tasks read it atomically. */
static struct area vram_area;
static bool vram_on;
#endif

/* The control value with autoload on; called with the lock */
static uint32_t ctrl_on(void)
{
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_VRAM_GPU
    if (vram_on)
        return ctrl | CACHE_L1_DCACHE_AUTOLOAD_SCT2_ENA;
#endif
    return ctrl;
}

#if !CONFIG_PCSX_P4_DCACHE_AUTOLOAD_OFF
static void set_area(int i, const void *addr, size_t size)
{
    areas[i].start = (uintptr_t)addr;
    areas[i].end = (uintptr_t)addr + size;
    REG_WRITE(i ? CACHE_L1_DCACHE_AUTOLOAD_SCT1_ADDR_REG : CACHE_L1_DCACHE_AUTOLOAD_SCT0_ADDR_REG,
            (uint32_t)(uintptr_t)addr);
    REG_WRITE(i ? CACHE_L1_DCACHE_AUTOLOAD_SCT1_SIZE_REG : CACHE_L1_DCACHE_AUTOLOAD_SCT0_SIZE_REG,
            (uint32_t)size);
    ctrl |= i ? CACHE_L1_DCACHE_AUTOLOAD_SCT1_ENA : CACHE_L1_DCACHE_AUTOLOAD_SCT0_ENA;
}
#endif

void pcsx_board_prefetch(const void *ram, size_t ram_size, const void *vram, size_t vram_size)
{
#if !CONFIG_PCSX_P4_DCACHE_AUTOLOAD_OFF
    ctrl = CACHE_L1_DCACHE_AUTOLOAD_ENA |
            AUTOLOAD_TRIGGER << CACHE_L1_DCACHE_AUTOLOAD_TRIGGER_MODE_S;
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_PSRAM
    set_area(0, (const void *)SOC_DRAM_PSRAM_ADDRESS_LOW, esp_psram_get_size());
#elif CONFIG_PCSX_P4_DCACHE_AUTOLOAD_PSRAM_NO_VRAM
    /* PSRAM below and above VRAM */
    uintptr_t low = SOC_DRAM_PSRAM_ADDRESS_LOW, high = low + esp_psram_get_size();
    uintptr_t vram_end = (uintptr_t)vram + vram_size;
    set_area(0, (const void *)low, (uintptr_t)vram - low);
    set_area(1, (const void *)vram_end, high - vram_end);
#else
    set_area(0, ram, ram_size);
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_RAM_VRAM
    set_area(1, vram, vram_size);
#endif
#endif
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_VRAM_GPU
    REG_WRITE(CACHE_L1_DCACHE_AUTOLOAD_SCT2_ADDR_REG, (uint32_t)(uintptr_t)vram);
    REG_WRITE(CACHE_L1_DCACHE_AUTOLOAD_SCT2_SIZE_REG, (uint32_t)vram_size);
    vram_area.start = (uintptr_t)vram;
    vram_area.end = (uintptr_t)vram + vram_size;
#endif
    portENTER_CRITICAL(&lock);
    if (!pauses)
        REG_WRITE(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG, ctrl_on());
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(TAG, "L1 data cache autoload: %p+%zu, %p+%zu, ctrl=0x%08lx",
            (void *)areas[0].start, (size_t)(areas[0].end - areas[0].start),
            (void *)areas[1].start, (size_t)(areas[1].end - areas[1].start),
            (unsigned long)REG_READ(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG));
#endif
}

bool p4_nano_cache_covers(const void *addr, size_t size)
{
    uintptr_t start = (uintptr_t)addr, end = start + size;

    for (int i = 0; i < AREAS; i++)
        if (start < areas[i].end && areas[i].start < end)
            return true;
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_VRAM_GPU
    if (__atomic_load_n(&vram_on, __ATOMIC_ACQUIRE) && start < vram_area.end &&
            vram_area.start < end)
        return true;
#endif
    return false;
}

/* Stops autoload and waits until its loads in flight end. */
bool p4_nano_cache_pause(void)
{
    portENTER_CRITICAL(&lock);
    if (!pauses++ && ctrl)
        REG_WRITE(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG, ctrl_on() & ~CACHE_L1_DCACHE_AUTOLOAD_ENA);
    portEXIT_CRITICAL(&lock);
    int64_t deadline = esp_timer_get_time() + 1000;
    while (ctrl && !(REG_READ(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG) & CACHE_L1_DCACHE_AUTOLOAD_DONE))
        if (esp_timer_get_time() >= deadline)
        {
            ESP_LOGW(TAG, "Autoload did not stop in 1 ms");
            return false;
        }
    return true;
}

void p4_nano_cache_resume(void)
{
    portENTER_CRITICAL(&lock);
    if (!--pauses && ctrl)
        REG_WRITE(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG, ctrl_on());
    portEXIT_CRITICAL(&lock);
}

/* Only the GPU thread calls this, and it runs the VRAM fills: no fill DMA
   is in flight, and its own coverage checks see the change. Loads in
   flight end before VRAM leaves the area. */
bool pcsx_board_prefetch_vram(bool on)
{
#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_VRAM_GPU
    if (!vram_area.start)
        return false;
    if (!p4_nano_cache_pause() && !on)
    {
        p4_nano_cache_resume();
        return false;
    }
    portENTER_CRITICAL(&lock);
    __atomic_store_n(&vram_on, on, __ATOMIC_RELEASE);
    portEXIT_CRITICAL(&lock);
    p4_nano_cache_resume();
    return true;
#else
    (void)on;
    return false;
#endif
}

esp_err_t p4_nano_cache_settle(void *addr, size_t size)
{
    if (!ctrl || !p4_nano_cache_covers(addr, size))
        return ESP_OK;
    /* A load still in flight could land after the drop. */
    esp_err_t result = p4_nano_cache_pause() ?
            esp_cache_msync(addr, size, ESP_CACHE_MSYNC_FLAG_DIR_M2C) : ESP_ERR_TIMEOUT;
    p4_nano_cache_resume();
    return result;
}
