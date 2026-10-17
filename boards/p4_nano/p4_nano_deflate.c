/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_deflate.h"

#include <stdbool.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "miniz.h"

/* Greedy parsing, 6 probes. On states, more probes save about 1% of the
   bytes and cost more time than they save on the serial line. */
#ifndef P4_NANO_DEFLATE_FLAGS
#define P4_NANO_DEFLATE_FLAGS (TDEFL_GREEDY_PARSING_FLAG | 6)
#endif
/* The task stack is in PSRAM; the ROM compressor uses about 7 KiB. */
#define STACK_BYTES 10240

struct p4_nano_deflater
{
    TaskHandle_t task;
    /* Job request, job completion, shutdown ready. */
    SemaphoreHandle_t start, done, ended;
    /* About 160 KiB; the ROM build has no malloc. */
    tdefl_compressor *state;
    const uint8_t *data;
    uint8_t *out;
    size_t size, result;
    bool quit;
    /* A run not yet waited for; only the caller uses it. */
    bool running;
};

static size_t deflate(tdefl_compressor *state, const uint8_t *data, size_t size, uint8_t *out)
{
    size_t in = size, n = size;

    /* DONE only when all of the stream fit in out. */
    if (!size || tdefl_init(state, NULL, NULL, P4_NANO_DEFLATE_FLAGS) != TDEFL_STATUS_OKAY
            || tdefl_compress(state, data, &in, out, &n, TDEFL_FINISH) != TDEFL_STATUS_DONE
            || in != size || n >= size)
        return 0;
    return n;
}

static void deflater_task(void *arg)
{
    struct p4_nano_deflater *d = arg;

    while (xSemaphoreTake(d->start, portMAX_DELAY) == pdTRUE && !d->quit)
    {
        d->result = deflate(d->state, d->data, d->size, d->out);
        xSemaphoreGive(d->done);
    }
    xSemaphoreGive(d->ended);
    /* p4_nano_deflater_stop() deletes the task. */
    vTaskSuspend(NULL);
}

void p4_nano_deflater_stop(struct p4_nano_deflater *d)
{
    if (!d)
        return;
    if (d->task)
    {
        if (d->running)
            p4_nano_deflater_wait(d);
        d->quit = true;
        xSemaphoreGive(d->start);
        xSemaphoreTake(d->ended, portMAX_DELAY);
        vTaskDeleteWithCaps(d->task);
    }
    if (d->start)
        vSemaphoreDelete(d->start);
    if (d->done)
        vSemaphoreDelete(d->done);
    if (d->ended)
        vSemaphoreDelete(d->ended);
    free(d->state);
    free(d);
}

struct p4_nano_deflater *p4_nano_deflater_start(void)
{
    struct p4_nano_deflater *d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_SPIRAM);

    if (!d)
        return NULL;
    d->state = heap_caps_malloc(sizeof(*d->state), MALLOC_CAP_SPIRAM);
    d->start = xSemaphoreCreateBinary();
    d->done = xSemaphoreCreateBinary();
    d->ended = xSemaphoreCreateBinary();
    if (!d->state || !d->start || !d->done || !d->ended
            || xTaskCreatePinnedToCoreWithCaps(deflater_task, "pcsx_deflate", STACK_BYTES, d,
                    tskIDLE_PRIORITY + 1, &d->task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        d->task = NULL;
        p4_nano_deflater_stop(d);
        return NULL;
    }
    return d;
}

void p4_nano_deflater_run(struct p4_nano_deflater *d, const uint8_t *data, size_t size,
        uint8_t *out)
{
    d->data = data;
    d->size = size;
    d->out = out;
    d->running = true;
    xSemaphoreGive(d->start);
}

size_t p4_nano_deflater_wait(struct p4_nano_deflater *d)
{
    xSemaphoreTake(d->done, portMAX_DELAY);
    d->running = false;
    return d->result;
}

size_t p4_nano_deflate(const uint8_t *data, size_t size, uint8_t *out)
{
    struct p4_nano_deflater *d = p4_nano_deflater_start();
    size_t n = 0;

    if (d)
    {
        p4_nano_deflater_run(d, data, size, out);
        n = p4_nano_deflater_wait(d);
    }
    p4_nano_deflater_stop(d);
    return n;
}
