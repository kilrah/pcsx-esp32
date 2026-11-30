/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Tick-independent waits; see pcsx_sleep.h. */

#include "pcsx_sleep.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "pcsx_sleep"
#define SLOTS 4

/* Read and written under lock; esp_timer create/delete run outside it. */
static struct
{
    TaskHandle_t task;
    esp_timer_handle_t timer;
} slots[SLOTS];
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static bool warned;

static void wake(void *arg)
{
    xTaskNotifyGive(arg);
}

/* The task's timer, created on first use; NULL when no slot or timer is left. */
static esp_timer_handle_t task_timer(TaskHandle_t task)
{
    esp_timer_handle_t found = NULL;

    portENTER_CRITICAL(&lock);
    for (unsigned i = 0; i < SLOTS && !found; i++)
        if (slots[i].task == task)
            found = slots[i].timer;
    portEXIT_CRITICAL(&lock);
    if (found)
        return found;
    const esp_timer_create_args_t args = {.callback = wake, .arg = task, .name = "pcsx_sleep"};
    esp_timer_handle_t timer;
    if (esp_timer_create(&args, &timer) != ESP_OK)
        return NULL;
    portENTER_CRITICAL(&lock);
    for (unsigned i = 0; i < SLOTS; i++)
        if (!slots[i].task)
        {
            slots[i].timer = timer;
            slots[i].task = task;
            portEXIT_CRITICAL(&lock);
            return timer;
        }
    portEXIT_CRITICAL(&lock);
    esp_timer_delete(timer);
    return NULL;
}

bool pcsx_sleep_try_us(uint32_t us)
{
    esp_timer_handle_t timer = task_timer(xTaskGetCurrentTaskHandle());

    ulTaskNotifyTake(pdTRUE, 0);
    if (!timer || esp_timer_start_once(timer, us) != ESP_OK)
        return false;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return true;
}

void pcsx_sleep_us(uint32_t us)
{
    if (!pcsx_sleep_try_us(us))
    {
        bool warn;

        portENTER_CRITICAL(&lock);
        warn = !warned;
        warned = true;
        portEXIT_CRITICAL(&lock);
        if (warn)
            ESP_LOGW(TAG, "No esp_timer wait for this task; using tick delays");
        vTaskDelay(((uint64_t)us * configTICK_RATE_HZ + 999999) / 1000000 + 1);
    }
}
