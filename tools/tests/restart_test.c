/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Restart with a completed or stuck cache sync, or a stuck writeback. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "p4_nano_restart.c"

uint32_t mock_regs[8];
int mock_case, mock_stalled, mock_busy, mock_writebacks, mock_stage_action, mock_enables;
uint32_t mock_stage_ticks;

uint32_t mock_reg_read(uint32_t reg)
{
    uint32_t value = mock_regs[reg];

    /* Loads in flight end after autoload stops; the sync after the stall */
    if (reg == CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG && !(value & CACHE_L1_DCACHE_AUTOLOAD_ENA))
        value |= CACHE_L1_DCACHE_AUTOLOAD_DONE;
    if (reg == CACHE_SYNC_CTRL_REG && mock_stalled && (mock_case == 1 || mock_busy-- > 0))
        value &= ~CACHE_SYNC_DONE;
    return value;
}

/* The 1 s reset is armed before any cache work. */
static void check_fallback(void)
{
    assert(mock_enables == 1 && mock_stage_action == WDT_STAGE_ACTION_RESET_RTC);
    assert(mock_stage_ticks == MOCK_SLOW_HZ);
}

int Cache_WriteBack_All(uint32_t map)
{
    assert(map == CACHE_MAP_L1_DCACHE && mock_busy < 0 && mock_stalled);
    check_fallback();
    if (mock_case == 2)
    {
        /* The writeback never ends: the armed reset comes. */
        printf("PASS restart case %d\n", mock_case);
        exit(0);
    }
    mock_writebacks++;
    return 0;
}

void wdt_hal_config_stage(wdt_hal_context_t *hal, wdt_stage_t stage, uint32_t ticks,
        wdt_stage_action_t action)
{
    assert(hal->inst == WDT_RWDT && stage == WDT_STAGE0 && ticks > 0);
    mock_stage_ticks = ticks;
    mock_stage_action = action;
}

/* The second enable is the reset: everything before it is done. */
void wdt_hal_enable(wdt_hal_context_t *hal)
{
    if (++mock_enables == 1)
    {
        assert(!mock_stalled);
        check_fallback();
        return;
    }
    assert(mock_enables == 2 && mock_stage_action == WDT_STAGE_ACTION_RESET_RTC);
    assert(mock_stage_ticks == RESET_TICKS);
    assert(mock_stalled == 2 && !(mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] &
            CACHE_L1_DCACHE_AUTOLOAD_ENA));
    assert(mock_writebacks == (mock_case == 0));
    printf("PASS restart case %d\n", mock_case);
    exit(0);
}

int main(int argc, char **argv)
{
    mock_case = atoi(argv[1]);
    mock_regs[CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG] = CACHE_L1_DCACHE_AUTOLOAD_ENA;
    mock_regs[CACHE_SYNC_CTRL_REG] = CACHE_SYNC_DONE;
    mock_busy = 5;
    __wrap_esp_restart_noos();
}
