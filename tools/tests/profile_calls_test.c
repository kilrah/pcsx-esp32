/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_profile_calls.c with mock functions. Case 0: pass-through outside a
   range, counts by call site, the last range only, a cleared table, calls
   across a range end or start, a call that returns on the other core, and a
   full table. Case 1: a call waits for a locked table, and two cores record
   while ranges begin and end. */

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pcsx_profile_calls.c"

_Thread_local unsigned mock_core;
_Thread_local uint32_t mock_cycles, mock_step = 10;
static char logs[2 * ENTRIES + 8][160];
static unsigned log_count, real_calls;
/* vTaskDelay: 1 ends the range, 2 begins range 21 */
static int delay_action;

void mock_log(const char *format, ...)
{
    va_list args;

    assert(log_count < sizeof(logs) / sizeof(logs[0]));
    va_start(args, format);
    vsnprintf(logs[log_count++], sizeof(logs[0]), format, args);
    va_end(args);
}

void *__real_memset(void *d, int c, size_t n)
{
    __atomic_fetch_add(&real_calls, 1, __ATOMIC_RELAXED);
    return memset(d, c, n);
}

void *__real_memcpy(void *d, const void *s, size_t n)
{
    __atomic_fetch_add(&real_calls, 1, __ATOMIC_RELAXED);
    return memcpy(d, s, n);
}

esp_err_t __real_esp_cache_msync(void *addr, size_t size, int flags) { return 0; }
void __real_slock_lock(struct slock *lock) {}
void __real_slock_unlock(struct slock *lock) {}
/* Returns on CPU1 */
void __real_scond_signal(struct scond *cond) { mock_core = 1; }
void __real_scond_wait(struct scond *cond, struct slock *lock) {}
int __real_pthread_mutex_lock(pthread_mutex_t *m) { return 0; }
int __real_pthread_mutex_unlock(pthread_mutex_t *m) { return 0; }
int __real_pthread_mutex_trylock(pthread_mutex_t *m) { return 0; }
BaseType_t __real_xQueueSemaphoreTake(QueueHandle_t q, TickType_t t) { return 1; }

BaseType_t __real_xQueueGenericSend(QueueHandle_t q, const void *item, TickType_t t,
        BaseType_t pos)
{
    return 1;
}

uint64_t __real___udivdi3(uint64_t a, uint64_t b) { return a / b; }

void __real_vTaskDelay(TickType_t t)
{
    if (delay_action == 1)
        pcsx_profile_calls_end();
    else if (delay_action == 2)
        pcsx_profile_calls_begin(21);
}

/* Separate call sites */
static __attribute__((noinline)) void site_a(char *buf, size_t n)
{
    __wrap_memset(buf, 0, n);
}

static __attribute__((noinline)) void site_b(char *buf, size_t n)
{
    __wrap_memset(buf, 1, n);
}

static __attribute__((noinline)) void site_c(char *d, const char *s, size_t n)
{
    __wrap_memcpy(d, s, n);
}

static unsigned count_logs(const char *text)
{
    unsigned n = 0;

    for (unsigned i = 0; i < log_count; i++)
        n += strstr(logs[i], text) != NULL;
    return n;
}

static void log_range(const char *tag, unsigned range)
{
    log_count = 0;
    pcsx_profile_calls_log(tag, range);
}

