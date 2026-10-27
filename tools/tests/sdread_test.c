/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_sdread.c on a card in memory: reads must return
   the card's data after any mix of reads and writes, failed card reads and
   reads at the card's end; read streams must use whole-block card reads.
   A timed-out foreground card access runs the recovery once and is tried
   again; after a failed recovery no access reaches the card.
   The read-ahead task runs never, after each call or at random points
   between calls; with "notask" it is not created. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4_sdread.c"

#define CARD_SECTORS 4099

static uint8_t disk[CARD_SECTORS * SECTOR_BYTES];
static uint8_t model[sizeof(disk)];
static uint8_t out[128 * SECTOR_BYTES];
static sdmmc_card_t test_card = {.csd = {.capacity = CARD_SECTORS, .sector_size = SECTOR_BYTES}};
static const ff_diskio_impl_t *disk_impl;
static unsigned card_reads, card_sectors, task_reads, fail_reads, pending, serve, in_task;
static int held[2], mutexes, no_task, fail_mutex;
static unsigned fail_alloc, allocs;
/* Failed card accesses return fail_code; the recovery returns recover_result */
static unsigned fail_writes, recovers, card_single, card_multi;
static esp_err_t fail_code = ESP_FAIL, recover_result = ESP_OK;
/* Runs inside a read-ahead card read, as another task would */
static void (*during_ahead)(void);
static int in_hook;
static uint32_t seed = 1;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

/* Mutex 0 is card_lock, 1 is state_lock; card_lock comes first. */
/* fail_mutex = N: the Nth creation from now fails */
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    assert(mutexes < 2);
    if (fail_mutex && fail_mutex-- == 1)
        return NULL;
    return &held[mutexes++];
}

void vSemaphoreDelete(SemaphoreHandle_t mutex)
{
    int *m = mutex;

    assert(mutexes && m == &held[mutexes - 1] && !*m);
    mutexes--;
}

int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned ticks)
{
    int *m = mutex;

    (void)ticks;
    assert(!*m && (m != &held[0] || !held[1]));
    *m = 1;
    return 1;
}

int xSemaphoreGive(SemaphoreHandle_t mutex)
{
    int *m = mutex;

    assert(*m);
    *m = 0;
    return 1;
}

int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name, unsigned stack,
        void *arg, unsigned priority, TaskHandle_t *task, int core, unsigned caps)
{
    (void)fn;
    (void)name;
    (void)arg;
    assert(stack >= 2048 && priority == 2 && core == 0 && caps == MALLOC_CAP_SPIRAM);
    if (no_task)
        return 0;
    *task = (TaskHandle_t)&pending;
    return 1;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    assert(task == (TaskHandle_t)&pending && held[1]);
    pending++;
}

uint32_t ulTaskNotifyTake(int clear, unsigned ticks)
{
    (void)clear;
    (void)ticks;
    abort();
}

/* The read-ahead task's turn between calls */
static void maybe_serve(void)
{
    if (in_hook)
        return;
    if (pending && (serve == 1 || (serve == 2 && next() % 2)))
    {
        pending = 0;
        in_task = 1;
        read_ahead();
        in_task = 0;
    }
    assert(!held[0] && !held[1]);
}

/* fail_alloc = N: the Nth allocation from now fails */
void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    (void)caps;
    if (fail_alloc && !--fail_alloc)
        return NULL;
    allocs++;
    return aligned_alloc(alignment, size);
}

void heap_caps_free(void *p)
{
    if (p)
        allocs--;
    free(p);
}

BYTE ff_diskio_get_pdrv_card(const sdmmc_card_t *sd_card)
{
    return sd_card == &test_card ? 0 : 0xff;
}

static const ff_diskio_impl_t *registered;

void ff_diskio_register(BYTE pdrv, const ff_diskio_impl_t *impl)
{
    assert(pdrv == 0);
    disk_impl = registered = impl;
}

esp_err_t sdmmc_get_status(sdmmc_card_t *sd_card)
{
    return sd_card == &test_card ? ESP_OK : ESP_FAIL;
}

esp_err_t sdmmc_read_sectors(sdmmc_card_t *sd_card, void *dst, size_t start, size_t count)
{
    assert(sd_card == &test_card && held[0] && !held[1] && count);
    if (start + count > CARD_SECTORS)
        return ESP_ERR_INVALID_SIZE;
    if (fail_reads)
    {
        fail_reads--;
        return fail_code;
    }
    if (in_task)
    {
        task_reads++;
        if (during_ahead)
        {
            void (*hook)(void) = during_ahead;
            during_ahead = NULL;
            /* Another task while card_lock is held and state_lock is free */
            in_task = 0;
            in_hook = 1;
            hook();
            in_hook = 0;
            in_task = 1;
        }
        memcpy(dst, disk + start * SECTOR_BYTES, count * SECTOR_BYTES);
        return ESP_OK;
    }
    card_reads++;
    card_sectors += count;
    memcpy(dst, disk + start * SECTOR_BYTES, count * SECTOR_BYTES);
    return ESP_OK;
}

