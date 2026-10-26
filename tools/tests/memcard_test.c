/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/pcsx_platform/pcsx_memcard.c with a fake clock, fake FreeRTOS
   and a fake file layer. The writer runs one writer_step() at a time; a
   forced commit runs it while the caller waits. */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pcsx_memcard_file.h"

static int64_t now_us;
static bool create_fails, malloc_fails;
static unsigned notifies, lock_takes, injected;
static TickType_t last_ticks;
/* Called when the card mutex is taken by the writer: a core write lands
   between two chunks when this returns true. */
static int inject_at_take = -1;
/* What lands there: a core write, or a suspend from another task. */
static bool inject_suspend, inject_pause;
static unsigned writer_takes;
static bool in_writer;

int64_t esp_timer_get_time(void)
{
    return now_us;
}

void heap_caps_free(void *p)
{
    free(p);
}

void *heap_caps_malloc(size_t size, unsigned caps)
{
    (void)caps;
    return malloc_fails ? NULL : malloc(size);
}

/* File layer */
static unsigned commits, loads;
static esp_err_t commit_result = ESP_OK, load_result = ESP_OK;
static uint8_t committed[PCSX_MCD_BYTES], loaded_card[PCSX_MCD_BYTES];
static int64_t commit_takes_us;
static void (*during_commit)(void);

esp_err_t pcsx_mcd_file_load(struct pcsx_mcd_files *files, const char *path, uint8_t *card,
        uint8_t *work, enum pcsx_mcd_loaded *loaded)
{
    (void)work;
    loads++;
    snprintf(files->path, sizeof(files->path), "%s", path);
    memcpy(card, loaded_card, PCSX_MCD_BYTES);
    files->primary.gen = 1;
    *loaded = PCSX_MCD_CHECKED;
    return load_result;
}

static unsigned forgets;
esp_err_t pcsx_mcd_file_forget(const char *path, uint8_t *work)
{
    (void)path, (void)work;
    forgets++;
    return ESP_OK;
}

esp_err_t pcsx_mcd_file_commit(struct pcsx_mcd_files *files, const uint8_t *card,
        uint8_t *work)
{
    assert(card == work);
    commits++;
    memcpy(committed, card, PCSX_MCD_BYTES);
    /* The core writes at the start of a long commit. */
    if (during_commit)
        during_commit();
    now_us += commit_takes_us;
    if (commit_result == ESP_OK)
        files->primary.gen++;
    return commit_result;
}

static void writer_step(void);

/* FreeRTOS */
struct fake_semaphore
{
    bool mutex, given, held;
};

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    struct fake_semaphore *s = calloc(1, sizeof(*s));
    s->mutex = true;
    return s;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return calloc(1, sizeof(struct fake_semaphore));
}

static SemaphoreHandle_t card_lock(void);
static void core_write(uint32_t adr, int size, uint8_t value);
void pcsx_memcard_suspend(void);
bool pcsx_memcard_pause(uint32_t timeout_ms);

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    (void)ticks;
    if (s->mutex)
    {
        if (s == card_lock() && in_writer)
        {
            /* The core writes while the writer does not hold the mutex. */
            if ((int)writer_takes++ == inject_at_take)
            {
                injected++;
                in_writer = false;
                if (inject_suspend)
                {
                    /* Released first: a suspend takes no card mutex. */
                    s->held = false;
                    pcsx_memcard_suspend();
                }
                else if (inject_pause)
                {
                    s->held = false;
                    assert(pcsx_memcard_pause(0));
                }
                else
                    core_write(9000, 128, 0x5a);
                in_writer = true;
            }
            lock_takes++;
        }
        assert(!s->held);
        s->held = true;
        return pdTRUE;
    }
    /* force_done: the writer runs while the caller waits. */
    if (!s->given)
    {
        in_writer = true;
        writer_step();
        in_writer = false;
    }
    bool given = s->given;
    s->given = false;
    return given ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    if (s->mutex)
    {
        assert(s->held);
        s->held = false;
    }
    else
        s->given = true;
    return pdTRUE;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name,
        uint32_t stack, void *arg, unsigned priority, TaskHandle_t *task, int core,
        unsigned caps)
{
    (void)fn, (void)name, (void)stack, (void)arg, (void)priority, (void)caps;
    assert(core == 1);
    *task = create_fails ? NULL : (TaskHandle_t)1;
    return create_fails ? pdFAIL : pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    (void)task;
    notifies++;
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    (void)clear;
    last_ticks = ticks;
    return 0;
}

