/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_nano_deflate.c on the miniz of libchdr, built with TDEFL_LESS_MEMORY as
   in the ROM. Tasks and semaphores run on pthreads. */

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "miniz.h"
#include "p4_nano_deflate.h"

/* Failures to inject: the compressor state, the deflater, the Nth semaphore
   (from 1), the task. */
static bool no_memory, no_deflater, no_task;
static int no_semaphore, tasks, semaphores, created;

void *heap_caps_malloc(size_t size, unsigned caps)
{
    assert(caps == MALLOC_CAP_SPIRAM);
    return no_memory ? NULL : malloc(size);
}

void *heap_caps_calloc(size_t count, size_t size, unsigned caps)
{
    assert(caps == MALLOC_CAP_SPIRAM);
    return no_deflater ? NULL : calloc(count, size);
}

struct mock_task
{
    pthread_t thread;
    TaskFunction_t code;
    void *arg;
};

static void *run_task(void *arg)
{
    struct mock_task *task = arg;

    task->code(task->arg);
    return NULL;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t code, const char *name,
        uint32_t stack, void *arg, UBaseType_t priority, TaskHandle_t *handle, BaseType_t core,
        UBaseType_t caps)
{
    struct mock_task *task;

    /* The stack is in PSRAM. */
    assert(caps == MALLOC_CAP_SPIRAM && stack >= 8192);
    if (no_task)
        return pdFALSE;
    task = calloc(1, sizeof(*task));
    task->code = code;
    task->arg = arg;
    assert(!pthread_create(&task->thread, NULL, run_task, task));
    *handle = task;
    __atomic_add_fetch(&tasks, 1, __ATOMIC_SEQ_CST);
    return pdPASS;
}

/* Only the task itself, after its last give. */
void vTaskSuspend(TaskHandle_t task)
{
    assert(!task);
    pthread_exit(NULL);
}

void vTaskDeleteWithCaps(TaskHandle_t task)
{
    assert(!pthread_join(task->thread, NULL));
    free(task);
    __atomic_sub_fetch(&tasks, 1, __ATOMIC_SEQ_CST);
}

struct mock_semaphore
{
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool given;
};

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    if (++created == no_semaphore)
        return NULL;
    struct mock_semaphore *s = calloc(1, sizeof(*s));

    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->changed, NULL);
    __atomic_add_fetch(&semaphores, 1, __ATOMIC_SEQ_CST);
    return s;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t ticks)
{
    assert(ticks == portMAX_DELAY);
    pthread_mutex_lock(&s->lock);
    while (!s->given)
        pthread_cond_wait(&s->changed, &s->lock);
    s->given = false;
    pthread_mutex_unlock(&s->lock);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&s->lock);
    BaseType_t result = s->given ? pdFALSE : pdTRUE;
    s->given = true;
    pthread_cond_signal(&s->changed);
    pthread_mutex_unlock(&s->lock);
    return result;
}

void vSemaphoreDelete(SemaphoreHandle_t s)
{
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->changed);
    free(s);
    __atomic_sub_fetch(&semaphores, 1, __ATOMIC_SEQ_CST);
}

/* Deflates and inflates back; returns the deflated size. */
static size_t round_trip(const uint8_t *data, size_t size)
{
    uint8_t *packed = malloc(size + 1), *back = malloc(size + 1);
    size_t n;

    assert(packed && back);
    packed[size] = 0x5a;
    n = p4_nano_deflate(data, size, packed);
    assert((size ? n < size : !n) && packed[size] == 0x5a);
    if (n)
    {
        assert(tinfl_decompress_mem_to_mem(back, size + 1, packed, n, 0) == size);
        assert(!memcmp(back, data, size));
        /* The same input gives the same stream. */
        assert(p4_nano_deflate(data, size, back) == n && !memcmp(back, packed, n));
    }
    free(packed);
    free(back);
    return n;
}

int main(void)
{
    static uint8_t picture[320 * 240 * 2], state[65536], noise[65536], out[2][320 * 240 * 2];
    uint32_t x = 1;

    /* A gradient screen, a state with runs and repeats, and noise. */
    for (size_t i = 0; i < sizeof(picture) / 2; i++)
    {
        unsigned pixel = (i % 320 / 10) << 11 | (i / 320 / 4) << 5 | (i / 3200 & 31);
        picture[2 * i] = pixel;
        picture[2 * i + 1] = pixel >> 8;
    }
    for (size_t i = 0; i < sizeof(state); i++)
        state[i] = i < 20000 ? 0 : i < 40000 ? (uint8_t)(i * 7 / 64) : (uint8_t)(i % 97 * 3);
    for (size_t i = 0; i < sizeof(noise); i++)
    {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        noise[i] = x;
    }
    size_t shot = round_trip(picture, sizeof(picture));
    size_t packed = round_trip(state, sizeof(state));
    assert(shot && shot < sizeof(picture) / 4 && packed && packed < sizeof(state) / 4);
    /* Not smaller: 0, and the caller sends the data as it is. */
    assert(!round_trip(noise, sizeof(noise)));
    assert(!round_trip(state, 1) && !round_trip(state, 0));

    /* One task for several runs; the caller works while one runs. */
    struct p4_nano_deflater *d = p4_nano_deflater_start();
    assert(d && tasks == 1);
    p4_nano_deflater_run(d, picture, sizeof(picture), out[0]);
    memset(out[1], 0, sizeof(out[1]));
    assert(p4_nano_deflater_wait(d) == shot);
    p4_nano_deflater_run(d, noise, sizeof(noise), out[1]);
    assert(!p4_nano_deflater_wait(d));
    p4_nano_deflater_run(d, state, sizeof(state), out[1]);
    assert(p4_nano_deflater_wait(d) == packed);
    /* A stop with a run still going waits for it, at once or a little later. */
    p4_nano_deflater_run(d, picture, sizeof(picture), out[0]);
    p4_nano_deflater_stop(d);
    for (int i = 0; i < 100; i++)
    {
        d = p4_nano_deflater_start();
        assert(d);
        p4_nano_deflater_run(d, state, sizeof(state), out[i & 1]);
        usleep(i % 4 * 50);
        p4_nano_deflater_stop(d);
    }
    p4_nano_deflater_stop(NULL);
    assert(!tasks && !semaphores);

    /* Without memory, a semaphore or a task: NULL, nothing left. */
    no_deflater = true;
    assert(!p4_nano_deflater_start());
    no_deflater = false;
    no_memory = true;
    assert(!p4_nano_deflater_start() && !round_trip(state, sizeof(state)));
    no_memory = false;
    for (no_semaphore = 1; no_semaphore <= 3; no_semaphore++)
    {
        created = 0;
        assert(!p4_nano_deflater_start());
    }
    no_semaphore = 0;
    no_task = true;
    assert(!p4_nano_deflater_start() && !round_trip(state, sizeof(state)));
    assert(!tasks && !semaphores);
    printf("deflate OK: picture %zu -> %zu, state %zu -> %zu\n", sizeof(picture), shot,
            sizeof(state), packed);
    return 0;
}
