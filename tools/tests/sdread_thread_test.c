/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* boards/p4_nano/p4_nano_sdread.c with the read-ahead task on a real thread:
   foreground reads, writes and failed block reads run while the task reads
   ahead. Reads must return the card's data; card I/O holds card_lock only;
   card_lock is never taken while state_lock is held. Built with ASan/UBSan
   and with TSan. */

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_nano_sdread.c"

#define CARD_SECTORS 8192
#define OPERATIONS 20000

static uint8_t disk[CARD_SECTORS * SECTOR_BYTES];
static uint8_t model[sizeof(disk)];
static sdmmc_card_t test_card = {.csd = {.capacity = CARD_SECTORS, .sector_size = SECTOR_BYTES}};
static const ff_diskio_impl_t *registered;
static unsigned mutexes;
/* Mutex 0 is card_lock, 1 is state_lock: the bits each thread holds */
static _Thread_local unsigned held;
static _Thread_local bool in_task;
static pthread_t thread;
static void (*task_fn)(void *);
static pthread_mutex_t notify_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t notify = PTHREAD_COND_INITIALIZER;
static unsigned notices;
static bool stopping;
static atomic_bool fail_block;
static atomic_uint task_reads;
static uint32_t seed = 1;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

struct mutex
{
    pthread_mutex_t mutex;
    unsigned id;
};

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    struct mutex *m = calloc(1, sizeof(*m));

    assert(m && mutexes < 2);
    m->id = mutexes++;
    pthread_mutex_init(&m->mutex, NULL);
    return m;
}

void vSemaphoreDelete(SemaphoreHandle_t mutex)
{
    struct mutex *m = mutex;

    pthread_mutex_destroy(&m->mutex);
    free(m);
}

int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned ticks)
{
    struct mutex *m = mutex;

    (void)ticks;
    assert(!(held & 1u << m->id) && (m->id || !held));
    pthread_mutex_lock(&m->mutex);
    held |= 1u << m->id;
    return 1;
}

int xSemaphoreGive(SemaphoreHandle_t mutex)
{
    struct mutex *m = mutex;

    assert(held & 1u << m->id);
    held &= ~(1u << m->id);
    pthread_mutex_unlock(&m->mutex);
    return 1;
}

static void *task_main(void *arg)
{
    in_task = true;
    task_fn(arg);
    return NULL;
}

int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name, unsigned stack,
        void *arg, unsigned priority, TaskHandle_t *task, int core, unsigned caps)
{
    (void)name;
    assert(stack >= 2048 && priority == 2 && core == 0 && caps == MALLOC_CAP_SPIRAM);
    task_fn = fn;
    *task = (TaskHandle_t)&thread;
    return pthread_create(&thread, NULL, task_main, arg) == 0;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    assert(task == (TaskHandle_t)&thread);
    pthread_mutex_lock(&notify_lock);
    notices++;
    pthread_cond_signal(&notify);
    pthread_mutex_unlock(&notify_lock);
}

/* Returns with the task's notices; ends the thread once main stops it. */
uint32_t ulTaskNotifyTake(int clear, unsigned ticks)
{
    unsigned count;
    bool stop;

    (void)ticks;
    assert(clear && in_task && !held);
    pthread_mutex_lock(&notify_lock);
    while (!notices && !stopping)
        pthread_cond_wait(&notify, &notify_lock);
    count = notices;
    notices = 0;
    stop = stopping;
    pthread_mutex_unlock(&notify_lock);
    if (stop)
        pthread_exit(NULL);
    return count;
}

void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    void *p;

    (void)caps;
    return posix_memalign(&p, alignment, size) == 0 ? p : NULL;
}

void heap_caps_free(void *p)
{
    free(p);
}

BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t *sd_card)
{
    return sd_card == &test_card ? 0 : 0xff;
}

void ff_diskio_register(BYTE pdrv, const ff_diskio_impl_t *impl)
{
    assert(pdrv == 0);
    registered = impl;
}

esp_err_t sdmmc_get_status(sdmmc_card_t *sd_card)
{
    assert(sd_card == &test_card);
    return ESP_OK;
}

/* Card I/O yields to give the other thread a chance to run. */
esp_err_t sdmmc_read_sectors(sdmmc_card_t *sd_card, void *dst, size_t start, size_t count)
{
    assert(sd_card == &test_card && held == 1);
    if (start + count > CARD_SECTORS)
        return ESP_ERR_INVALID_SIZE;
    if (in_task)
        atomic_fetch_add(&task_reads, 1);
    if (count == BLOCK_SECTORS && atomic_exchange(&fail_block, false))
        return ESP_FAIL;
    sched_yield();
    memcpy(dst, disk + start * SECTOR_BYTES, count * SECTOR_BYTES);
    sched_yield();
    return ESP_OK;
}

esp_err_t sdmmc_write_sectors(sdmmc_card_t *sd_card, const void *src, size_t start, size_t count)
{
    assert(sd_card == &test_card && held == 1 && start + count <= CARD_SECTORS);
    sched_yield();
    memcpy(disk + start * SECTOR_BYTES, src, count * SECTOR_BYTES);
    sched_yield();
    return ESP_OK;
}

int main(void)
{
    static uint8_t out[32 * SECTOR_BYTES];
    uint32_t sector = 3;

    for (size_t i = 0; i < sizeof(disk); i++)
        disk[i] = model[i] = (uint8_t)next();
    assert(p4_nano_sdread_init(&test_card) == ESP_OK && ahead_task);
    /* Mostly streams, a jump every 11th, a write every 13th, a failed block
       read every 71st */
    for (unsigned i = 0; i < OPERATIONS; i++)
    {
        unsigned count = next() % 31 + 1;

        if (i % 11 == 0)
            sector = next() % (CARD_SECTORS - 32);
        if (sector + count > CARD_SECTORS)
            sector = 3;
        if (i % 13 == 0)
        {
            memset(out, (int)(i & 0xff), count * SECTOR_BYTES);
            assert(registered->write(0, out, sector, count) == RES_OK);
            memcpy(model + sector * SECTOR_BYTES, out, count * SECTOR_BYTES);
        }
        if (i % 71 == 0)
            atomic_store(&fail_block, true);
        memset(out, 0, sizeof(out));
        assert(registered->read(0, out, sector, count) == RES_OK);
        assert(!memcmp(out, model + sector * SECTOR_BYTES, count * SECTOR_BYTES));
        sector += count;
    }
    pthread_mutex_lock(&notify_lock);
    stopping = true;
    pthread_cond_signal(&notify);
    pthread_mutex_unlock(&notify_lock);
    pthread_join(thread, NULL);
    assert(atomic_load(&task_reads) > 0);
    printf("%u operations, %u read-ahead card reads: PASS\n", OPERATIONS,
            atomic_load(&task_reads));
    for (int i = 0; i < BLOCKS; i++)
        heap_caps_free(blocks[i].data);
    vSemaphoreDelete(state_lock);
    vSemaphoreDelete(card_lock);
    return 0;
}
