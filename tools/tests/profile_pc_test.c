/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gptimer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pcsx_profile_pc.h"

/* Host addresses stay outside the mock PSRAM window, so PSRAM PCs are
   generated code. */
char _text_start[1], _text_end[1];

uint32_t mock_pc[2];
bool mock_calloc_fails, mock_semaphore_fails;
static int semaphore, semaphores;
static char logs[4096][256];
static unsigned log_count;

struct gptimer
{
    unsigned core;
    bool enabled, running;
    uint64_t count;
    gptimer_alarm_cb_t cb;
    void *arg;
    uint32_t alarm;
};
static struct gptimer timer_pool[4];
static unsigned timer_count, task_core[4], task_count;
static unsigned current_core;

void mock_log(const char *format, ...)
{
    va_list args;

    assert(log_count < sizeof(logs) / sizeof(logs[0]));
    va_start(args, format);
    vsnprintf(logs[log_count++], sizeof(logs[0]), format, args);
    va_end(args);
}

void *mock_calloc(size_t n, size_t size)
{
    return mock_calloc_fails ? NULL : calloc(n, size);
}

esp_err_t gptimer_new_timer(const gptimer_config_t *config, gptimer_handle_t *timer)
{
    assert(config->resolution_hz == 1000000);
    assert(timer_count < 4);
    *timer = &timer_pool[timer_count++];
    (*timer)->core = current_core;
    return ESP_OK;
}

esp_err_t gptimer_del_timer(gptimer_handle_t timer)
{
    return ESP_OK;
}

esp_err_t gptimer_set_alarm_action(gptimer_handle_t timer, const gptimer_alarm_config_t *config)
{
    assert(config->flags.auto_reload_on_alarm);
    timer->alarm = config->alarm_count;
    return ESP_OK;
}

esp_err_t gptimer_register_event_callbacks(gptimer_handle_t timer,
        const gptimer_event_callbacks_t *cbs, void *arg)
{
    /* The interrupt core is the calling core. */
    assert(timer->core == current_core);
    timer->cb = cbs->on_alarm;
    timer->arg = arg;
    return ESP_OK;
}

esp_err_t gptimer_enable(gptimer_handle_t timer)
{
    timer->enabled = true;
    return ESP_OK;
}

esp_err_t gptimer_set_raw_count(gptimer_handle_t timer, uint64_t value)
{
    assert(!timer->running);
    timer->count = value;
    return ESP_OK;
}

esp_err_t gptimer_start(gptimer_handle_t timer)
{
    assert(timer->enabled && !timer->running);
    timer->running = true;
    return ESP_OK;
}

esp_err_t gptimer_stop(gptimer_handle_t timer)
{
    assert(timer->running);
    timer->running = false;
    return ESP_OK;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    if (mock_semaphore_fails)
        return NULL;
    assert(!semaphores++);
    semaphore = 0;
    return &semaphore;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    assert(s == &semaphore && !*s);
    *s = 1;
    return pdTRUE;
}

/* The setup task runs to its end inside xTaskCreatePinnedToCore(). */
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t wait)
{
    assert(s == &semaphore && *s);
    *s = 0;
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t s)
{
    assert(s == &semaphore && semaphores--);
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
        void *arg, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core)
{
    unsigned saved = current_core;

    task_core[task_count++] = core;
    current_core = core;
    fn(arg);
    current_core = saved;
    return pdPASS;
}

/* Fires each running timer's alarm once with the given PCs. */
static void fire(uint32_t pc0, uint32_t pc1)
{
    mock_pc[0] = pc0;
    mock_pc[1] = pc1;
    for (unsigned i = 0; i < timer_count; i++)
        if (timer_pool[i].running)
            timer_pool[i].cb(&timer_pool[i], NULL, timer_pool[i].arg);
}

static struct gptimer *sampler(unsigned core)
{
    for (unsigned i = 0; i < timer_count; i++)
        if ((uintptr_t)timer_pool[i].arg == core)
            return &timer_pool[i];
    return NULL;
}

/* Sums the counts of PCS lines for core, and checks their order. */
static uint32_t pcs_total(const char *tag, unsigned core, unsigned *pairs)
{
    char prefix[64];
    uint32_t total = 0, last = UINT32_MAX;

    *pairs = 0;
    snprintf(prefix, sizeof(prefix), "%sPCS cpu%u ", tag, core);
    for (unsigned i = 0; i < log_count; i++)
    {
        const char *p = logs[i];
        unsigned n = 0;

        if (strncmp(p, prefix, strlen(prefix)))
            continue;
        p += strlen(prefix) - 1;
        while (*p == ' ')
        {
            unsigned pc, count;
            int used;

            assert(sscanf(p, " %8x:%u%n", &pc, &count, &used) == 2);
            assert(count <= last);
            last = count;
            total += count;
            p += used;
            n++;
        }
        assert(n >= 1 && n <= 8);
        *pairs += n;
    }
    return total;
}

static const char *find_log(const char *prefix)
{
    for (unsigned i = 0; i < log_count; i++)
        if (!strncmp(logs[i], prefix, strlen(prefix)))
            return logs[i];
    return NULL;
}

static bool stress_stop;