void vTaskDelay(TickType_t ticks)
{
    now_us += ticks * 1000;
}

#include "../../components/pcsx_platform/pcsx_memcard.c"

static uint8_t card[PCSX_MCD_BYTES];

static SemaphoreHandle_t card_lock(void)
{
    return lock;
}

static void core_write(uint32_t adr, int size, uint8_t value)
{
    memset(card + adr, value, size);
    pcsx_memcard_written((const char *)card, adr, size);
}

static void step(void)
{
    in_writer = true;
    writer_step();
    in_writer = false;
}

static void reset(void)
{
    ram = NULL;
    task = NULL;
    shadow = snapshot = NULL;
    atomic_store(&mode, MODE_OFF);
    atomic_store(&enabled, false);
    atomic_store(&writing, false);
    atomic_store(&force_seq, 0);
    atomic_store(&force_done_seq, 0);
    gen = 0;
    pending = false;
    last_write = first_unsaved = retry_at = hook_wait_max = 0;
    span_rejects = 0;
    now_us = 1000000;
    create_fails = malloc_fails = false;
    atomic_store(&paused_writes, 0);
    unavailable = false;
    atomic_store(&paused, false);
    commits = loads = injected = writer_takes = 0;
    inject_at_take = -1;
    inject_suspend = false;
    commit_result = load_result = ESP_OK;
    commit_takes_us = 0;
    during_commit = NULL;
    for (size_t i = 0; i < PCSX_MCD_BYTES; i++)
        loaded_card[i] = (uint8_t)(i * 13);
    memset(card, 0xee, sizeof(card));
}

static void start(void)
{
    assert(pcsx_memcard_start("/sdcard/saves/ps1/G/G.mcd", card, sizeof(card)) == load_result);
    assert(memcmp(card, loaded_card, PCSX_MCD_BYTES) == 0);
    assert(memcmp(shadow, card, PCSX_MCD_BYTES) == 0);
}

static void hook_spans(void)
{
    reset();
    start();
    /* Another buffer (card 2) and bad spans are ignored. */
    static char other[PCSX_MCD_BYTES];
    pcsx_memcard_written(other, 0, 128);
    pcsx_memcard_written((const char *)card, PCSX_MCD_BYTES, 1);
    pcsx_memcard_written((const char *)card, 0, 0);
    pcsx_memcard_written((const char *)card, 5, -1);
    assert(!pending && span_rejects == 3 && !gen);
    /* A tail past the card end is cut. */
    memset(card + PCSX_MCD_BYTES - 72, 7, 72);
    pcsx_memcard_written((const char *)card, PCSX_MCD_BYTES - 72, 200);
    assert(pending && gen == 1 && memcmp(shadow, card, PCSX_MCD_BYTES) == 0);
    /* Sizes the core uses: 1, 118, 128, 1920 and a large buffered write. */
    core_write(128 * 3, 1, 0xa1);
    core_write(128 * 2 + 0xa, 0x76, 'n');
    core_write(128 * 40, 128, 1);
    core_write(128, 1920, 2);
    core_write(8192 * 3, 8192 * 2, 3);
    assert(gen == 6 && memcmp(shadow, card, PCSX_MCD_BYTES) == 0);
    assert(first_unsaved == 1000000 && last_write == 1000000);
}

static void quiet_point(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    step();
    assert(!commits && last_ticks >= 500 && last_ticks <= 502);
    now_us += 499000;
    step();
    assert(!commits);
    now_us += 1000;
    step();
    assert(commits == 1 && !pending && memcmp(committed, card, PCSX_MCD_BYTES) == 0);
    /* Chunked: one mutex hold per 4 KiB. */
    assert(lock_takes >= 32);
    step();
    assert(commits == 1 && last_ticks == IDLE_MS);
}

