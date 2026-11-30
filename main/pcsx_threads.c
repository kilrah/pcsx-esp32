/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Core threads on pthreads. The GPU renderer runs on CPU1. */

#include "sdkconfig.h"

#if CONFIG_PCSX_GPU_THREAD

#include "pcsx_profile.h"
#include "pcsx_threads.h"
#include "pcsx_sleep.h"
#include "pcsxr-threads.h"

#include <pthread.h>
#include <stdlib.h>

#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_pthread.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "pcsx_threads"

/* Below the LCD task, which shares CPU1. */
#define THREAD_PRIO 4
#define THREAD_STACK (6 * 1024)	/* about 2 KB used in game */
/* The task watchdog needs the idle task of CPU1 to run. */
#define YIELD_INTERVAL_US 1000000
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1
_Static_assert(YIELD_INTERVAL_US * 4 <= CONFIG_ESP_TASK_WDT_TIMEOUT_S * 1000000LL,
        "the GPU thread yields well within the task watchdog timeout");
#endif

struct sthread
{
    pthread_t thread;
    void (*func)(void *);
};

struct slock
{
    pthread_mutex_t mutex;
};

struct scond
{
    pthread_cond_t cond;
};

int pcsxr_sthread_core_count = portNUM_PROCESSORS;
static TaskHandle_t gpu_task;
static int64_t yield_us;
static uint32_t idle_us;
static uint32_t wait_us;

void pcsxr_sthread_init(void)
{
}

/* Run time of the idle task of this core; current while this task runs. */
static uint32_t idle_time(void)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    return ulTaskGetIdleRunTimeCounterForCore(esp_cpu_get_core_id());
#else
    /* Without run time stats, each check yields. */
    return 0;
#endif
}

/* Each yield waits for the next tick. No yield is needed if the idle task
   ran since the last check. */
static void yield_gpu(void)
{
    int64_t start = esp_timer_get_time();

    if (start - yield_us < YIELD_INTERVAL_US)
        return;
    uint32_t idle = idle_time();
    if (idle == idle_us)
    {
        vTaskDelay(1);
        idle = idle_time();
        pcsx_profile_output(PCSX_PROFILE_OUT_GPU_YIELD, esp_timer_get_time() - start);
    }
    idle_us = idle;
    yield_us = esp_timer_get_time();
}

static void *thread_main(void *arg)
{
    struct sthread *t = arg;

    yield_us = esp_timer_get_time();
    idle_us = idle_time();
    __atomic_store_n(&gpu_task, xTaskGetCurrentTaskHandle(), __ATOMIC_RELAXED);
    t->func(NULL);
    __atomic_store_n(&gpu_task, NULL, __ATOMIC_RELAXED);
    return NULL;
}

sthread_t *pcsxr_sthread_create(void (*thread_func)(void *),
        enum pcsxr_thread_type type)
{
    esp_pthread_cfg_t saved, cfg = esp_pthread_get_default_config();
    bool restore = esp_pthread_get_cfg(&saved) == ESP_OK;
    struct sthread *t;
    int ret;

    if (type != PCSXRT_GPU)
        return NULL;
    t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->func = thread_func;
    /* The setting applies to threads that this task creates next. */
    cfg.thread_name = "pcsx_gpu";
    cfg.pin_to_core = 1;
    cfg.prio = THREAD_PRIO;
    cfg.stack_size = THREAD_STACK;
    cfg.stack_alloc_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    if (esp_pthread_set_cfg(&cfg) != ESP_OK)
    {
        free(t);
        return NULL;
    }
    ret = pthread_create(&t->thread, NULL, thread_main, t);
    if (restore)
        esp_pthread_set_cfg(&saved);
    else
    {
        cfg = esp_pthread_get_default_config();
        esp_pthread_set_cfg(&cfg);
    }
    if (ret)
    {
        ESP_LOGE(TAG, "GPU thread: %d", ret);
        free(t);
        return NULL;
    }
    ESP_LOGI(TAG, "GPU thread on CPU1");
    return t;
}

void sthread_join(struct sthread *thread)
{
    if (!thread)
        return;
    pthread_join(thread->thread, NULL);
    free(thread);
}

struct slock *slock_new(void)
{
    struct slock *lock = malloc(sizeof(*lock));

    if (lock && pthread_mutex_init(&lock->mutex, NULL))
    {
        free(lock);
        lock = NULL;
    }
    return lock;
}

void slock_free(struct slock *lock)
{
    if (!lock)
        return;
    pthread_mutex_destroy(&lock->mutex);
    free(lock);
}

/* Waits on CPU0 count as GPU time, also by call site. */
static void record_wait(const void *caller, bool cond, int64_t start)
{
    uint32_t duration = esp_timer_get_time() - start;

    __atomic_fetch_add(&wait_us, duration, __ATOMIC_RELAXED);
    pcsx_profile_record(PCSX_PROFILE_GPU_WAIT, duration);
    pcsx_profile_gpu_wait(caller, cond, duration);
}

