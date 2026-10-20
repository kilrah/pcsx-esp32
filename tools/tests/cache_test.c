/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_nano_cache.c with mock cache registers: areas per Kconfig choice,
   nested pauses that wait for loads in flight, drops of covered DMA
   buffers only, and VRAM added on request. AREA is 0 off, 1 PS1 RAM, 2 PS1
   RAM and VRAM, 3 PSRAM, 4 PSRAM except VRAM; MISS is the trigger on misses
   only. */

#include <assert.h>
#include <stdio.h>

#include "p4_nano_cache.c"

uint32_t mock_regs[16];
int mock_busy, mock_syncs;
static uintptr_t synced_addr;
static size_t synced_size;

uint32_t mock_reg_read(uint32_t reg)
{
    uint32_t value = mock_regs[reg];

    /* DONE reads 0 while loads are in flight after autoload stops */
    if (reg == CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG)
    {
        value &= ~CACHE_L1_DCACHE_AUTOLOAD_DONE;
        if (mock_busy > 0)
            mock_busy--;
        else
            value |= CACHE_L1_DCACHE_AUTOLOAD_DONE;
    }
    return value;
}

int esp_cache_msync(void *addr, size_t size, int flags)
{
    assert(flags == ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    /* Drops run while autoload is stopped */
    assert(!(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] & CACHE_L1_DCACHE_AUTOLOAD_ENA));
    mock_syncs++;
    synced_addr = (uintptr_t)addr;
    synced_size = size;
    return 0;
}

static bool enabled(void)
{
    return mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] & CACHE_L1_DCACHE_AUTOLOAD_ENA;
}

int main(void)
{
    void *ram = (void *)0x48200000, *vram = (void *)0x48500000;
    char *other = (char *)0x48700000;

    pcsx_board_prefetch(ram, 2 << 20, vram, 1 << 20);
    uint32_t ctrl = mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG];
    if (AREA == 0)
    {
        assert(ctrl == 0 && !p4_nano_cache_covers(ram, 64));
        assert(p4_nano_cache_pause());
        p4_nano_cache_resume();
        assert(p4_nano_cache_settle(ram, 64) == 0 && mock_syncs == 0);
        assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == 0);
        assert(!pcsx_board_prefetch_vram(true) && !p4_nano_cache_covers(vram, 64));
        printf("PASS cache autoload off\n");
        return 0;
    }

    /* Trigger mode 2 (misses and hits) or 0 (misses) and the areas */
    assert((ctrl & CACHE_L1_DCACHE_AUTOLOAD_ENA) && (ctrl >> 3 & 3) == (MISS ? 0 : 2));
    assert(ctrl & CACHE_L1_DCACHE_AUTOLOAD_SCT0_ENA);
    assert(!(ctrl & CACHE_L1_DCACHE_AUTOLOAD_SCT1_ENA) == (AREA != 2 && AREA != 4));
    if (AREA == 4)
        assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT0_ADDR_REG] == 0x48000000 &&
                mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT0_SIZE_REG] == 0x500000 &&
                mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT1_ADDR_REG] == 0x48600000 &&
                mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT1_SIZE_REG] == (32 << 20) - 0x600000);
    else if (AREA == 3)
        assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT0_ADDR_REG] == 0x48000000 &&
                mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT0_SIZE_REG] == 32 << 20);
    else
        assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT0_ADDR_REG] == 0x48200000 &&
                mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT0_SIZE_REG] == 2 << 20);
    if (AREA == 2)
        assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT1_ADDR_REG] == 0x48500000 &&
                mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT1_SIZE_REG] == 1 << 20);
    assert(p4_nano_cache_covers((char *)ram + (2 << 20) - 1, 1));
    assert(!p4_nano_cache_covers((char *)ram + (2 << 20), 1) == (AREA < 3));
    assert(p4_nano_cache_covers(vram, 64) == (AREA == 2 || AREA == 3));
    assert(p4_nano_cache_covers((char *)vram - 1, 2) == (AREA >= 2));
    assert(p4_nano_cache_covers((char *)vram + (1 << 20) - 1, 2) == (AREA >= 2));
    assert(p4_nano_cache_covers(other, 64) == (AREA >= 3));

    /* A pause waits for loads in flight; pauses nest */
    mock_busy = 3;
    assert(p4_nano_cache_pause());
    assert(!enabled() && mock_busy == 0);
    assert(p4_nano_cache_pause());
    p4_nano_cache_resume();
    assert(!enabled());
    p4_nano_cache_resume();
    assert(enabled() && mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == ctrl);

    /* Drops only covered buffers, with autoload stopped, and restarts it */
    assert(p4_nano_cache_settle(other, 4096) == 0);
    assert(mock_syncs == (AREA >= 3));
    assert(p4_nano_cache_settle(ram, 4096) == 0);
    assert(mock_syncs == 1 + (AREA >= 3) && synced_addr == 0x48200000 && synced_size == 4096);
    assert(enabled());

    /* A drop inside an outer pause keeps autoload stopped */
    assert(p4_nano_cache_pause());
    assert(p4_nano_cache_settle(ram, 64) == 0 && !enabled());
    p4_nano_cache_resume();
    assert(enabled());

    /* Loads that do not end: the pause reports it, a drop fails without the
       drop, and autoload restarts after the resume */
    int syncs = mock_syncs;
    mock_busy = 1 << 30;
    assert(!p4_nano_cache_pause() && !enabled());
    p4_nano_cache_resume();
    assert(enabled());
    assert(p4_nano_cache_settle(ram, 64) == ESP_ERR_TIMEOUT && mock_syncs == syncs && enabled());
    mock_busy = 0;

