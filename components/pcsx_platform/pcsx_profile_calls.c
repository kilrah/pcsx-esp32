/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Calls of wrapped functions (ld --wrap, see CMakeLists.txt) by core and
   return address in a PC sample range: count, elapsed cycles and bytes.
   Only the last range begun keeps its counts. */

#include "sdkconfig.h"

#if CONFIG_PCSX_PROFILE_CALLS

#include <inttypes.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "riscv/csr.h"
#include "pcsx_profile_calls.h"

#define TAG "pcsx_profile"
#define CORES 2
#define ENTRY_BITS 7
#define ENTRIES (1u << ENTRY_BITS)
#define PROBES 32
#define NO_RANGE (~0u)

struct slock;
struct scond;

/* Wrapped functions: WRAP(return type, name, bytes or 0, parameters,
   arguments) or WRAP_VOID(name, parameters, arguments). A new one also needs
   its name in the wrap list of CMakeLists.txt. */
#define WRAPPED(WRAP, WRAP_VOID) \
    WRAP(void *, memset, n, (void *d, int c, size_t n), (d, c, n)) \
    WRAP(void *, memcpy, n, (void *d, const void *s, size_t n), (d, s, n)) \
    WRAP(esp_err_t, esp_cache_msync, size, (void *addr, size_t size, int flags), \
            (addr, size, flags)) \
    WRAP_VOID(slock_lock, (struct slock *lock), (lock)) \
    WRAP_VOID(slock_unlock, (struct slock *lock), (lock)) \
    WRAP_VOID(scond_signal, (struct scond *cond), (cond)) \
    WRAP_VOID(scond_wait, (struct scond *cond, struct slock *lock), (cond, lock)) \
    WRAP(int, pthread_mutex_lock, 0, (pthread_mutex_t *m), (m)) \
    WRAP(int, pthread_mutex_unlock, 0, (pthread_mutex_t *m), (m)) \
    WRAP(int, pthread_mutex_trylock, 0, (pthread_mutex_t *m), (m)) \
    WRAP(BaseType_t, xQueueSemaphoreTake, 0, (QueueHandle_t q, TickType_t t), (q, t)) \
    WRAP(BaseType_t, xQueueGenericSend, 0, \
            (QueueHandle_t q, const void *item, TickType_t t, BaseType_t pos), \
            (q, item, t, pos)) \
    WRAP(uint64_t, __udivdi3, 0, (uint64_t a, uint64_t b), (a, b)) \
    WRAP_VOID(vTaskDelay, (TickType_t t), (t))

#define ID(ret, name, ...) CALL_##name,
#define ID_VOID(name, ...) CALL_##name,
enum { WRAPPED(ID, ID_VOID) CALLS };

#define NAME(ret, name, ...) #name,
#define NAME_VOID(name, ...) #name,
static const char *const names[CALLS] = { WRAPPED(NAME, NAME_VOID) };

struct entry
{
    uint32_t caller;
    uint32_t func;
    uint32_t count;
    uint64_t cycles, bytes;
};

/* One table per core, written by that core with its lock held. In internal
   RAM, as wrappers also run with the cache disabled. */
static struct entry table[CORES][ENTRIES];
static uint32_t lost[CORES], moved[CORES];
static uint32_t locks[CORES];
/* Odd while counting. A call counts only if it begins and ends in the same
   epoch on the same core. In .data, as wrapped calls run before .bss is
   cleared. */
static DRAM_ATTR uint32_t epoch;
static unsigned table_range = NO_RANGE;

/* With interrupts masked on this core, so the holder is not preempted. */
static IRAM_ATTR void acquire(unsigned core)
{
    while (__atomic_exchange_n(&locks[core], 1, __ATOMIC_ACQUIRE))
        ;
}

static IRAM_ATTR void release(unsigned core, uint32_t irq)
{
    __atomic_store_n(&locks[core], 0, __ATOMIC_RELEASE);
    RV_SET_CSR(mstatus, irq & MSTATUS_MIE);
}

struct call
{
    uint32_t epoch, start;
    unsigned core;
};

static IRAM_ATTR void call_begin(struct call *c)
{
    uint32_t irq = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);

    c->core = esp_cpu_get_core_id();
    c->start = esp_cpu_get_cycle_count();
    RV_SET_CSR(mstatus, irq & MSTATUS_MIE);
}