esp_err_t sdmmc_write_sectors(sdmmc_card_t *sd_card, const void *src, size_t start, size_t count)
{
    assert(sd_card == &test_card && held[0] && !held[1] && count
            && start + count <= CARD_SECTORS);
    if (fail_writes)
    {
        /* A timed-out write may have written its first sectors */
        fail_writes--;
        memcpy(disk + start * SECTOR_BYTES, src, count / 2 * SECTOR_BYTES);
        return fail_code;
    }
    memcpy(disk + start * SECTOR_BYTES, src, count * SECTOR_BYTES);
    if (count == 1)
        card_single++;
    else
        card_multi++;
    return ESP_OK;
}

/* The board's recovery: with card_lock, without state_lock */
static esp_err_t test_recover(sdmmc_card_t *sd_card)
{
    assert(sd_card == &test_card && held[0] && !held[1]);
    recovers++;
    return recover_result;
}

static void read_ok(uint32_t sector, unsigned count)
{
    assert(disk_impl->read(0, out, sector, count) == RES_OK);
    assert(!memcmp(out, model + sector * SECTOR_BYTES, count * SECTOR_BYTES));
    maybe_serve();
}

static void write_random(uint32_t sector, unsigned count)
{
    for (unsigned i = 0; i < count * SECTOR_BYTES; i++)
        out[i] = (uint8_t)next();
    memcpy(model + sector * SECTOR_BYTES, out, count * SECTOR_BYTES);
    assert(disk_impl->write(0, out, sector, count) == RES_OK);
    maybe_serve();
}

/* FatFs reads of a 16 KiB stdio fill from a file in 4 KiB clusters */
static void fill(uint32_t *sector)
{
    for (unsigned left = 32; left; )
    {
        unsigned n = 8 - *sector % 8;
        if (n > left)
            n = left;
        read_ok(*sector, n);
        *sector += n;
        left -= n;
    }
}

/* A cached read while block 21 is read ahead; it must not need the card */
static void hit_block_20(void)
{
    unsigned reads = card_reads;

    read_ok(64 * 20 + 40, 8);
    assert(card_reads == reads);
}

