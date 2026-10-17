/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The IDF v6.1 done callback runs after engine release. FIFO token handoff
   avoids the driver's queue/release race and priority starvation. */

#include "p4_nano_ppa.h"

#include <stddef.h>

#define WAITERS 4

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static bool busy;
static SemaphoreHandle_t waiters[WAITERS];
static unsigned first, waiting;

bool p4_nano_ppa_blend_take(SemaphoreHandle_t ready, TickType_t wait)
{
    bool owner = false, queued = false, removed = false;

    portENTER_CRITICAL(&lock);
    if (!busy)
        busy = owner = true;
    else if (waiting < WAITERS)
    {
        waiters[(first + waiting++) % WAITERS] = ready;
        queued = true;
    }
    portEXIT_CRITICAL(&lock);
    if (owner)
        return true;
    if (!queued)
        return false;
    if (xSemaphoreTake(ready, wait) == pdTRUE)
        return true;

    /* Timed out: leave the queue, unless the token is on its way */
    portENTER_CRITICAL(&lock);
    for (unsigned i = 0; i < waiting && !removed; i++)
        if (waiters[(first + i) % WAITERS] == ready)
        {
            for (unsigned j = i; j + 1 < waiting; j++)
                waiters[(first + j) % WAITERS] = waiters[(first + j + 1) % WAITERS];
            waiting--;
            removed = true;
        }
    portEXIT_CRITICAL(&lock);
    if (removed)
        return false;
    xSemaphoreTake(ready, portMAX_DELAY);
    return true;
}

/* Called under lock. Keep busy set until the selected waiter gets its signal. */
static SemaphoreHandle_t next_owner(void)
{
    SemaphoreHandle_t next = NULL;

    if (waiting)
    {
        next = waiters[first];
        first = (first + 1) % WAITERS;
        waiting--;
    }
    else
        busy = false;
    return next;
}

void p4_nano_ppa_blend_give(void)
{
    portENTER_CRITICAL(&lock);
    SemaphoreHandle_t next = next_owner();
    portEXIT_CRITICAL(&lock);
    if (next)
        xSemaphoreGive(next);
}

bool p4_nano_ppa_blend_give_from_isr(void)
{
    BaseType_t woken = pdFALSE;

    portENTER_CRITICAL_ISR(&lock);
    SemaphoreHandle_t next = next_owner();
    portEXIT_CRITICAL_ISR(&lock);
    if (next)
        xSemaphoreGiveFromISR(next, &woken);
    return woken == pdTRUE;
}
