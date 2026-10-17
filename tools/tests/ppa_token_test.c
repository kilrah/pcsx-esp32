/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_nano_ppa.c on pthreads: a waiter whose wait ends after it was chosen
   but before its signal keeps the token (task and ISR give); FIFO order,
   a full queue, timeouts at each queue position and ring wrap; four threads
   with short waits, one owner at a time. */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <time.h>

#include "p4_nano_ppa.h"

struct sem
{
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    unsigned count;
};

/* A give to gate_sem stops until allowed. */
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed = PTHREAD_COND_INITIALIZER;
static SemaphoreHandle_t gate_sem;
static bool give_entered, allow_give, endless_wait;

static struct timespec deadline(unsigned ms)
{
    struct timespec t;

    assert(clock_gettime(CLOCK_REALTIME, &t) == 0);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000)
    {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    return t;
}

static void sem_init(struct sem *s)
{
    assert(pthread_mutex_init(&s->mutex, NULL) == 0);
    assert(pthread_cond_init(&s->changed, NULL) == 0);
    s->count = 0;
}

/* No signal is left over. */
static void sem_end(struct sem *s)
{
    assert(s->count == 0);
    assert(pthread_mutex_destroy(&s->mutex) == 0);
    assert(pthread_cond_destroy(&s->changed) == 0);
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    pthread_mutex_lock(&gate_lock);
    if (s == gate_sem && ticks == portMAX_DELAY)
    {
        endless_wait = true;
        pthread_cond_broadcast(&gate_changed);
    }
    pthread_mutex_unlock(&gate_lock);
    struct timespec until = deadline(ticks == portMAX_DELAY ? 5000 : ticks);
    pthread_mutex_lock(&s->mutex);
    while (!s->count)
    {
        int rc = ticks ? pthread_cond_timedwait(&s->changed, &s->mutex, &until) : ETIMEDOUT;
        if (rc == ETIMEDOUT)
        {
            assert(ticks != portMAX_DELAY);
            pthread_mutex_unlock(&s->mutex);
            return pdFALSE;
        }
        assert(rc == 0);
    }
    s->count--;
    pthread_mutex_unlock(&s->mutex);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    pthread_mutex_lock(&gate_lock);
    if (s == gate_sem)
    {
        give_entered = true;
        pthread_cond_broadcast(&gate_changed);
        struct timespec until = deadline(5000);
        while (!allow_give)
            assert(pthread_cond_timedwait(&gate_changed, &gate_lock, &until) == 0);
    }
    pthread_mutex_unlock(&gate_lock);
    pthread_mutex_lock(&s->mutex);
    assert(s->count == 0);
    s->count++;
    pthread_cond_signal(&s->changed);
    pthread_mutex_unlock(&s->mutex);
    return pdTRUE;
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    *woken = pdTRUE;
    return xSemaphoreGive(s);
}

#include "p4_nano_ppa.c"

static void pause_ms(unsigned ms)
{
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};

    nanosleep(&t, NULL);
}

static void wait_queue(unsigned n)
{
    for (unsigned i = 0; i < 3000; i++)
    {
        pthread_mutex_lock(&lock);
        bool ok = waiting == n;
        pthread_mutex_unlock(&lock);
        if (ok)
            return;
        pause_ms(1);
    }
    assert(!"queue wait timed out");
}

static void wait_gate(bool *value)
{
    struct timespec until = deadline(5000);

    pthread_mutex_lock(&gate_lock);
    while (!*value)
        assert(pthread_cond_timedwait(&gate_changed, &gate_lock, &until) == 0);
    pthread_mutex_unlock(&gate_lock);
}

struct request
{
    struct sem ready;
    TickType_t timeout;
    bool result;
    atomic_bool done;
};

static void request_init(struct request *r, TickType_t timeout)
{
    sem_init(&r->ready);
    r->timeout = timeout;
    r->result = false;
    atomic_init(&r->done, false);
}

static void *take_thread(void *arg)
{
    struct request *r = arg;

    r->result = p4_nano_ppa_blend_take(&r->ready, r->timeout);
    atomic_store(&r->done, true);
    return NULL;
}

static void *give_thread(void *arg)
{
    if (arg)
        p4_nano_ppa_blend_give_from_isr();
    else
        p4_nano_ppa_blend_give();
    return NULL;
}

/* The owner gives; the give stops after the waiter left the queue and
   before its signal. The waiter's wait ends meanwhile: it must wait for the
   signal and keep the token, and nobody else may take it. */