void *pcsx_threads_gpu_task(void)
{
    return __atomic_load_n(&gpu_task, __ATOMIC_RELAXED);
}

uint32_t pcsx_threads_wait_us(void)
{
    return __atomic_load_n(&wait_us, __ATOMIC_RELAXED);
}

#if CONFIG_PCSX_PACE_GPU
/* The GPU thread's waits for commands (queue empty): the total of the
   ended ones and the start of the open one, changed by the GPU thread
   under idle_seq (odd while it changes them), read by the frontend */
static uint32_t gpu_idle_us, idle_seq, idle_since;
static bool idle_open;

/* The time is read after the odd count is out: a reader that saw the wait
   open at some time read its count before this change began, so before
   the time read here, and never counts more than the change will close. */
static void idle_change(bool open)
{
    __atomic_fetch_add(&idle_seq, 1, __ATOMIC_ACQ_REL);
    uint32_t now = (uint32_t)esp_timer_get_time();
#ifdef PCSX_THREADS_IDLE_HOOK
    PCSX_THREADS_IDLE_HOOK();
#endif
    if (!open)
        __atomic_store_n(&gpu_idle_us, gpu_idle_us + (now - idle_since), __ATOMIC_RELAXED);
    __atomic_store_n(&idle_since, now, __ATOMIC_RELAXED);
    __atomic_store_n(&idle_open, open, __ATOMIC_RELAXED);
    __atomic_fetch_add(&idle_seq, 1, __ATOMIC_RELEASE);
}

uint32_t pcsx_threads_hold_us(uint32_t us)
{
    int64_t start = esp_timer_get_time();

    /* a tick delay would hold whole ticks: no hold then */
    if (!pcsx_sleep_try_us(us))
        return 0;
    uint32_t held = esp_timer_get_time() - start;
    __atomic_fetch_add(&wait_us, held, __ATOMIC_RELAXED);
    return held;
}

uint32_t pcsx_threads_gpu_idle_us(void)
{
    for (;;)
    {
        uint32_t seq = __atomic_load_n(&idle_seq, __ATOMIC_ACQUIRE);
        uint32_t total = __atomic_load_n(&gpu_idle_us, __ATOMIC_RELAXED);
        uint32_t since = __atomic_load_n(&idle_since, __ATOMIC_RELAXED);
        bool open = __atomic_load_n(&idle_open, __ATOMIC_RELAXED);
        uint32_t now = (uint32_t)esp_timer_get_time();

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!(seq & 1) && __atomic_load_n(&idle_seq, __ATOMIC_RELAXED) == seq)
            /* a wait still open counts up to now */
            return total + (open ? now - since : 0);
    }
}
#endif

void slock_lock(struct slock *lock)
{
    if (esp_cpu_get_core_id() == 0)
    {
        if (!pthread_mutex_trylock(&lock->mutex))
            return;
        int64_t start = esp_timer_get_time();
        pthread_mutex_lock(&lock->mutex);
        record_wait(__builtin_return_address(0), false, start);
        return;
    }
    pthread_mutex_lock(&lock->mutex);
}

void slock_unlock(struct slock *lock)
{
    pthread_mutex_unlock(&lock->mutex);
    /* Yield only after the GPU thread releases the queue lock. */
    if (xTaskGetCurrentTaskHandle() == __atomic_load_n(&gpu_task, __ATOMIC_RELAXED))
        yield_gpu();
}

struct scond *scond_new(void)
{
    struct scond *cond = malloc(sizeof(*cond));

    if (cond && pthread_cond_init(&cond->cond, NULL))
    {
        free(cond);
        cond = NULL;
    }
    return cond;
}

void scond_free(struct scond *cond)
{
    if (!cond)
        return;
    pthread_cond_destroy(&cond->cond);
    free(cond);
}

/* Elapsed wait includes wakeup scheduling and mutex reacquisition. */
void scond_wait(struct scond *cond, struct slock *lock)
{
    int64_t start;

    if (esp_cpu_get_core_id() != 0)
    {
#if CONFIG_PCSX_PACE_GPU
        /* the GPU thread waits here only for commands */
        if (xTaskGetCurrentTaskHandle() == __atomic_load_n(&gpu_task, __ATOMIC_RELAXED))
        {
            idle_change(true);
            pthread_cond_wait(&cond->cond, &lock->mutex);
            idle_change(false);
            return;
        }
#endif
        pthread_cond_wait(&cond->cond, &lock->mutex);
        return;
    }
    start = esp_timer_get_time();
    pthread_cond_wait(&cond->cond, &lock->mutex);
    record_wait(__builtin_return_address(0), true, start);
}

void scond_signal(struct scond *cond)
{
    pthread_cond_signal(&cond->cond);
}

#endif
