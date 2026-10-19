/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Restart through the RTC watchdog. */

#include <stdbool.h>
#include <stdint.h>

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp32p4/rom/cache.h"
#include "hal/wdt_hal.h"
#include "riscv/rv_utils.h"
#include "soc/cache_reg.h"
#include "soc/rtc.h"
#include "sdkconfig.h"

/* RTC slow clock ticks before the reset */
#define RESET_TICKS 10
/* Bounded, as the reset follows anyway. */
#define POLLS 1000000

/* Rearm the main-system and RTC reset; enabling resets the counter. */
static IRAM_ATTR void reset_after(wdt_hal_context_t *rtc_wdt, uint32_t ticks)
{
    wdt_hal_write_protect_disable(rtc_wdt);
    wdt_hal_config_stage(rtc_wdt, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_RTC);
    wdt_hal_enable(rtc_wdt);
    wdt_hal_write_protect_enable(rtc_wdt);
}

/* Stop cache activity before writeback; reset the main system and RTC. */
void IRAM_ATTR __attribute__((noreturn)) __wrap_esp_restart_noos(void)
{
    wdt_hal_context_t rtc_wdt;
    bool idle = false;

    rv_utils_intr_global_disable();
    /* Arm a fallback before cache cleanup. */
    wdt_hal_init(&rtc_wdt, WDT_RWDT, 0, false);
    reset_after(&rtc_wdt, rtc_clk_slow_freq_get_hz());
#if !CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE
    esp_cpu_stall(!esp_cpu_get_core_id());
#endif
    REG_CLR_BIT(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG, CACHE_L1_DCACHE_AUTOLOAD_ENA);
    for (int i = 0; i < POLLS && !idle; i++)
        idle = (REG_READ(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG) & CACHE_L1_DCACHE_AUTOLOAD_DONE)
                && (REG_READ(CACHE_SYNC_CTRL_REG) & CACHE_SYNC_DONE);
    /* Writing the sync registers during a sync faults. */
    if (idle)
        Cache_WriteBack_All(CACHE_MAP_L1_DCACHE);
    reset_after(&rtc_wdt, RESET_TICKS);
    for (;;)
        ;
}