/* A write between chunks rejects the copy; the writer waits for the next
   deadline instead of copying again at once. Writes that go on are stored
   whole at the 10 s cap. */
static void continuous_writes(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    int64_t first = now_us;
    now_us += 500000;
    inject_at_take = 5;
    writer_takes = 0;
    step();
    assert(injected == 1 && !commits && pending && first_unsaved == first);
    step();
    assert(!commits && last_ticks >= 500);
    /* A write every 400 ms keeps the quiet point away. */
    while (now_us < first + CAP_US - 400000)
    {
        now_us += 400000;
        core_write(256, 128, (uint8_t)now_us);
        step();
        assert(!commits);
    }
    now_us = first + CAP_US;
    inject_at_take = 0;
    writer_takes = 0;
    lock_takes = 0;
    step();
    /* The write landed before the full copy, which held the mutex once. */
    assert(commits == 1 && lock_takes < 8 && !pending);
    assert(memcmp(committed, card, PCSX_MCD_BYTES) == 0);
    /* The next cap counts from the next write. */
    inject_at_take = -1;
    now_us += 100000;
    core_write(512, 128, 9);
    assert(first_unsaved == now_us);
}

static void slow_commit_write(void)
{
    core_write(1024, 128, 0x33);
}

/* A commit that takes longer than the cap: the writes made during it are
   stored at once, whole. */
static void slow_commit(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    now_us += 500000;
    commit_takes_us = 12000000;
    during_commit = slow_commit_write;
    step();
    assert(commits == 1 && pending);
    during_commit = NULL;
    commit_takes_us = 0;
    lock_takes = 0;
    step();
    assert(last_ticks == 0 && commits == 2 && lock_takes < 8 && !pending);
    assert(memcmp(committed, card, PCSX_MCD_BYTES) == 0);
}

static void failed_commit(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    int64_t first = now_us;
    now_us += 500000;
    commit_result = ESP_FAIL;
    step();
    assert(commits == 1 && pending && first_unsaved == first && atomic_load(&mode) == MODE_ERROR);
    /* Past the quiet point but before the retry time: nothing. */
    now_us += 600000;
    step();
    assert(commits == 1);
    now_us -= 600000;
    /* A newer write keeps the older first time. */
    now_us += 1000000;
    core_write(256, 128, 2);
    assert(first_unsaved == first);
    step();
    assert(commits == 1 && last_ticks >= 8000);
    commit_result = ESP_OK;
    now_us = retry_at;
    step();
    assert(commits == 2 && !pending && atomic_load(&mode) == MODE_ON);
    /* No generation left or files not normal: off until a restart. */
    core_write(256, 128, 3);
    now_us += 500000;
    commit_result = ESP_ERR_INVALID_STATE;
    step();
    assert(atomic_load(&mode) == MODE_DISABLED && pending);
    now_us += CAP_US;
    step();
    assert(commits == 3);
    assert(pcsx_memcard_commit() == ESP_ERR_INVALID_STATE);
}

static void forced(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    lock_takes = 0;
    assert(pcsx_memcard_commit() == ESP_OK);
    assert(commits == 1 && !pending && lock_takes < 8);
    assert(memcmp(committed, card, PCSX_MCD_BYTES) == 0);
    /* Nothing new: still stored (the file layer skips equal bytes). */
    assert(pcsx_memcard_commit() == ESP_OK && commits == 2);
    commit_result = ESP_FAIL;
    core_write(128, 128, 2);
    assert(pcsx_memcard_commit() == ESP_FAIL && pending);
    commit_result = ESP_OK;
    assert(pcsx_memcard_commit() == ESP_OK && !pending && atomic_load(&mode) == MODE_ON);
}