#if CONFIG_PCSX_P4_DCACHE_AUTOLOAD_VRAM_GPU
    /* VRAM in section 2 on request; each change waits for loads in flight */
    uint32_t sct2 = CACHE_L1_DCACHE_AUTOLOAD_SCT2_ENA;
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT2_ADDR_REG] == 0x48500000 &&
            mock_regs[CACHE_L1_DCACHE_AUTOLOAD_SCT2_SIZE_REG] == 1 << 20);
    assert(!(ctrl & sct2) && !p4_nano_cache_covers(vram, 64));
    mock_busy = 3;
    assert(pcsx_board_prefetch_vram(true) && mock_busy == 0);
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == (ctrl | sct2));
    assert(p4_nano_cache_covers(vram, 64) && p4_nano_cache_covers((char *)vram + (1 << 20) - 1, 1));
    assert(p4_nano_cache_covers((char *)vram + (1 << 20), 1) == (AREA == 4));
    assert(p4_nano_cache_covers((char *)vram - 1, 1) == (AREA == 4));
    mock_busy = 3;
    assert(pcsx_board_prefetch_vram(false) && mock_busy == 0);
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == ctrl && !p4_nano_cache_covers(vram, 64));

    /* Inside an outer pause the change waits for its resume. */
    assert(p4_nano_cache_pause());
    assert(pcsx_board_prefetch_vram(true) && !enabled());
    p4_nano_cache_resume();
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == (ctrl | sct2));

    /* Loads that do not end keep VRAM in; adding does not wait for them. */
    mock_busy = 1 << 30;
    assert(!pcsx_board_prefetch_vram(false) && p4_nano_cache_covers(vram, 64));
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == (ctrl | sct2));
    assert(pcsx_board_prefetch_vram(true) && enabled());
    mock_busy = 0;
    assert(pcsx_board_prefetch_vram(false) && !p4_nano_cache_covers(vram, 64));
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == ctrl);
#else
    assert(!pcsx_board_prefetch_vram(true));
    assert(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] == ctrl);
#endif
    printf("PASS cache autoload area %d%s%s\n", AREA, MISS ? ", misses only" : "",
            VRAM ? ", VRAM on request" : "");
    return 0;
}