/* Cycles include waits and nested calls, and wrap after 2^32 (about 10.7 s
   at 400 MHz). */
static IRAM_ATTR void call_end(const struct call *c, unsigned func, const void *caller,
        uint32_t bytes)
{
    uint32_t irq = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);
    unsigned core = esp_cpu_get_core_id();
    uint32_t cycles = esp_cpu_get_cycle_count() - c->start;
    uint32_t key = (uintptr_t)caller;

    acquire(core);
    if (__atomic_load_n(&epoch, __ATOMIC_ACQUIRE) != c->epoch)
        goto out;
    if (core != c->core)
    {
        moved[core]++;
        goto out;
    }
    unsigned i = (key * 2654435761u ^ func * 40503u) >> (32 - ENTRY_BITS);
    for (unsigned n = 0; n < PROBES; n++, i = (i + 1) & (ENTRIES - 1))
    {
        struct entry *e = &table[core][i];

        if (e->count && (e->caller != key || e->func != func))
            continue;
        if (!e->count)
        {
            e->caller = key;
            e->func = func;
        }
        e->count++;
        e->cycles += cycles;
        e->bytes += bytes;
        goto out;
    }
    lost[core]++;
out:
    release(core, irq);
}

/* The real function runs without the lock, as it may block. The local is
   named call, as wrapped parameters use short names. */
#define WRAP(ret, name, bytes, params, args) \
    ret __real_##name params; \
    IRAM_ATTR ret __wrap_##name params \
    { \
        struct call call = {.epoch = __atomic_load_n(&epoch, __ATOMIC_RELAXED)}; \
        if (!(call.epoch & 1)) \
            return __real_##name args; \
        call_begin(&call); \
        ret r = __real_##name args; \
        call_end(&call, CALL_##name, __builtin_return_address(0), bytes); \
        return r; \
    }

#define WRAP_VOID(name, params, args) \
    void __real_##name params; \
    IRAM_ATTR void __wrap_##name params \
    { \
        struct call call = {.epoch = __atomic_load_n(&epoch, __ATOMIC_RELAXED)}; \
        if (!(call.epoch & 1)) \
        { \
            __real_##name args; \
            return; \
        } \
        call_begin(&call); \
        __real_##name args; \
        call_end(&call, CALL_##name, __builtin_return_address(0), 0); \
    }

WRAPPED(WRAP, WRAP_VOID)

/* Ends the epoch, then waits for calls being recorded on either core. */
static void stop(void)
{
    uint32_t e = __atomic_load_n(&epoch, __ATOMIC_RELAXED);

    if (e & 1)
        __atomic_store_n(&epoch, e + 1, __ATOMIC_SEQ_CST);
    for (unsigned core = 0; core < CORES; core++)
    {
        uint32_t irq = RV_CLEAR_CSR(mstatus, MSTATUS_MIE);

        acquire(core);
        release(core, irq);
    }
}

void pcsx_profile_calls_begin(unsigned range)
{
    stop();
    memset(table, 0, sizeof(table));
    memset(lost, 0, sizeof(lost));
    memset(moved, 0, sizeof(moved));
    table_range = range;
    __atomic_store_n(&epoch, __atomic_load_n(&epoch, __ATOMIC_RELAXED) + 1, __ATOMIC_SEQ_CST);
}

void pcsx_profile_calls_end(void)
{
    stop();
}

void pcsx_profile_calls_log(const char *tag, unsigned range)
{
    if (range != table_range)
        return;
    stop();
    for (unsigned core = 0; core < CORES; core++)
    {
        unsigned used = 0;

        for (unsigned i = 0; i < ENTRIES; i++)
            used += table[core][i].count != 0;
        ESP_LOGI(TAG, "%sCALLS cpu%u mhz=%u entries=%u lost=%"PRIu32" moved=%"PRIu32, tag,
                core, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, used, lost[core], moved[core]);
        for (unsigned i = 0; i < ENTRIES; i++)
        {
            const struct entry *e = &table[core][i];

            if (e->count)
                ESP_LOGI(TAG, "%sCALL cpu%u %s %08"PRIx32" n=%"PRIu32" cyc=%"PRIu64
                        " bytes=%"PRIu64, tag, core, names[e->func], e->caller, e->count,
                        e->cycles, e->bytes);
        }
    }
}

#endif
