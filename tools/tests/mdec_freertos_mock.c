/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* FreeRTOS calls of mdec_run.c on pthreads, with failure injection. */

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

/* Creation calls that fail: semaphores by number (1 = first), the task. */
int mock_semaphore_fails;
bool mock_create_fails;
int mock_core = -1, mock_semaphores, mock_live;
/* The core of tasks other than the worker */
int mock_caller_core;
unsigned mock_prio;
pthread_t mock_worker;
bool mock_worker_started;

struct sem
{
    pthread_mutex_t m;
    pthread_cond_t c;
    int count;
};

static SemaphoreHandle_t create(int count)
{
    struct sem *s;

    if (++mock_semaphores == mock_semaphore_fails)
        return NULL;
    s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, NULL);
    s->count = count;
    mock_live++;
    return s;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return create(0);
}

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return create(1);
}

void vSemaphoreDelete(SemaphoreHandle_t s)
{
    pthread_mutex_destroy(&s->m);
    pthread_cond_destroy(&s->c);
    free(s);
    mock_live--;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&s->m);
    assert(!s->count);
    s->count = 1;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t wait)
{
    pthread_mutex_lock(&s->m);
    while (!s->count)
        pthread_cond_wait(&s->c, &s->m);
    s->count = 0;
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}

static TaskFunction_t worker_fn;

static void *thread_main(void *arg)
{
    worker_fn(arg);
    return NULL;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
        void *arg, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core)
{
    if (mock_create_fails)
        return 0;
    assert(!mock_worker_started && stack >= 4096);
    mock_core = core;
    mock_prio = prio;
    worker_fn = fn;
    assert(!pthread_create(&mock_worker, NULL, thread_main, arg));
    mock_worker_started = true;
    *handle = (TaskHandle_t)&mock_worker;
    return pdPASS;
}

/* The worker stack is in PSRAM. */
BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t stack,
        void *arg, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core, UBaseType_t caps)
{
    assert(caps == MALLOC_CAP_SPIRAM);
    return xTaskCreatePinnedToCore(fn, name, stack, arg, prio, handle, core);
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return mock_worker_started && pthread_equal(pthread_self(), mock_worker)
        ? (TaskHandle_t)&mock_worker : (TaskHandle_t)1;
}

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task)
{
    assert(task == (TaskHandle_t)&mock_worker);
    return 1234;
}

int mock_cpu(void)
{
    return xTaskGetCurrentTaskHandle() == (TaskHandle_t)&mock_worker ? mock_core
        : mock_caller_core;
}

void mock_log(const char *format, ...)
{
}
