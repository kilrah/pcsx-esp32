/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_control_hold() with a frontend thread: while a hold is given, no
   frame and no state request runs, and new requests are busy; in a measured
   range it is refused without a stop. The event group runs on pthreads. */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "pcsx_control.c"

struct EventGroup
{
    pthread_mutex_t lock;
    pthread_cond_t changed;
    EventBits_t bits;
};

static struct EventGroup group = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0};
static pthread_t frontend;
/* The frontend stops after its next read of the bits, or before it sets
   HELD, until resumed. */
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed = PTHREAD_COND_INITIALIZER;
static bool gate_armed, gate_held, gate_waiting, timed_out;

EventGroupHandle_t xEventGroupCreate(void)
{
    return &group;
}

EventBits_t xEventGroupGetBits(EventGroupHandle_t g)
{
    pthread_mutex_lock(&g->lock);
    EventBits_t bits = g->bits;
    pthread_mutex_unlock(&g->lock);
    if (pthread_equal(pthread_self(), frontend))
    {
        pthread_mutex_lock(&gate_lock);
        if (gate_armed)
        {
            gate_armed = false;
            gate_waiting = true;
            pthread_cond_broadcast(&gate_changed);
            while (gate_waiting)
                pthread_cond_wait(&gate_changed, &gate_lock);
        }
        pthread_mutex_unlock(&gate_lock);
    }
    return bits;
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t set)
{
    if (set & HELD)
    {
        pthread_mutex_lock(&gate_lock);
        if (gate_held)
        {
            gate_held = false;
            gate_waiting = true;
            pthread_cond_broadcast(&gate_changed);
            while (gate_waiting)
                pthread_cond_wait(&gate_changed, &gate_lock);
        }
        pthread_mutex_unlock(&gate_lock);
    }
    pthread_mutex_lock(&g->lock);
    EventBits_t bits = g->bits |= set;
    pthread_cond_broadcast(&g->changed);
    pthread_mutex_unlock(&g->lock);
    return bits;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t clear)
{
    pthread_mutex_lock(&g->lock);
    EventBits_t bits = g->bits;
    g->bits &= ~clear;
    pthread_cond_broadcast(&g->changed);
    pthread_mutex_unlock(&g->lock);
    return bits;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t wait, int clear, int all,
        unsigned ticks)
{
    struct timespec end;

    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += ticks / 1000;
    end.tv_nsec += ticks % 1000 * 1000000L;
    if (end.tv_nsec >= 1000000000L)
    {
        end.tv_sec++;
        end.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&g->lock);
    while (all ? (g->bits & wait) != wait : !(g->bits & wait))
        if (ticks == portMAX_DELAY)
            pthread_cond_wait(&g->changed, &g->lock);
        else if (pthread_cond_timedwait(&g->changed, &g->lock, &end) == ETIMEDOUT)
        {
            __atomic_store_n(&timed_out, true, __ATOMIC_SEQ_CST);
            break;
        }
    EventBits_t bits = g->bits;
    if (clear && (all ? (bits & wait) == wait : bits & wait))
        g->bits &= ~wait;
    pthread_mutex_unlock(&g->lock);
    return bits;
}

void mock_log(const char *format, ...)
{
}

uint32_t pcsx_profile_frame_count(void)
{
    return 0;
}

static unsigned interruptions;
void pcsx_profile_interrupted(void)
{
    interruptions++;
}

static bool holding, quit, in_range, held_call;
static unsigned frames, states, resets, stops, last_slot;
static bool last_load;

bool pcsx_profile_quiet(void)
{
    return __atomic_load_n(&in_range, __ATOMIC_SEQ_CST);
}

static void quiesce(void)
{
    __atomic_add_fetch(&stops, 1, __ATOMIC_SEQ_CST);
}

/* Saves succeed and loads fail, so the result shows which ran. */
static esp_err_t state(bool load, unsigned slot)
{
    assert(!__atomic_load_n(&holding, __ATOMIC_SEQ_CST)
            || __atomic_load_n(&held_call, __ATOMIC_SEQ_CST));
    last_load = load;
    last_slot = slot;
    __atomic_add_fetch(&states, 1, __ATOMIC_SEQ_CST);
    return load ? ESP_FAIL : ESP_OK;
}

static void reset(void)
{
    assert(!__atomic_load_n(&holding, __ATOMIC_SEQ_CST));
    __atomic_add_fetch(&resets, 1, __ATOMIC_SEQ_CST);
}

