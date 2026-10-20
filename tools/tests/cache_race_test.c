/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_nano_cache.c under ThreadSanitizer: the GPU thread adds and removes
   VRAM while other tasks check coverage, drop buffers and pause autoload.
   The lock is a mutex and the registers are atomic. MODE 0 checks
   coverage, 1 drops a buffer, 2 nests pauses. */

#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#include "p4_nano_cache.c"

uint32_t mock_regs[16];
static int ready, stop;

/* DONE on every 16th read of each thread: a pause waits a little, with the
   lock free */
uint32_t mock_reg_read(uint32_t reg)
{
    static _Thread_local unsigned reads;
    uint32_t value = __atomic_load_n(&mock_regs[reg], __ATOMIC_RELAXED);

    if (reg != CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG)
        return value;
    return ++reads % 16 ? value & ~CACHE_L1_DCACHE_AUTOLOAD_DONE :
            value | CACHE_L1_DCACHE_AUTOLOAD_DONE;
}

int esp_cache_msync(void *addr, size_t size, int flags)
{
    return 0;
}

static void *task(void *arg)
{
    void *ram = (void *)0x48200000, *other = (void *)0x48700000;

    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE))
    {
        if (MODE == 0)
            assert(!p4_nano_cache_covers(other, 64));
        else if (MODE == 1)
            assert(p4_nano_cache_settle(ram, 64) == 0);
        else
        {
            assert(p4_nano_cache_pause());
            assert(p4_nano_cache_pause());
            p4_nano_cache_resume();
            p4_nano_cache_resume();
        }
    }
    return NULL;
}

int main(void)
{
    pthread_t thread;

    pcsx_board_prefetch((void *)0x48200000, 2 << 20, (void *)0x48500000, 1 << 20);
    assert(!pthread_create(&thread, NULL, task, NULL));
    while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        ;
    for (int i = 0; i < 20000; i++)
        assert(pcsx_board_prefetch_vram(i & 1));
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(thread, NULL));
    printf("PASS cache with VRAM changes, mode %d\n", MODE);
    return 0;
}