static void sequential(void)
{
    char buf[64], copy[64];

    /* Outside a range: passed through, nothing kept */
    site_a(buf, 8);
    assert(real_calls == 1);
    log_range("r ", 0);
    assert(log_count == 0);

    pcsx_profile_calls_begin(3);
    site_a(buf, 16);
    site_a(buf, 32);
    site_b(buf, 4);
    site_c(copy, buf, 8);
    __wrap_xQueueGenericSend(NULL, NULL, 0, 0);
    mock_core = 1;
    assert(__wrap___udivdi3(100, 7) == 14);
    __wrap_vTaskDelay(1);
    pcsx_profile_calls_end();
    mock_core = 0;
    site_a(buf, 8);
    assert(real_calls == 6);

    /* Counts belong to range 3 only. Each call reads the cycle counter at
       its start and end, mock_step apart. */
    log_range("r ", 2);
    assert(log_count == 0);
    log_range("r ", 3);
    assert(count_logs("r CALLS cpu0 mhz=400 entries=4 lost=0 moved=0") == 1);
    assert(count_logs("r CALLS cpu1 mhz=400 entries=2 lost=0 moved=0") == 1);
    assert(count_logs(" memset ") == 2);
    assert(count_logs(" n=2 cyc=20 bytes=48") == 1);
    assert(count_logs(" n=1 cyc=10 bytes=4") == 1);
    assert(count_logs("r CALL cpu0 memcpy ") == 1 && count_logs(" n=1 cyc=10 bytes=8") == 1);
    assert(count_logs("r CALL cpu0 xQueueGenericSend ") == 1);
    assert(count_logs("r CALL cpu1 __udivdi3 ") == 1);
    assert(count_logs("r CALL cpu1 vTaskDelay ") == 1);
    assert(log_count == 2 + 4 + 2);

    /* A new range starts from zero at the same entry. */
    pcsx_profile_calls_begin(10);
    mock_step = 100;
    site_a(buf, 64);
    pcsx_profile_calls_begin(11);
    mock_step = 7;
    site_a(buf, 2);
    mock_step = 10;
    log_range("t ", 11);
    assert(count_logs(" memset ") == 1 && count_logs(" n=1 cyc=7 bytes=2") == 1);

    /* A call that ends after the range ends or the next one begins */
    pcsx_profile_calls_begin(20);
    delay_action = 1;
    __wrap_vTaskDelay(1);
    log_range("u ", 20);
    assert(count_logs("u CALLS cpu0 mhz=400 entries=0 lost=0 moved=0") == 1);
    pcsx_profile_calls_begin(20);
    delay_action = 2;
    __wrap_vTaskDelay(1);
    delay_action = 0;
    log_range("u ", 21);
    assert(count_logs("u CALLS cpu0 mhz=400 entries=0 lost=0 moved=0") == 1);

    /* A call that returns on the other core is only counted as moved. */
    pcsx_profile_calls_begin(30);
    __wrap_scond_signal(NULL);
    mock_core = 0;
    log_range("v ", 30);
    assert(count_logs("v CALLS cpu1 mhz=400 entries=0 lost=0 moved=1") == 1);
    assert(log_count == 2);

    /* A full table counts lost calls. */
    pcsx_profile_calls_begin(4);
    struct call c = {.epoch = __atomic_load_n(&epoch, __ATOMIC_RELAXED)};
    for (uintptr_t k = 1; k <= 2 * ENTRIES; k++)
    {
        call_begin(&c);
        call_end(&c, CALL_memset, (const void *)(k * 64), 0);
    }
    log_range("s ", 4);
    unsigned entries, lost_calls;
    assert(sscanf(logs[0], "s CALLS cpu0 mhz=400 entries=%u lost=%u", &entries,
            &lost_calls) == 2);
    assert(entries == ENTRIES && entries + lost_calls == 2 * ENTRIES);
}

static void *record_on_cpu1(void *arg)
{
    char buf[16];

    mock_core = 1;
    site_a(buf, 16);
    return NULL;
}

/* A call on CPU1 waits while its table is locked. */
static void locked_table(void)
{
    pthread_t thread;
    uint32_t irq;

    pcsx_profile_calls_begin(40);
    irq = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);
    acquire(1);
    assert(pthread_create(&thread, NULL, record_on_cpu1, NULL) == 0);
    usleep(50000);
    for (unsigned i = 0; i < ENTRIES; i++)
        assert(!table[1][i].count);
    release(1, irq);
    pthread_join(thread, NULL);
    log_range("x ", 40);
    assert(count_logs("x CALLS cpu1 mhz=400 entries=1 lost=0 moved=0") == 1);
}

static int running = 1;
/* The epoch each writer read at the start of its last finished loop */
static uint32_t done_epoch[CORES];

static void *writer(void *arg)
{
    char buf[16], copy[16];
    uintptr_t core = (uintptr_t)arg;

    mock_core = core;
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE))
    {
        uint32_t e = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);

        site_a(buf, 16);
        site_c(copy, buf, 8);
        __atomic_store_n(&done_epoch[core], e, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* Waits until every writer finished a loop that began in this range's epoch,
   so each range holds calls also when the threads run late. A count of loops
   can include a loop that read the epoch from before the range. */
static void wait_for_writers(void)
{
    uint32_t e = __atomic_load_n(&epoch, __ATOMIC_RELAXED);

    for (unsigned core = 0; core < CORES; core++)
        while (__atomic_load_n(&done_epoch[core], __ATOMIC_ACQUIRE) != e)
            sched_yield();
}

/* Every entry stays consistent: 10 cycles and the site's bytes per call;
   every range has calls from both cores. */
static void concurrent(void)
{
    pthread_t threads[CORES];

    locked_table();
    for (uintptr_t core = 0; core < CORES; core++)
        assert(pthread_create(&threads[core], NULL, writer, (void *)core) == 0);
    for (unsigned range = 0; range < 200; range++)
    {
        unsigned seen = 0;

        pcsx_profile_calls_begin(range);
        wait_for_writers();
        log_range("w ", range);
        for (unsigned i = 0; i < log_count; i++)
        {
            char name[32];
            unsigned core, n, ra;
            unsigned long long cycles, bytes;

            if (sscanf(logs[i], "w CALL cpu%u %31s %x n=%u cyc=%llu bytes=%llu", &core, name,
                    &ra, &n, &cycles, &bytes) != 6)
                continue;
            assert(core < CORES && n > 0 && cycles == 10ull * n);
            assert(bytes == (strcmp(name, "memset") ? 8ull : 16ull) * n);
            seen |= 1u << core;
        }
        assert(seen == (1u << CORES) - 1);
    }
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    for (unsigned core = 0; core < CORES; core++)
        pthread_join(threads[core], NULL);
}

int main(int argc, char **argv)
{
    if (atoi(argv[1]) == 0)
        sequential();
    else
        concurrent();
    printf("PASS profile calls case %s\n", argv[1]);
    return 0;
}