static void suspended(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    pcsx_memcard_suspend();
    now_us += CAP_US;
    step();
    assert(!commits && pending);
    assert(pcsx_memcard_commit() == ESP_ERR_INVALID_STATE && !commits);
    pcsx_memcard_resume(false);
    step();
    assert(commits == 1 && !pending);
    core_write(128, 128, 2);
    pcsx_memcard_suspend();
    pcsx_memcard_resume(true);
    now_us += CAP_US;
    step();
    /* A replaced card file: nothing is stored over it, and a store before
       the restart succeeds without a write. */
    assert(commits == 1 && atomic_load(&mode) == MODE_REPLACED);
    assert(pcsx_memcard_commit() == ESP_OK && commits == 1);

    /* A suspend while the writer decides: no copy and no file step. */
    reset();
    start();
    core_write(128, 128, 1);
    now_us += 500000;
    inject_at_take = 1;
    inject_suspend = true;
    step();
    inject_suspend = false;
    assert(injected == 1 && !commits && pending && atomic_load(&mode) == MODE_SUSPENDED);
}

static void measured_range(void)
{
    reset();
    start();
    core_write(128, 128, 1);
    now_us += CAP_US;
    assert(pcsx_memcard_pause(0));
    step();
    assert(!commits && last_ticks == POLL_MS);
    assert(!pcsx_memcard_unpause());
    step();
    assert(commits == 1);

    /* A range starts while the writer decides: no copy and no file step. */
    core_write(128, 128, 2);
    now_us += 500000;
    inject_at_take = 1;
    inject_pause = true;
    writer_takes = 0;
    step();
    inject_pause = false;
    inject_at_take = -1;
    assert(injected == 1 && commits == 1 && pending);
    /* A forced commit in a range is counted for its end. */
    assert(pcsx_memcard_commit() == ESP_OK && commits == 2);
    assert(pcsx_memcard_unpause() && !pcsx_memcard_unpause());
    /* A write still running when a range starts: the pause says so. */
    atomic_store(&writing, true);
    assert(!pcsx_memcard_pause(0));
    atomic_store(&writing, false);
    pcsx_memcard_unpause();
}

static void start_failures(void)
{
    /* Card files in the middle of a change: refused; a game change too. */
    reset();
    pcsx_memcard_refuse();
    core_write(128, 128, 1);
    assert(!pending && pcsx_memcard_commit() == ESP_ERR_NO_MEM);
    /* The drop of older versions before a web change */
    reset();
    assert(pcsx_memcard_forget("/sdcard/saves/ps1/H/H.mcd") == ESP_OK && forgets == 1);
    malloc_fails = true;
    assert(pcsx_memcard_forget("/sdcard/saves/ps1/H/H.mcd") == ESP_ERR_NO_MEM && forgets == 1);
    malloc_fails = false;
    /* No memory: nothing is followed, and a game change is refused. */
    reset();
    malloc_fails = true;
    assert(pcsx_memcard_start("/sdcard/saves/ps1/G/G.mcd", card, sizeof(card)) == ESP_ERR_NO_MEM);
    malloc_fails = false;
    assert(pcsx_memcard_commit() == ESP_ERR_NO_MEM);
    /* Files not usable: no writer; the card RAM is still followed. */
    reset();
    load_result = ESP_FAIL;
    start();
    assert(!task && atomic_load(&mode) == MODE_DISABLED);
    assert(pcsx_memcard_commit() == ESP_OK);
    core_write(128, 128, 1);
    assert(pcsx_memcard_commit() == ESP_ERR_INVALID_STATE);
    /* No writer task. */
    reset();
    create_fails = true;
    start();
    assert(!task && atomic_load(&mode) == MODE_DISABLED);
    /* Stopped: later writes are not followed. */
    reset();
    start();
    assert(pcsx_memcard_stop() == ESP_OK);
    core_write(128, 128, 1);
    assert(!pending && !gen);
}

int main(void)
{
    hook_spans();
    quiet_point();
    continuous_writes();
    slow_commit();
    failed_commit();
    forced();
    suspended();
    measured_range();
    start_failures();
    printf("PASS\n");
    return 0;
}
