/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_threads.c with CONFIG_PCSX_PACE_GPU: the GPU thread's idle total
   counts a wait still open up to the moment it is read, so a frame inside a
   long wait sees its share and the next frame not the whole of it; the
   hold sleeps only with the timer and counts in the wait total. Then a
   writer thread opening and closing waits against a reader: the snapshot
   never goes back. */

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "esp_pthread.h"
#include "freertos/task.h"
#include "pcsx_profile.h"

_Thread_local int mock_core;
static atomic_llong clock_us;
static bool timer_ok = true;
static unsigned sleeps;

int64_t esp_timer_get_time(void) { return atomic_load(&clock_us); }
esp_pthread_cfg_t esp_pthread_get_default_config(void) { return (esp_pthread_cfg_t){0}; }
int esp_pthread_get_cfg(esp_pthread_cfg_t *cfg) { *cfg = (esp_pthread_cfg_t){0}; return ESP_OK; }
int esp_pthread_set_cfg(const esp_pthread_cfg_t *cfg) { (void)cfg; return ESP_OK; }
void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t us) { (void)phase; (void)us; }
void pcsx_profile_gpu_wait(const void *caller, bool cond, uint32_t us) { (void)caller; (void)cond; (void)us; }
void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value) { (void)event; (void)value; }
uint32_t pcsx_profile_frame_count(void) { return 0; }
void pcsx_profile_interrupted(void) {}
bool pcsx_profile_quiet(void) { return false; }
static _Thread_local char mock_task;
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &mock_task; }
unsigned ulTaskGetIdleRunTimeCounterForCore(int core) { (void)core; return 0; }
void vTaskDelay(unsigned ticks) { (void)ticks; }

bool pcsx_sleep_try_us(uint32_t us)
{
    sleeps++;
    if (!timer_ok)
        return false;
    atomic_fetch_add(&clock_us, us + 30);	/* a late wake */
    return true;
}

void pcsx_sleep_us(uint32_t us)
{
    (void)us;
    assert(0);	/* the hold never takes the tick fallback */
}

/* Right after the end time is read in idle_change(): a reader takes a
   snapshot there, with the clock moved on */
static atomic_int hook_on, reader_go, reader_done;
static uint32_t race_value;
static void idle_hook(void)
{
    if (!atomic_load(&hook_on))
        return;
    atomic_store(&hook_on, 0);
    atomic_fetch_add(&clock_us, 100);	/* the writer preempted */
    atomic_store(&reader_go, 1);
    /* the reader reads now; it may wait for this change to end */
    struct timespec t = {0, 20 * 1000 * 1000};
    nanosleep(&t, NULL);
}
#define PCSX_THREADS_IDLE_HOOK idle_hook

#include "pcsx_threads.c"

static void *race_reader(void *arg)
{
    (void)arg;
    while (!atomic_load(&reader_go))
        ;
    race_value = pcsx_threads_gpu_idle_us();
    atomic_store(&reader_done, 1);
    return NULL;
}

static atomic_int stop;

static void *writer(void *arg)
{
    (void)arg;
    for (int i = 0; i < 200000; i++)
    {
        atomic_fetch_add(&clock_us, 3);
        idle_change(true);
        atomic_fetch_add(&clock_us, 5);
        idle_change(false);
    }
    atomic_store(&stop, 1);
    return NULL;
}

int main(void)
{
    /* A wait from 1000 to 6000 us, a frame from 2000 to 5000 */
    atomic_store(&clock_us, 1000);
    idle_change(true);
    atomic_store(&clock_us, 2000);
    uint32_t a = pcsx_threads_gpu_idle_us();
    atomic_store(&clock_us, 5000);
    uint32_t b = pcsx_threads_gpu_idle_us();
    assert(b - a == 3000);
    atomic_store(&clock_us, 6000);
    idle_change(false);
    atomic_store(&clock_us, 8000);
    uint32_t c = pcsx_threads_gpu_idle_us();
    assert(c - b == 1000);	/* the next frame: only its part */
    assert(c == 5000);
    /* closed: no growth */
    atomic_store(&clock_us, 9000);
    assert(pcsx_threads_gpu_idle_us() == c);

    /* A wait open from 9000 closes at 15000; the
       writer is preempted right after it read the end time, the clock moves
       on by 100 and a reader takes a snapshot. That snapshot must not be
       more than the closed total (a later snapshot would go back). */
    atomic_store(&clock_us, 9000);
    idle_change(true);
    atomic_store(&clock_us, 15000);
    pthread_t r;
    pthread_create(&r, NULL, race_reader, NULL);
    atomic_store(&hook_on, 1);
    idle_change(false);
    pthread_join(r, NULL);
    uint32_t closed = pcsx_threads_gpu_idle_us();
    printf("race: reader %u, closed %u\n", race_value, closed);
    assert(closed == c + 6000 && (int32_t)(closed - race_value) >= 0);
    c = closed;
    atomic_store(&reader_go, 0);

    /* The hold: timer only, counted in the wait total */
    uint32_t w = pcsx_threads_wait_us();
    assert(pcsx_threads_hold_us(2000) == 2030 && pcsx_threads_wait_us() - w == 2030);
    timer_ok = false;
    assert(pcsx_threads_hold_us(2000) == 0 && pcsx_threads_wait_us() - w == 2030 && sleeps == 2);

    /* A writer against a reader: monotonic, never more than the clock moved */
    pthread_t t;
    uint32_t last = pcsx_threads_gpu_idle_us(), start_clock = (uint32_t)atomic_load(&clock_us);
    pthread_create(&t, NULL, writer, NULL);
    unsigned reads = 0;
    while (!atomic_load(&stop))
    {
        uint32_t now = pcsx_threads_gpu_idle_us();
        assert((int32_t)(now - last) >= 0);
        assert(now - c <= (uint32_t)atomic_load(&clock_us) - start_clock + 1);
        last = now;
        reads++;
    }
    pthread_join(t, NULL);
    assert(pcsx_threads_gpu_idle_us() - c == 200000u * 5);
    printf("PASS threads idle (%u reads)\n", reads);
    return 0;
}