int main(int argc, char **argv)
{
    no_task = argc > 1 && !strcmp(argv[1], "notask");
    for (unsigned i = 0; i < sizeof(disk); i++)
        disk[i] = (uint8_t)next();
    memcpy(model, disk, sizeof(disk));
    /* A failed allocation keeps nothing and registers nothing */
    for (int n = 1; n <= 2; n++)
    {
        fail_mutex = n;
        assert(p4_sdread_init(&test_card, test_recover) == ESP_ERR_NO_MEM);
        assert(!disk_impl && !allocs && !mutexes && !card_lock && !state_lock && !fail_mutex);
    }
    for (unsigned n = 1; n <= BLOCKS; n++)
    {
        fail_alloc = n;
        assert(p4_sdread_init(&test_card, test_recover) == ESP_ERR_NO_MEM);
        assert(!disk_impl && !allocs && !mutexes && !card_lock && !fail_alloc);
    }
    sdmmc_card_t other = test_card;
    assert(p4_sdread_init(&other, test_recover) == ESP_ERR_NOT_SUPPORTED && !disk_impl && !mutexes);
    assert(p4_sdread_init(&test_card, test_recover) == ESP_OK && disk_impl);
    assert(allocs == BLOCKS && mutexes == 2 && (no_task || ahead_task));
    disk_impl = NULL;
    assert(p4_sdread_init(&test_card, test_recover) == ESP_ERR_INVALID_STATE && !disk_impl);
    disk_impl = registered;
    assert(disk_impl->init(0) == 0 && disk_impl->status(0) == 0);
    DWORD sectors;
    WORD size;
    assert(disk_impl->ioctl(0, GET_SECTOR_COUNT, &sectors) == RES_OK && sectors == CARD_SECTORS);
    assert(disk_impl->ioctl(0, GET_SECTOR_SIZE, &size) == RES_OK && size == SECTOR_BYTES);
    assert(disk_impl->ioctl(0, CTRL_SYNC, NULL) == RES_OK);

    /* Reads outside a stream and large reads go to the card as they are */
    card_reads = card_sectors = 0;
    read_ok(100, 3);
    read_ok(700, 8);
    read_ok(104, 2);
    read_ok(200, BLOCK_SECTORS);
    read_ok(200 + BLOCK_SECTORS, 100);
    assert(card_reads == 5 && card_sectors == 3 + 8 + 2 + BLOCK_SECTORS + 100);

    /* A stream of fills: the first read goes direct, then one card read per
       block from the block of sector 1008 */
    uint32_t sector = 1003;
    card_reads = card_sectors = 0;
    for (int i = 0; i < 40; i++)
        fill(&sector);
    printf("stream: %u sectors in %u card reads\n", sector - 1003, card_reads);
    assert(card_reads == 1 + (sector - 1) / BLOCK_SECTORS - 1008 / BLOCK_SECTORS + 1);

    /* Two streams read in turn, with a few one-sector FAT reads: each costs
       at most one more direct read of a stream */
    uint32_t a = 64 * 20 + 5, b = 64 * 40 + 3;
    unsigned fat = 0;
    card_reads = 0;
    for (int i = 0; i < 160; i++)
    {
        read_ok(a, 8 - a % 8);
        a += 8 - a % 8;
        read_ok(b, 8 - b % 8);
        b += 8 - b % 8;
        if (i % 50 == 49)
        {
            read_ok(32, 1);
            fat++;
        }
    }
    unsigned least = 2 + (a - 1) / BLOCK_SECTORS - 1288 / BLOCK_SECTORS + 1
            + (b - 1) / BLOCK_SECTORS - 2568 / BLOCK_SECTORS + 1 + fat;
    printf("two streams: %u card reads, at least %u\n", card_reads, least);
    assert(card_reads >= least && card_reads <= least + fat);

    /* A write inside a cached block and across two */
    sector = 64 * 50;
    fill(&sector);
    fill(&sector);
    write_random(64 * 50 + 40, 3);
    write_random(64 * 51 - 2, 4);
    read_ok(64 * 50 + 32, 40);

    /* Failed card reads: the block read, then the direct read */
    sector = 64 * 55 + 1;
    fill(&sector);
    fail_reads = 1;
    fill(&sector);
    fail_reads = 2;
    assert(disk_impl->read(0, out, sector, 8) == RES_ERROR);
    read_ok(sector, 8);
    read_ok(sector + 8, 8);
    assert(!recovers);

    /* Timed-out card accesses: one recovery, then the access again */
    serve = 0;
    fail_code = ESP_ERR_TIMEOUT;
    fail_reads = 1;
    read_ok(64 * 40 + 1, 70);
    assert(recovers == 1 && !fail_reads);
    sector = 64 * 42 + 1;
    fill(&sector);
    fail_reads = 1;
    fill(&sector);
    assert(recovers == 2 && !fail_reads);
    fail_writes = 1;
    write_random(64 * 44 + 5, 3);
    assert(recovers == 3 && !fail_writes);
    /* A timed-out multi-block write is written again one block at a time */
    fail_writes = 1;
    card_single = card_multi = 0;
    write_random(64 * 43 + 60, 40);
    assert(recovers == 4 && !fail_writes && card_single == 40 && !card_multi);
    /* and so are later writes, until a restart */
    write_random(64 * 47 + 3, 20);
    assert(card_single == 60 && !card_multi && recovers == 4);
    assert(!memcmp(disk + (64 * 43 + 60) * SECTOR_BYTES, model + (64 * 43 + 60) * SECTOR_BYTES,
            40 * SECTOR_BYTES));
    read_ok(64 * 44, 16);
    /* A second timeout after the recovery ends with the error */
    memcpy(out, model + 64 * 45 * SECTOR_BYTES, 2 * SECTOR_BYTES);
    fail_writes = 2;
    assert(disk_impl->write(0, out, 64 * 45, 2) == RES_ERROR && recovers == 5 && !fail_writes);
    fail_reads = 2;
    assert(disk_impl->read(0, out, 64 * 46, 70) == RES_ERROR && recovers == 6 && !fail_reads);
    read_ok(64 * 45, 70);
    /* A timed-out read-ahead drops its block without a recovery */
    if (!no_task)
    {
        read_ok(64 * 47 + 3, 8);
        read_ok(64 * 47 + 11, 8);
        assert(pending && ahead == 64 * 48);
        fail_reads = 1;
        serve = 1;
        maybe_serve();
        serve = 0;
        assert(!fail_reads && recovers == 6 && find_block(64 * 48) < 0);
    }
    fail_code = ESP_FAIL;

    /* The short last block of the card */
    sector = CARD_SECTORS - 60;
    read_ok(sector, 8);
    for (sector += 8; sector < CARD_SECTORS; sector += 4)
        read_ok(sector, CARD_SECTORS - sector < 4 ? CARD_SECTORS - sector : 4);

    /* Read-ahead after each call: reads load only the first block */
    serve = 1;
    pending = 0;
    sector = 64 * 30 + 3;
    card_reads = task_reads = 0;
    for (int i = 0; i < 12; i++)
        fill(&sector);
    unsigned blocks_read = (sector - 1) / BLOCK_SECTORS - 1928 / BLOCK_SECTORS + 1;
    printf("read-ahead: %u card reads, %u ahead\n", card_reads, task_reads);
    if (no_task)
        assert(card_reads == 1 + blocks_read && task_reads == 0);
    else
        assert(card_reads == 2 && task_reads == blocks_read);

    /* Block 12 asked for, then loaded by a read (block 13 is cached, so no
       newer request), before the task runs */
    serve = 0;
    read_ok(64 * 13 + 3, 8);
    read_ok(64 * 13 + 11, 8);
    read_ok(64 * 11 + 3, 8);
    for (sector = 64 * 11 + 11; sector < 64 * 12 + 16; sector += 8)
        read_ok(sector, 8);
    assert(no_task ? !pending : pending && ahead == 64 * 12 && find_block(64 * 12) >= 0);
    task_reads = 0;
    serve = 1;
    maybe_serve();
    assert(task_reads == 0);

    /* Block 17 asked for, then written before the task loads it */
    serve = 0;
    read_ok(64 * 16 + 3, 8);
    read_ok(64 * 16 + 11, 8);
    assert(no_task ? !pending : pending && ahead == 64 * 17 && find_block(64 * 17) < 0);
    write_random(64 * 17 + 9, 2);
    serve = 1;
    maybe_serve();
    assert(task_reads == !no_task);
    for (sector = 64 * 16 + 19; sector < 64 * 18; sector += 8)
        read_ok(sector, 8);

    /* A hit while a block is read ahead takes only state_lock */
    serve = 0;
    read_ok(64 * 20 + 3, 8);
    read_ok(64 * 20 + 11, 8);
    during_ahead = hit_block_20;
    task_reads = 0;
    serve = 1;
    maybe_serve();
    assert(no_task || (task_reads == 1 && !during_ahead));
    during_ahead = NULL;

    /* A failed read-ahead drops the block; the reading stream loads it */
    serve = 0;
    read_ok(64 * 22 + 3, 8);
    read_ok(64 * 22 + 11, 8);
    fail_reads = 1;
    serve = 1;
    maybe_serve();
    fail_reads = 0;
    assert(find_block(64 * 23) < 0);
    card_reads = 0;
    for (sector = 64 * 22 + 19; sector < 64 * 23 + 16; sector += 8)
        read_ok(sector, 8);
    assert(card_reads == 1);

    /* A block read ahead, then written: the next read has the new data */
    serve = 1;
    read_ok(64 * 25 + 3, 8);
    read_ok(64 * 25 + 11, 8);
    assert(no_task || find_block(64 * 26) >= 0);
    write_random(64 * 26 + 30, 3);
    assert(find_block(64 * 26) < 0);
    for (sector = 64 * 25 + 19; sector < 64 * 27; sector += 8)
        read_ok(sector, 8);

    /* Random reads, streams and writes; the task runs at random points */
    serve = 2;
    uint32_t streams_at[3] = {7, 2000, 3500};
    for (int i = 0; i < 200000; i++)
    {
        unsigned op = next() % 16, count = 1 + next() % (op == 15 ? 100 : 12);
        uint32_t *s = &streams_at[next() % 3];

        if (op < 10)
        {
            if (*s + count > CARD_SECTORS)
                *s = next() % 64;
            read_ok(*s, count);
            *s += count;
        }
        else
        {
            sector = next() % (CARD_SECTORS - count);
            if (op < 14)
                read_ok(sector, count);
            else
                write_random(sector, count);
        }
    }
    assert(!memcmp(disk, model, sizeof(disk)));

    /* A failed recovery: no card access and no cached data afterwards */
    serve = 0;
    read_ok(64 * 60 + 3, 8);
    read_ok(64 * 60 + 11, 8);
    assert(find_block(64 * 60) >= 0);
    fail_code = ESP_ERR_TIMEOUT;
    recover_result = ESP_FAIL;
    /* The same bytes: the timed-out write's first sector reaches the card */
    memcpy(out, model + 64 * 61 * SECTOR_BYTES, 2 * SECTOR_BYTES);
    fail_writes = 1;
    unsigned before = recovers;
    assert(disk_impl->write(0, out, 64 * 61, 2) == RES_ERROR && recovers == before + 1);
    for (int i = 0; i < BLOCKS; i++)
        assert(!blocks[i].valid);
    card_reads = 0;
    assert(disk_impl->read(0, out, 64 * 60 + 3, 8) == RES_ERROR);
    assert(disk_impl->read(0, out, 64 * 62, 70) == RES_ERROR);
    assert(disk_impl->write(0, out, 64 * 61, 2) == RES_ERROR);
    assert(!card_reads && recovers == before + 1 && !memcmp(disk, model, sizeof(disk)));
    printf("PASS\n");
    return 0;
}
