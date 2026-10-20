/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* CPU1's wait for CPU0's scheduler. IDF's wait loop reads the scheduler flag
   with no delay. CPU1 instead stays in the start-up delay before that loop
   and reads the flag every 10 us until CPU0 runs the scheduler. */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_private/panic_internal.h"
#include "esp_private/startup_internal.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"

extern volatile UBaseType_t port_xSchedulerRunning[portNUM_PROCESSORS];
void __real_esp_rom_delay_us(uint32_t us);

static const char *TAG = "p4_nano_boot";
/* Set by CPU1's last init and cleared by its held delay; only CPU1 uses it. */
static DRAM_ATTR bool cpu1_waits;
/* CPU1 stores it (release) once held; CPU0's last init loads it (acquire). */
static DRAM_ATTR atomic_bool cpu1_held;

/* CPU1's last start-up init (999 is the last priority). Its next delay is
   its wait for CPU0's init. */
ESP_SYSTEM_INIT_FN(p4_nano_cpu1_waits, SECONDARY, BIT(1), 999)
{
    cpu1_waits = true;
    return ESP_OK;
}

/* CPU0's last start-up init. CPU0 ends its init, and with it CPU1's wait for
   it, only once CPU1 is held in that delay. Without that in 100 ms start-up
   stops here (IDF aborts on the error). */
ESP_SYSTEM_INIT_FN(p4_nano_cpu1_held, SECONDARY, BIT(0), 999)
{
    for (int i = 0; i < 10000; i++)
    {
        if (atomic_load_explicit(&cpu1_held, memory_order_acquire))
            return ESP_OK;
        __real_esp_rom_delay_us(10);
    }
    ESP_EARLY_LOGE(TAG, "CPU1 not held after 100 ms");
    return ESP_ERR_TIMEOUT;
}

/* Every caller gets the delay, then a core ID check. CPU1's first delay
   after its last init stays until CPU0 runs the scheduler; later delays are
   as before. Delays of CPU1's exception handling (panic_handler records the
   frame first) are never held. */
void IRAM_ATTR __wrap_esp_rom_delay_us(uint32_t us)
{
    __real_esp_rom_delay_us(us);
    if (esp_cpu_get_core_id() != 1 || !cpu1_waits || g_exc_frames[1])
        return;
    cpu1_waits = false;
    atomic_store_explicit(&cpu1_held, true, memory_order_release);
    while (!port_xSchedulerRunning[0])
        __real_esp_rom_delay_us(10);
}