static void handoff_timeout(bool isr)
{
    struct sem owner, extra;
    struct request r;
    pthread_t taker, giver;

    sem_init(&owner);
    sem_init(&extra);
    request_init(&r, 20);
    assert(p4_nano_ppa_blend_take(&owner, 0));
    pthread_mutex_lock(&gate_lock);
    gate_sem = &r.ready;
    give_entered = allow_give = endless_wait = false;
    pthread_mutex_unlock(&gate_lock);
    assert(pthread_create(&taker, NULL, take_thread, &r) == 0);
    wait_queue(1);
    assert(pthread_create(&giver, NULL, give_thread, isr ? &owner : NULL) == 0);
    wait_gate(&give_entered);
    wait_gate(&endless_wait);
    assert(!atomic_load(&r.done));
    assert(!p4_nano_ppa_blend_take(&extra, 0));
    wait_queue(0);
    pthread_mutex_lock(&gate_lock);
    allow_give = true;
    pthread_cond_broadcast(&gate_changed);
    pthread_mutex_unlock(&gate_lock);
    assert(pthread_join(taker, NULL) == 0);
    assert(pthread_join(giver, NULL) == 0);
    assert(r.result);
    pthread_mutex_lock(&gate_lock);
    gate_sem = NULL;
    pthread_mutex_unlock(&gate_lock);
    p4_nano_ppa_blend_give();
    assert(p4_nano_ppa_blend_take(&extra, 0));
    p4_nano_ppa_blend_give();
    sem_end(&owner);
    sem_end(&extra);
    sem_end(&r.ready);
}

/* Four waiters fill the queue and get the token in call order; then one
   at each position times out and the others are served. More rounds than
   queue slots wrap the ring. */
static void fifo_and_timeouts(void)
{
    struct sem owner, extra;

    sem_init(&owner);
    sem_init(&extra);
    for (unsigned round = 0; round < 9; round++)
    {
        struct request r[4];
        pthread_t threads[4];
        unsigned cancel = round % 4;

        assert(p4_nano_ppa_blend_take(&owner, 0));
        for (unsigned i = 0; i < 4; i++)
        {
            request_init(&r[i], portMAX_DELAY);
            assert(pthread_create(&threads[i], NULL, take_thread, &r[i]) == 0);
            wait_queue(i + 1);
        }
        assert(!p4_nano_ppa_blend_take(&extra, 0));
        for (unsigned i = 0; i < 4; i++)
        {
            p4_nano_ppa_blend_give_from_isr();
            assert(pthread_join(threads[i], NULL) == 0);
            assert(r[i].result);
            for (unsigned j = i + 1; j < 4; j++)
                assert(!atomic_load(&r[j].done));
            sem_end(&r[i].ready);
        }
        p4_nano_ppa_blend_give();

        assert(p4_nano_ppa_blend_take(&owner, 0));
        for (unsigned i = 0; i < 4; i++)
        {
            request_init(&r[i], i == cancel ? 100 : portMAX_DELAY);
            assert(pthread_create(&threads[i], NULL, take_thread, &r[i]) == 0);
            wait_queue(i + 1);
        }
        assert(pthread_join(threads[cancel], NULL) == 0);
        assert(!r[cancel].result);
        wait_queue(3);
        for (unsigned i = 0; i < 4; i++)
        {
            if (i != cancel)
            {
                p4_nano_ppa_blend_give();
                assert(pthread_join(threads[i], NULL) == 0);
                assert(r[i].result);
            }
            sem_end(&r[i].ready);
        }
        p4_nano_ppa_blend_give();
    }
    sem_end(&owner);
    sem_end(&extra);
}

static atomic_uint active, owned;

struct stress
{
    unsigned id;
    struct sem ready;
};

static void *stress_thread(void *arg)
{
    struct stress *s = arg;

    for (unsigned i = 0; i < 10000; i++)
    {
        if (!p4_nano_ppa_blend_take(&s->ready, (i + s->id) % 3))
            continue;
        assert(atomic_fetch_add(&active, 1) == 0);
        if (i % 11 == 0)
            sched_yield();
        atomic_fetch_add(&owned, 1);
        assert(atomic_fetch_sub(&active, 1) == 1);
        if ((i + s->id) & 1)
            p4_nano_ppa_blend_give();
        else
            p4_nano_ppa_blend_give_from_isr();
    }
    return NULL;
}

int main(void)
{
    struct stress stress[4];
    pthread_t threads[4];

    handoff_timeout(false);
    handoff_timeout(true);
    fifo_and_timeouts();
    for (unsigned i = 0; i < 4; i++)
    {
        stress[i].id = i;
        sem_init(&stress[i].ready);
        assert(pthread_create(&threads[i], NULL, stress_thread, &stress[i]) == 0);
    }
    for (unsigned i = 0; i < 4; i++)
    {
        assert(pthread_join(threads[i], NULL) == 0);
        sem_end(&stress[i].ready);
    }
    assert(!busy && !waiting && !atomic_load(&active));
    printf("PASS blend token: handoff timeout, FIFO, timeouts, %u of 40000 owned\n",
            atomic_load(&owned));
    return 0;
}
