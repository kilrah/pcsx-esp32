/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_lcd_workers.h"

#include <assert.h>
#include <stddef.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define TAG "p4_lcd"
#define STACK_BYTES 3072
/* Below a scale start on CPU0 (pcsx_output, 5), above main (1) */
#define W0_PRIORITY (tskIDLE_PRIORITY + 4)
#define W1_PRIORITY (tskIDLE_PRIORITY + 5)
#if CONFIG_FREERTOS_UNICORE
#define W1_CORE tskNO_AFFINITY
#else
#define W1_CORE 1
#endif
/* Hint: the mean CPU0 wait of the last frames turns w0 on above ON_US and
   off below OFF_US */
#define SAMPLES 8
#define ON_US 1000
#define OFF_US 500

enum { IDLE, RUN, RUN_PENDING };

static void (*serve_fn)(void);
static TaskHandle_t w1, w0;
/* Owner of serve_fn; internal RAM, as atomics are not used on PSRAM */
static uint32_t state;
/* The GPU thread task while w0 is chosen, else NULL: written on CPU0, read
   once per scale end on CPU1 */
static void *chosen_gpu_task;
/* w0's run time at the frame start */
static uint32_t w0_begin;
static bool w0_begun;

static bool cas(uint32_t from, uint32_t to)
{
    uint32_t expected = from;

    return __atomic_compare_exchange_n(&state, &expected, to, false, __ATOMIC_SEQ_CST,
            __ATOMIC_SEQ_CST);
}

/* Serves until no wake is left pending, then releases the state. */
static void own(void)
{
    for (;;)
    {
        serve_fn();
        if (cas(RUN, IDLE))
            return;
        /* Only the owner leaves RUN_PENDING. */
        bool again = cas(RUN_PENDING, RUN);
        assert(again);
        (void)again;
    }
}

/* Owns the state and serves, or leaves the work to the owner. Sleeping is
   decided by a successful RMW only. */
static void woken(void)
{
    for (;;)
    {
        uint32_t seen = IDLE;
        if (__atomic_compare_exchange_n(&state, &seen, RUN, false, __ATOMIC_SEQ_CST,
                __ATOMIC_SEQ_CST))
        {
            own();
            return;
        }
        if (seen == RUN && cas(RUN, RUN_PENDING))
            return;
        if (seen == RUN_PENDING && cas(RUN_PENDING, RUN_PENDING))
            return;
    }
}

static void worker(void *arg)
{
    bool cpu0 = arg != NULL;

    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, cpu0 ? portMAX_DELAY : pdMS_TO_TICKS(250));
        woken();
    }
}

esp_err_t p4_lcd_workers_start(void (*serve)(void), bool cpu0_worker)
{
    if (!serve)
        return ESP_ERR_INVALID_ARG;
    if (w1)
        return ESP_ERR_INVALID_STATE;
    serve_fn = serve;
    if (xTaskCreatePinnedToCoreWithCaps(worker, "pcsx_lcd", STACK_BYTES, NULL, W1_PRIORITY,
            &w1, W1_CORE, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        w1 = NULL;
        return ESP_ERR_NO_MEM;
    }
#if !CONFIG_FREERTOS_UNICORE
    if (cpu0_worker && xTaskCreatePinnedToCoreWithCaps(worker, "pcsx_lcd0", STACK_BYTES,
            (void *)1, W0_PRIORITY, &w0, 0, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        w0 = NULL;
        ESP_LOGW(TAG, "No CPU0 LCD worker; the LCD stays on CPU1");
    }
#else
    (void)cpu0_worker;
#endif
    return ESP_OK;
}

void *p4_lcd_workers_task(void)
{
    return w1;
}

void p4_lcd_workers_wake(void)
{
    if (w1)
        xTaskNotifyGive(w1);
}

void p4_lcd_workers_wake_from_isr(BaseType_t *woken_out)
{
    void *gpu_task = __atomic_load_n(&chosen_gpu_task, __ATOMIC_ACQUIRE);
    TaskHandle_t to = w1;

#if !CONFIG_FREERTOS_UNICORE
    if (w0 && gpu_task && xTaskGetCurrentTaskHandleForCore(1) == (TaskHandle_t)gpu_task)
        to = w0;
#else
    (void)gpu_task;
#endif
    if (to)
        vTaskNotifyGiveFromISR(to, woken_out);
}

/* w0's run time counter (us) */
static uint32_t w0_runtime(void)
{
    TaskStatus_t status;

    vTaskGetInfo(w0, &status, pdFALSE, eReady);
    return status.ulRunTimeCounter;
}

void p4_lcd_workers_gpu_wait_begin(void)
{
    if (!w0)
        return;
    w0_begin = w0_runtime();
    w0_begun = true;
}

/* The sample of a frame is its CPU0 wait less w0's CPU time in it: time w0
   took from CPU0 does not count as waiting. */
void p4_lcd_workers_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset)
{
    static uint32_t samples[SAMPLES], count, next;
    static bool on;

    if (!w0)
        return;
    uint32_t served = w0_begun ? w0_runtime() - w0_begin : 0;
    w0_begun = false;
    if (reset || !gpu_task)
    {
        on = false;
        count = next = 0;
        __atomic_store_n(&chosen_gpu_task, NULL, __ATOMIC_RELEASE);
        return;
    }
    samples[next] = wait_us > served ? wait_us - served : 0;
    next = (next + 1) % SAMPLES;
    if (count < SAMPLES)
        count++;
    if (count < SAMPLES)
        return;
    uint32_t sum = 0;
    for (unsigned i = 0; i < SAMPLES; i++)
        sum += samples[i];
    if (sum > SAMPLES * ON_US)
        on = true;
    else if (sum < SAMPLES * OFF_US)
        on = false;
    __atomic_store_n(&chosen_gpu_task, on ? gpu_task : NULL, __ATOMIC_RELEASE);
}