static void *frontend_task(void *arg)
{
    for (;;)
    {
        pcsx_control_wait(quiesce, state, reset);
        if (__atomic_load_n(&quit, __ATOMIC_SEQ_CST))
            return NULL;
        /* A frame. */
        assert(!__atomic_load_n(&holding, __ATOMIC_SEQ_CST));
        __atomic_add_fetch(&frames, 1, __ATOMIC_SEQ_CST);
        usleep(50);
    }
}

static unsigned count(unsigned *counter)
{
    return __atomic_load_n(counter, __ATOMIC_SEQ_CST);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void wait_stopped(void)
{
    while (!(xEventGroupGetBits(control) & STOPPED))
        usleep(100);
}

/* Holds and checks that nothing runs and requests are busy, then releases.
   False when a request was queued or running. */
static bool hold_still(void)
{
    if (!pcsx_control_hold(1000))
        return false;
    __atomic_store_n(&holding, true, __ATOMIC_SEQ_CST);
    unsigned f = count(&frames), s = count(&states), r = count(&resets);
    pcsx_control_set_running(rand() & 1);
    assert(!pcsx_control_request_state(true, 0, false) && !pcsx_control_request_reset());
    assert(!pcsx_control_hold(10));
    /* The holder's save or load runs on the frontend thread, then nothing. */
    if (rand() & 1)
    {
        bool load = rand() & 1;
        unsigned slot = rand() % 2 ? PCSX_CONTROL_AUTO_SLOT : (unsigned)rand() % 10;
        __atomic_store_n(&held_call, true, __ATOMIC_SEQ_CST);
        assert(pcsx_control_held_state(load, slot) == (load ? ESP_FAIL : ESP_OK));
        __atomic_store_n(&held_call, false, __ATOMIC_SEQ_CST);
        assert(count(&states) == s + 1 && last_load == load && last_slot == slot);
        s++;
    }
    assert(pcsx_control_held_state(false, PCSX_CONTROL_AUTO_SLOT + 1) == ESP_ERR_INVALID_ARG);
    usleep(2000);
    assert(count(&frames) == f && count(&states) == s && count(&resets) == r);
    __atomic_store_n(&holding, false, __ATOMIC_SEQ_CST);
    pcsx_control_release();
    return true;
}

/* The frontend has read the bits and waits at the gate. */
static void stop_at_gate(void)
{
    pthread_mutex_lock(&gate_lock);
    while (!gate_waiting)
        pthread_cond_wait(&gate_changed, &gate_lock);
    pthread_mutex_unlock(&gate_lock);
}

static void open_gate(void)
{
    pthread_mutex_lock(&gate_lock);
    gate_waiting = false;
    pthread_cond_broadcast(&gate_changed);
    pthread_mutex_unlock(&gate_lock);
}

/* The frontend has taken the hold and waits before HELD; the holder's wait
   times out meanwhile. Requests stay busy. */
static void *open_after_timeout(void *arg)
{
    stop_at_gate();
    assert((__atomic_load_n(&state_request, __ATOMIC_ACQUIRE) & REQUEST_KIND)
            == (HOLD_REQUEST | HOLD_TAKEN));
    while (!__atomic_load_n(&timed_out, __ATOMIC_SEQ_CST))
        usleep(100);
    assert(!pcsx_control_request_state(true, 0, false) && !pcsx_control_request_reset());
    open_gate();
    return NULL;
}

int main(void)
{
    assert(pcsx_control_init() == ESP_OK);
    pthread_create(&frontend, NULL, frontend_task, NULL);

    /* A frontend that read a resume before the hold may still run a frame,
       so the hold is not given until it comes back. */
    pcsx_control_set_running(false);
    wait_stopped();
    pthread_mutex_lock(&gate_lock);
    gate_armed = true;
    pthread_mutex_unlock(&gate_lock);
    pcsx_control_set_running(true);
    stop_at_gate();
    assert(!pcsx_control_hold(50));
    open_gate();
    pcsx_control_set_running(true);
    assert(hold_still());
    pcsx_control_set_running(true);

    /* A queued or running request makes the hold busy; after it, the hold is
       given, and requests made meanwhile are busy. */
    pcsx_control_set_running(false);
    wait_stopped();
    pthread_mutex_lock(&gate_lock);
    gate_armed = true;
    pthread_mutex_unlock(&gate_lock);
    unsigned s = count(&states);
    uint32_t ticket = pcsx_control_request_state(true, 0, false);
    assert(ticket);
    stop_at_gate();
    assert(!pcsx_control_hold(1000));
    open_gate();
    esp_err_t result;
    while (!pcsx_control_result(ticket, &result))
        usleep(100);
    assert(count(&states) == s + 1);
    assert(hold_still());
    /* The queue is free again at once; the auto slot is the last one. */
    assert(!pcsx_control_request_state(false, PCSX_CONTROL_AUTO_SLOT + 1, false));
    ticket = pcsx_control_request_state(false, PCSX_CONTROL_AUTO_SLOT, false);
    assert(ticket);
    pcsx_control_set_running(true);
    while (!pcsx_control_result(ticket, &result))
        usleep(100);
    assert(result == ESP_OK && !last_load && last_slot == PCSX_CONTROL_AUTO_SLOT);
    ticket = pcsx_control_request_state(false, 1, false);
    assert(ticket);
    pcsx_control_set_running(true);
    while (!pcsx_control_result(ticket, &result))
        usleep(100);

    /* A measured range: the hold is refused at the next boundary, before any
       stop, and the game runs on. The queue is free again at once. */
    unsigned f = count(&frames), q = count(&stops);
    __atomic_store_n(&in_range, true, __ATOMIC_SEQ_CST);
    double start = now();
    assert(!pcsx_control_hold(1000));
    assert(now() - start < 0.5);
    while (count(&frames) < f + 20)
        usleep(100);
    assert(count(&stops) == q && !(xEventGroupGetBits(control) & STOPPED));
    __atomic_store_n(&in_range, false, __ATOMIC_SEQ_CST);
    assert(hold_still());
    pcsx_control_set_running(true);

    /* Taken as the wait times out: the hold is given once HELD is set; after
       the release the queue is free. */
    pthread_t opener;
    pthread_mutex_lock(&gate_lock);
    gate_held = true;
    pthread_mutex_unlock(&gate_lock);
    __atomic_store_n(&timed_out, false, __ATOMIC_SEQ_CST);
    pthread_create(&opener, NULL, open_after_timeout, NULL);
    assert(pcsx_control_hold(20));
    pthread_join(opener, NULL);
    assert(__atomic_load_n(&timed_out, __ATOMIC_SEQ_CST));
    assert(xEventGroupGetBits(control) & STOPPED);
    pcsx_control_release();
    ticket = pcsx_control_request_state(false, 1, false);
    assert(ticket);
    while (!pcsx_control_result(ticket, &result))
        usleep(100);

    /* Random resumes, stops, requests and holds. */
    unsigned given = 0;
    srand(1);
    for (int i = 0; i < 3000; i++)
    {
        switch (rand() % 4)
        {
        case 0:
            pcsx_control_set_running(rand() & 1);
            break;
        case 1:
            if (rand() & 1)
                pcsx_control_request_state(rand() & 1, rand() % 11, false);
            else
                pcsx_control_request_reset();
            break;
        default:
            given += hold_still();
            break;
        }
        usleep(rand() % 200);
    }
    assert(given > 100);

    __atomic_store_n(&quit, true, __ATOMIC_SEQ_CST);
    pcsx_control_set_running(true);
    pthread_join(frontend, NULL);
    /* Rule pins: -1, 0 or 1; other rules are ignored */
    assert(pcsx_control_rule_pin(PCSX_RULE_PREFETCH) == -1);
    pcsx_control_pin_rule(PCSX_RULE_PREFETCH, 5);
    pcsx_control_pin_rule(PCSX_RULES, 0);
    assert(pcsx_control_rule_pin(PCSX_RULE_PREFETCH) == 1 && pcsx_control_rule_pin(PCSX_RULES) == -1);
    pcsx_control_pin_rule(PCSX_RULE_PREFETCH, 0);
    assert(pcsx_control_rule_pin(PCSX_RULE_PREFETCH) == 0);
    pcsx_control_pin_rule(PCSX_RULE_PREFETCH, -3);
    assert(pcsx_control_rule_pin(PCSX_RULE_PREFETCH) == -1);
    printf("control hold OK: %u holds, %u frames, %u states, %u resets\n", given, frames,
            states, resets);
    return 0;
}
