/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "pcsx_board.h"
#include "pcsx_control.h"
#include "pcsx_frontend.h"
#include "sdkconfig.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cpu0_stack.h"
#if CONFIG_PCSX_RV32REC
#include "rv32rec.h"

_Static_assert(CPU0_SLOTS == RV32REC_SLOTS && CPU0_ISR_GAP == RV32REC_LOW,
    "the stack block as rv32rec expects it");
_Static_assert(CPU0_GTE_KNOWN == RV32REC_KNOWN_BOARD && CPU0_GTE_KNOWN + 8 <= CPU0_REGS,
    "rv32rec_gte_known and rv32rec_gte_unr in CPU0_REGS");
#endif

/* The emulator runs in its own "main" task with the stack in PSRAM, which
   leaves internal RAM to the 512 KB L2 cache; see cpu0_stack.h. */
static void psram_main(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(pcsx_control_init());
    ESP_ERROR_CHECK(pcsx_board_init());
#if CONFIG_PCSX_CORE_CHECK_ONLY
    ESP_ERROR_CHECK(pcsx_frontend_run(NULL));
    ESP_LOGI("pcsx", "PCSX ESP32 core check passed");
#else
    char game_path[512];
    ESP_ERROR_CHECK(pcsx_board_connect(game_path, sizeof(game_path)));
    ESP_ERROR_CHECK(pcsx_frontend_run(game_path));
#endif
}

_Static_assert(CPU0_STACK_BYTES % 16 == 0, "stack block alignment");

extern uint8_t cpu0_stack[CPU0_STACK_BYTES];
void cpu0_stack_entry(void *arg);
void cpu0_stack_main(void *arg, uintptr_t start_sp);

/* Runs on the C stack. start_sp is where FreeRTOS started the task: its
   first frame (160 bytes) was just below, which must stay in the top area. */
void cpu0_stack_main(void *arg, uintptr_t start_sp)
{
    if (start_sp < (uintptr_t)&cpu0_stack[CPU0_TOP_AT] + 160)
    {
        ESP_LOGE("pcsx", "CPU0_TOP too small: start sp %p", (void *)start_sp);
        abort();
    }
    /* FreeRTOS filled the whole stack with 0xa5; psxRegs and the slots are
       .bss and start at zero. */
    memset(&cpu0_stack[CPU0_C_TOP], 0, CPU0_TOP_AT - CPU0_C_TOP);
    psram_main(arg);
    vTaskDelete(NULL);
}

void app_main(void)
{
    static StaticTask_t tcb;

    if (!xTaskCreateStaticPinnedToCore(cpu0_stack_entry, "main", CPU0_STACK_BYTES, NULL,
            uxTaskPriorityGet(NULL), (StackType_t *)cpu0_stack, &tcb, 0))
        abort();
}