/* Interrupts that keep coming, also after the timers stop. */
static void *interrupts(void *arg)
{
    while (!__atomic_load_n(&stress_stop, __ATOMIC_RELAXED))
        for (unsigned core = 0; core < 2; core++)
            sampler(core)->cb(sampler(core), NULL, sampler(core)->arg);
    return NULL;
}

/* Tables are cleared, replaced and freed while interrupts run. */
static void stress(void)
{
    pthread_t thread;

    mock_pc[0] = 0x40005000;
    mock_pc[1] = 0x48005000;
    assert(!pthread_create(&thread, NULL, interrupts, NULL));
    for (unsigned i = 0; i < 300; i++)
    {
        pcsx_profile_pc_begin(i & 1);
        pcsx_profile_pc_end();
        pcsx_profile_pc_begin(0);
        pcsx_profile_pc_init(2);
    }
    __atomic_store_n(&stress_stop, true, __ATOMIC_RELAXED);
    assert(!pthread_join(thread, NULL));
}

int main(void)
{
    unsigned pairs;
    const char *line;

    /* No semaphore: sampling stays off. */
    mock_semaphore_fails = true;
    pcsx_profile_pc_init(2);
    assert(find_log("PC samples off: no semaphore"));
    assert(!timer_count);
    pcsx_profile_pc_begin(0);
    mock_semaphore_fails = false;

    /* No memory: sampling stays off. */
    mock_calloc_fails = true;
    pcsx_profile_pc_init(2);
    assert(find_log("PC samples off: no memory"));
    assert(!timer_count);
    pcsx_profile_pc_begin(0);
    pcsx_profile_pc_log("x ", 0);
    assert(!find_log("x PC"));
    mock_calloc_fails = false;

    pcsx_profile_pc_init(2);
    /* Each sampler runs on the other core. */
    assert(timer_count == 2 && task_count == 2);
    assert(sampler(0)->core == 1 && sampler(1)->core == 0);
    assert(sampler(0)->alarm == 1000);

    /* Nothing is counted before a range starts. */
    fire(0x40001000, 0x40002000);
    pcsx_profile_pc_begin(0);
    assert(sampler(0)->running && sampler(1)->running);
    assert(sampler(0)->count == 0 && sampler(1)->count == 500);
    for (unsigned i = 0; i < 10; i++)
        fire(0x40001000, 0x4ff00010);
    fire(0x40001004, 0);
    fire(0x48001000, 0x4ff00010);
    pcsx_profile_pc_end();
    assert(!sampler(0)->running && !sampler(1)->running);
    fire(0x40001000, 0x40001000);
    pcsx_profile_pc_end();

    /* A second range fills the table. */
    pcsx_profile_pc_begin(1);
    for (uint32_t i = 0; i < 5000; i++)
        fire(0x40100000 + 4 * i, 0x40100000);
    pcsx_profile_pc_end();

    pcsx_profile_pc_log("1-2 ", 0);
    line = find_log("1-2 PC cpu0 ");
    assert(line && !strcmp(line, "1-2 PC cpu0 period_us=1000 samples=12 generated=1 zero=0 "
            "lost=0 pcs=2"));
    assert(pcs_total("1-2 ", 0, &pairs) == 11 && pairs == 2);
    assert(find_log("1-2 PCS cpu0 40001000:10 40001004:1"));
    line = find_log("1-2 PC cpu1 ");
    assert(line && !strcmp(line, "1-2 PC cpu1 period_us=1000 samples=12 generated=0 zero=1 "
            "lost=0 pcs=1"));
    assert(pcs_total("1-2 ", 1, &pairs) == 11 && pairs == 1);

    pcsx_profile_pc_log("3-4 ", 1);
    line = find_log("3-4 PC cpu0 ");
    assert(line);
    {
        unsigned samples, generated, zero, lost, pcs;

        assert(sscanf(line, "3-4 PC cpu0 period_us=1000 samples=%u generated=%u zero=%u "
                "lost=%u pcs=%u", &samples, &generated, &zero, &lost, &pcs) == 5);
        assert(samples == 5000 && !generated && !zero && lost > 0 && pcs <= 4096);
        assert(pcs_total("3-4 ", 0, &pairs) + lost == samples && pairs == pcs);
    }
    assert(pcs_total("3-4 ", 1, &pairs) == 5000 && pairs == 1);

    /* Starting a range again discards its samples. */
    pcsx_profile_pc_begin(0);
    fire(0x40003000, 0x40003000);
    pcsx_profile_pc_begin(0);
    pcsx_profile_pc_end();
    log_count = 0;
    pcsx_profile_pc_log("", 0);
    assert(find_log("PC cpu0 period_us=1000 samples=0 "));
    assert(!find_log("PCS cpu0"));
    /* Ranges past the tables do nothing. */
    pcsx_profile_pc_begin(2);
    assert(!sampler(0)->running);
    log_count = 0;
    pcsx_profile_pc_log("", 2);
    assert(!log_count);
    /* Timers are kept when the tables are made again. */
    pcsx_profile_pc_init(1);
    assert(timer_count == 2 && !semaphores);
    pcsx_profile_pc_init(2);
    stress();
    printf("profile_pc_test passed\n");
    return 0;
}
