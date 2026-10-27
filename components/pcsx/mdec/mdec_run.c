/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* MDEC decoding on a configured core; see mdec_run.h. The emulator task
   submits one DMA call's decoding and waits. */

#include "mdec_run.h"

#include "esp_cpu.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

#define TAG "mdec_run"

#if CONFIG_PCSX_MDEC_RUN_CPU0
#define CORE 0
#elif CONFIG_PCSX_MDEC_RUN_CPU1
#define CORE 1
#elif CONFIG_PCSX_MDEC_RUN_SPLIT
/* The worker only takes forked parts; the caller runs mdec_run() jobs. */
#define CORE CONFIG_PCSX_MDEC_SPLIT_CORE
#define SPLIT 1
#endif

#ifdef CORE
/* Above the GPU thread on CPU1, as the LCD tasks, since the caller waits */
#define PRIO (tskIDLE_PRIORITY + 5)
/* blk, the IDCT, the RGB24 conversion and its kernel, with margin */
#define STACK 6144

static struct
{
    void (*fn)(void *);
    void *arg;
} job;
/* lock guards the job slot only */
static SemaphoreHandle_t start, done, lock;
static TaskHandle_t worker;

static void worker_main(void *unused)
{
    for (;;)
    {
        xSemaphoreTake(start, portMAX_DELAY);
        job.fn(job.arg);
        xSemaphoreGive(done);
    }
}
#endif

static uint32_t worker_calls, direct_calls;
static uint64_t wait_cycles;

void mdec_run_init(void)
{
#ifdef CORE
    TaskHandle_t task;

    if (worker)
        return;
    start = xSemaphoreCreateBinary();
    done = xSemaphoreCreateBinary();
    lock = xSemaphoreCreateMutex();
    if (!start || !done || !lock || xTaskCreatePinnedToCoreWithCaps(worker_main, "pcsx_mdec", STACK,
            NULL, PRIO, &task, CORE, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        ESP_LOGW(TAG, "MDEC worker on CPU%d not started; decoding on the caller", CORE);
        if (start)
            vSemaphoreDelete(start);
        if (done)
            vSemaphoreDelete(done);
        if (lock)
            vSemaphoreDelete(lock);
        start = done = lock = NULL;
        return;
    }
    worker = task;
#ifdef SPLIT
    ESP_LOGI(TAG, "MDEC split worker on CPU%d", CORE);
#else
    ESP_LOGI(TAG, "MDEC decoding on CPU%d", CORE);
#endif
#endif
}

void mdec_run(void (*fn)(void *), void *arg)
{
#if defined(CORE) && !defined(SPLIT)
    if (worker && xTaskGetCurrentTaskHandle() != worker)
    {
        uint32_t t = esp_cpu_get_cycle_count();

        xSemaphoreTake(lock, portMAX_DELAY);
        job.fn = fn;
        job.arg = arg;
        xSemaphoreGive(start);
        xSemaphoreTake(done, portMAX_DELAY);
        worker_calls++;
        wait_cycles += esp_cpu_get_cycle_count() - t;
        xSemaphoreGive(lock);
        return;
    }
#endif
    direct_calls++;
    fn(arg);
}

int mdec_run_can_fork(void)
{
#ifdef SPLIT
    return worker && xTaskGetCurrentTaskHandle() != worker && esp_cpu_get_core_id() != CORE;
#else
    return 0;
#endif
}

void mdec_run_fork(void (*fn)(void *), void *arg)
{
#ifdef SPLIT
    xSemaphoreTake(lock, portMAX_DELAY);
    job.fn = fn;
    job.arg = arg;
    xSemaphoreGive(start);
    worker_calls++;
#endif
}

void mdec_run_join(void)
{
#ifdef SPLIT
    uint32_t t = esp_cpu_get_cycle_count();

    xSemaphoreTake(done, portMAX_DELAY);
    wait_cycles += esp_cpu_get_cycle_count() - t;
    xSemaphoreGive(lock);
#endif
}

#define FNV_BASIS 2166136261u

static uint32_t sum = FNV_BASIS;
static uint64_t sum_bytes;

/* FNV-1a over all output bytes, in DMA order */
void mdec_run_checksum(const void *output, uint32_t size)
{
    const uint8_t *p = output;

    for (uint32_t i = 0; i < size; i++)
        sum = (sum ^ p[i]) * 16777619u;
    sum_bytes += size;
}

uint32_t mdec_run_sum(uint64_t *bytes)
{
    *bytes = sum_bytes;
    return sum;
}

void mdec_run_reset(void)
{
    worker_calls = direct_calls = 0;
    wait_cycles = 0;
    sum = FNV_BASIS;
    sum_bytes = 0;
}

uint32_t mdec_run_stack_free(void)
{
#ifdef CORE
    if (worker)
        return uxTaskGetStackHighWaterMark(worker);
#endif
    return 0;
}

void mdec_run_stats(uint32_t *worker_out, uint32_t *direct_out, uint64_t *wait_out)
{
    *worker_out = worker_calls;
    *direct_out = direct_calls;
    *wait_out = wait_cycles;
}
