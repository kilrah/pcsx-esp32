/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* mdec_run() with FreeRTOS mocks on pthreads: where and how often the
   function runs, the wait, the fallbacks and the checksum. */

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdec_run.h"

extern bool mock_create_fails, mock_worker_started;
extern int mock_core, mock_semaphore_fails, mock_semaphores, mock_live, mock_caller_core;
extern unsigned mock_prio;

static pthread_t ran_on;
static int runs, nested;
static bool done;

static void job(void *arg)
{
    ran_on = pthread_self();
    usleep(2000);
    __atomic_add_fetch(&runs, 1, __ATOMIC_RELAXED);
    *(bool *)arg = true;
}

static __attribute__((unused)) void inner(void *arg)
{
    assert(pthread_equal(pthread_self(), ran_on));
    nested++;
}

static __attribute__((unused)) void no_fork(void *arg)
{
    *(bool *)arg = !mdec_run_can_fork();
}

static __attribute__((unused)) void outer(void *arg)
{
    ran_on = pthread_self();
    mdec_run(inner, NULL);
    runs++;
}

int main(void)
{
    uint32_t worker, direct;
    uint64_t wait;

    /* Before init, and without a worker: direct calls, no fork. */
    done = false;
    mdec_run(job, &done);
    assert(done && runs == 1 && pthread_equal(ran_on, pthread_self()));
    assert(!mdec_run_can_fork());
#if MOCK_CORE >= 0
    /* Failures at each semaphore and at the task leave nothing behind and
       keep decoding on the caller; a later init tries again. */
    for (int n = 1; n <= 3; n++)
    {
        mock_semaphores = 0;
        mock_semaphore_fails = n;
        mdec_run_init();
        assert(mock_core < 0 && !mock_live);
    }
    mock_semaphore_fails = 0;
    mock_create_fails = true;
    mdec_run_init();
    assert(mock_core < 0 && !mock_live);
    done = false;
    mdec_run(job, &done);
    assert(done && runs == 2 && pthread_equal(ran_on, pthread_self()));
    mock_create_fails = false;
#else
    runs++;
#endif
#if MOCK_SPLIT
    /* The caller on the other core */
    mock_caller_core = !MOCK_CORE;
#endif
    mdec_run_init();
    mdec_run_init();
    assert(mdec_run_can_fork() == MOCK_SPLIT);
#if MOCK_SPLIT
    /* Split: mdec_run() runs on the caller; fork and join use the worker. */
    assert(mock_core == MOCK_CORE && mock_prio == 5 && mock_live == 3);
    for (int i = 0; i < 100; i++)
    {
        done = false;
        mdec_run(job, &done);
        assert(done && runs == 3 + i && pthread_equal(ran_on, pthread_self()));
    }
    for (int i = 0; i < 200; i++)
    {
        done = false;
        assert(mdec_run_can_fork());
        mdec_run_fork(job, &done);
        mdec_run_join();
        assert(done && runs == 103 + i && !pthread_equal(ran_on, pthread_self()));
    }
    /* Not from the worker, nor on the worker's core */
    done = false;
    mdec_run_fork(no_fork, &done);
    mdec_run_join();
    assert(done);
    mock_caller_core = MOCK_CORE;
    assert(!mdec_run_can_fork());
    mock_caller_core = !MOCK_CORE;
    mdec_run_stats(&worker, &direct, &wait);
    assert(worker == 201 && direct == 102 && mdec_run_stack_free() == 1234);
#elif MOCK_CORE >= 0
    /* One worker for the application; init again does nothing. */
    assert(mock_core == MOCK_CORE && mock_prio == 5 && mock_live == 3);
    /* On the worker; the call returns after the function has ended. */
    for (int i = 0; i < 200; i++)
    {
        done = false;
        mdec_run(job, &done);
        assert(done && runs == 3 + i && !pthread_equal(ran_on, pthread_self()));
    }
    /* A call from the worker runs there directly. */
    mdec_run(outer, NULL);
    assert(nested == 1 && runs == 203);
    mdec_run_stats(&worker, &direct, &wait);
    assert(worker == 201 && direct == 3 && mdec_run_stack_free() == 1234);
#else
    assert(mock_core < 0 && !mock_live);
    done = false;
    mdec_run(job, &done);
    assert(done && pthread_equal(ran_on, pthread_self()));
    mdec_run_stats(&worker, &direct, &wait);
    assert(worker == 0 && direct == 2 && !mdec_run_stack_free());
#endif

    /* FNV-1a of "a" after the empty sum; a reset clears all. */
    uint64_t bytes;

    assert(mdec_run_sum(&bytes) == 2166136261u && !bytes);
    mdec_run_checksum("a", 1);
    assert(mdec_run_sum(&bytes) == 0xe40c292cu && bytes == 1);
    mdec_run_reset();
    mdec_run_stats(&worker, &direct, &wait);
    assert(!worker && !direct && !wait);
    assert(mdec_run_sum(&bytes) == 2166136261u && !bytes);
    puts("mdec_run_test passed");
    return 0;
}
