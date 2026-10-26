/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_memcard.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pcsx_memcard_file.h"

#define QUIET_US 500000
#define CAP_US 10000000
#define RETRY_US 10000000
#define IDLE_MS 2000
/* A range, or a wait for a retry, is checked this often. */
#define POLL_MS 100
#define CHUNK_BYTES 4096
#define FORCE_WAIT_MS 10000
#define STACK_BYTES 4096

enum mode
{
    MODE_OFF,       /* no card file: nothing to store */
    MODE_ON,
    MODE_ERROR,     /* the last commit failed; retried after RETRY_US */
    MODE_SUSPENDED, /* files may change on storage */
    MODE_DISABLED,  /* no more writes this boot */
    MODE_REPLACED,  /* the card file was replaced: nothing to store */
};

static const char *TAG = "pcsx_mcd";

/* The card mutex guards the shadow and the fields after it. The core
   writes under it (CPU0, task context); the writer copies under it. */
static SemaphoreHandle_t lock;
static uint8_t *shadow;
static uint32_t gen;
static bool pending;
static int64_t last_write, first_unsaved;
static int64_t hook_wait_max;
static unsigned span_rejects;

static const char *ram;
static atomic_bool enabled, paused;
/* Forced stores that ran while paused */
static atomic_uint paused_writes;
/* The start failed: card writes are not followed. */
static bool unavailable;
static atomic_int mode = MODE_OFF;

/* Writer state */
static TaskHandle_t task;
static uint8_t *snapshot;
static struct pcsx_mcd_files files;
static int64_t retry_at;
static atomic_bool writing;
static SemaphoreHandle_t force_lock, force_done;
static atomic_uint force_seq, force_done_seq;
static esp_err_t force_result;

void pcsx_memcard_written(const char *data, uint32_t adr, int size)
{
    if (!atomic_load_explicit(&enabled, memory_order_acquire) || data != ram)
        return;
    if (size <= 0 || adr >= PCSX_MCD_BYTES)
    {
        if (!span_rejects++)
            ESP_LOGE(TAG, "Card write outside the card: %"PRIu32" + %d", adr, size);
        return;
    }
    if ((uint32_t)size > PCSX_MCD_BYTES - adr)
        size = PCSX_MCD_BYTES - adr;

    int64_t now = esp_timer_get_time();
    xSemaphoreTake(lock, portMAX_DELAY);
    int64_t waited = esp_timer_get_time() - now;
    memcpy(shadow + adr, data + adr, size);
    gen++;
    last_write = now;
    if (!pending)
    {
        pending = true;
        first_unsaved = now;
    }
    if (waited > hook_wait_max)
        hook_wait_max = waited;
    xSemaphoreGive(lock);
    if (task)
        xTaskNotifyGive(task);
}

/* Copies the shadow to the snapshot. A chunked copy takes the mutex per
   chunk and is rejected when a write lands in between; a full copy holds
   it throughout. On success the pending writes are taken. */
static bool capture(bool full, int64_t *first)
{
    uint32_t start = 0;

    for (size_t at = 0; at < PCSX_MCD_BYTES; at += CHUNK_BYTES)
    {
        bool last = at + CHUNK_BYTES == PCSX_MCD_BYTES;

        if (!full || !at)
            xSemaphoreTake(lock, portMAX_DELAY);
        if (!at)
            start = gen;
        else if (gen != start)
        {
            xSemaphoreGive(lock);
            return false;
        }
        memcpy(snapshot + at, shadow + at, CHUNK_BYTES);
        if (last)
        {
            *first = first_unsaved;
            pending = false;
        }
        if (!full || last)
            xSemaphoreGive(lock);
    }
    return true;
}

/* The writes of a failed commit are pending again from their first time. */
static void restore_pending(int64_t first)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!pending || first < first_unsaved)
        first_unsaved = first;
    pending = true;
    xSemaphoreGive(lock);
}

static esp_err_t commit_snapshot(bool full, int64_t first)
{
    int64_t start = esp_timer_get_time();
    esp_err_t result = pcsx_mcd_file_commit(&files, snapshot, snapshot);
    int64_t end = esp_timer_get_time();

    if (result == ESP_OK)
    {
        int64_t wait;

        xSemaphoreTake(lock, portMAX_DELAY);
        wait = hook_wait_max;
        hook_wait_max = 0;
        xSemaphoreGive(lock);
        ESP_LOGI(TAG, "Card saved: generation %"PRIu32", %s capture, write %"PRId64" ms, "
                "%"PRId64" ms after the first write, longest core wait %"PRId64" us",
                files.primary.gen, full ? "full" : "chunked", (end - start) / 1000,
                (end - first) / 1000, wait);
        if (atomic_load(&mode) == MODE_ERROR)
            atomic_store(&mode, MODE_ON);
        return ESP_OK;
    }
    restore_pending(first);
    if (result == ESP_FAIL)
    {
        retry_at = end + RETRY_US;
        atomic_store(&mode, MODE_ERROR);
        ESP_LOGE(TAG, "Card not saved; retry in %d s", RETRY_US / 1000000);
    }
    else
    {
        atomic_store(&mode, MODE_DISABLED);
        ESP_LOGE(TAG, "Card not saved: %s; card saving off until restart",
                esp_err_to_name(result));
    }
    return result;
}

static esp_err_t forced_commit(void)
{
    int m = atomic_load(&mode);
    int64_t first;

    if (m != MODE_ON && m != MODE_ERROR)
        return ESP_ERR_INVALID_STATE;
    /* Set before the pause is read: a range either sees it at its start
       or counts this store at its end. */
    atomic_store(&writing, true);
    if (atomic_load(&paused))
        atomic_fetch_add(&paused_writes, 1);
    capture(true, &first);
    esp_err_t result = commit_snapshot(true, first);
    atomic_store(&writing, false);
    return result;
}

/* Writes run while on, and after a failure once its retry time came. */
static bool may_write(int m, int64_t now)
{
    return m == MODE_ON || (m == MODE_ERROR && now >= retry_at);
}

static TickType_t ticks_until(int64_t at, int64_t now)
{
    return at <= now ? 0 : pdMS_TO_TICKS((at - now + 999) / 1000) + 1;
}

/* One wait for the next deadline or a request, then its work. */
static void writer_step(void)
{
    int64_t now = esp_timer_get_time();
    int m = atomic_load(&mode);
    TickType_t ticks = pdMS_TO_TICKS(IDLE_MS);

    if (m == MODE_ERROR)
        ticks = ticks_until(retry_at, now);
    else if (m == MODE_ON)
    {
        xSemaphoreTake(lock, portMAX_DELAY);
        if (pending)
        {
            int64_t quiet = last_write + QUIET_US, cap = first_unsaved + CAP_US;
            ticks = ticks_until(quiet < cap ? quiet : cap, now);
        }
        xSemaphoreGive(lock);
    }
    if (atomic_load(&paused) && ticks < pdMS_TO_TICKS(POLL_MS))
        ticks = pdMS_TO_TICKS(POLL_MS);
    ulTaskNotifyTake(pdTRUE, ticks);

    unsigned seq = atomic_load(&force_seq);
    if (seq != atomic_load(&force_done_seq))
    {
        force_result = forced_commit();
        atomic_store(&force_done_seq, seq);
        xSemaphoreGive(force_done);
        return;
    }
    now = esp_timer_get_time();
    if (!may_write(atomic_load(&mode), now))
        return;

    bool due, full;
    xSemaphoreTake(lock, portMAX_DELAY);
    due = pending && (now >= last_write + QUIET_US || now >= first_unsaved + CAP_US);
    full = now >= first_unsaved + CAP_US;
    xSemaphoreGive(lock);
    if (!due)
        return;
    /* One capture per deadline: a rejected chunked copy waits for the
       next quiet point or the cap; at the cap the copy is whole. */
    int64_t first;
    /* Set before the mode and the pause are read again: a suspend or a
       range start either sees it or is seen here. */
    atomic_store(&writing, true);
    if (may_write(atomic_load(&mode), now) && !atomic_load(&paused) && capture(full, &first))
        commit_snapshot(full, first);
    atomic_store(&writing, false);
}

static void writer_task(void *arg)
{
    (void)arg;
    for (;;)
        writer_step();
}

esp_err_t pcsx_memcard_start(const char *path, void *card, size_t size)
{
    enum pcsx_mcd_loaded loaded;

    if (ram || !path || !card || size != PCSX_MCD_BYTES)
        return ESP_ERR_INVALID_ARG;
    shadow = heap_caps_malloc(PCSX_MCD_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    snapshot = heap_caps_malloc(PCSX_MCD_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    lock = xSemaphoreCreateMutex();
    force_lock = xSemaphoreCreateMutex();
    force_done = xSemaphoreCreateBinary();
    if (!shadow || !snapshot || !lock || !force_lock || !force_done)
    {
        ESP_LOGE(TAG, "No memory for card saving; the card is not saved");
        unavailable = true;
        atomic_store(&mode, MODE_DISABLED);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t result = pcsx_mcd_file_load(&files, path, card, snapshot, &loaded);
    if (result == ESP_OK)
    {
        static const char *const how[] = {
            [PCSX_MCD_FORMATTED] = "new card",
            [PCSX_MCD_CHECKED] = "generation",
            [PCSX_MCD_IMPORTED] = "imported, generation",
        };
        ESP_LOGI(TAG, "Card %s: %s %"PRIu32, path, how[loaded], files.primary.gen
                ? files.primary.gen : files.bak.gen);
        atomic_store(&mode, MODE_ON);
    }
    else
    {
        ESP_LOGE(TAG, "Card %s not usable (%s); card saving off until restart", path,
                esp_err_to_name(result));
        atomic_store(&mode, MODE_DISABLED);
    }
    /* The shadow starts as the loaded card; then every write reaches it. */
    ram = card;
    memcpy(shadow, ram, PCSX_MCD_BYTES);
    if (atomic_load(&mode) == MODE_ON && xTaskCreatePinnedToCoreWithCaps(writer_task,
            "pcsx_mcd", STACK_BYTES, NULL, tskIDLE_PRIORITY + 1, &task, 1,
            MALLOC_CAP_SPIRAM) != pdPASS)
    {
        task = NULL;
        ESP_LOGE(TAG, "No card writer; card saving off until restart");
        atomic_store(&mode, MODE_DISABLED);
    }
    atomic_store_explicit(&enabled, true, memory_order_release);
    return result;
}

esp_err_t pcsx_memcard_commit(void)
{
    esp_err_t result;

    if (unavailable)
        return ESP_ERR_NO_MEM;
    if (atomic_load(&mode) == MODE_REPLACED)
        return ESP_OK;
    if (!task)
    {
        bool unsaved = false;

        if (lock)
        {
            xSemaphoreTake(lock, portMAX_DELAY);
            unsaved = pending;
            xSemaphoreGive(lock);
        }
        return unsaved ? ESP_ERR_INVALID_STATE : ESP_OK;
    }
    xSemaphoreTake(force_lock, portMAX_DELAY);
    unsigned seq = atomic_fetch_add(&force_seq, 1) + 1;
    xTaskNotifyGive(task);
    int64_t end = esp_timer_get_time() + FORCE_WAIT_MS * 1000LL;
    result = ESP_ERR_TIMEOUT;
    while (esp_timer_get_time() < end)
    {
        xSemaphoreTake(force_done, ticks_until(end, esp_timer_get_time()));
        if ((int)(atomic_load(&force_done_seq) - seq) >= 0)
        {
            result = force_result;
            break;
        }
    }
    xSemaphoreGive(force_lock);
    if (result != ESP_OK)
        ESP_LOGE(TAG, "Memory card not saved: %s", esp_err_to_name(result));
    return result;
}

void pcsx_memcard_suspend(void)
{
    if (!task)
        return;
    xSemaphoreTake(force_lock, portMAX_DELAY);
    int m = atomic_load(&mode);
    if (m == MODE_ON || m == MODE_ERROR)
        atomic_store(&mode, MODE_SUSPENDED);
    xSemaphoreGive(force_lock);
    while (atomic_load(&writing))
        vTaskDelay(1);
}

void pcsx_memcard_resume(bool changed)
{
    int expected = MODE_SUSPENDED;

    if (atomic_compare_exchange_strong(&mode, &expected, changed ? MODE_REPLACED : MODE_ON)
            && task)
        xTaskNotifyGive(task);
}

esp_err_t pcsx_memcard_stop(void)
{
    esp_err_t result = pcsx_memcard_commit();

    atomic_store_explicit(&enabled, false, memory_order_release);
    return result;
}

bool pcsx_memcard_pause(uint32_t timeout_ms)
{
    int64_t end = esp_timer_get_time() + timeout_ms * 1000LL;

    atomic_store(&paused_writes, 0);
    atomic_store(&paused, true);
    while (atomic_load(&writing))
    {
        if (esp_timer_get_time() >= end)
            return false;
        vTaskDelay(1);
    }
    return true;
}

bool pcsx_memcard_unpause(void)
{
    atomic_store(&paused, false);
    if (task)
        xTaskNotifyGive(task);
    return atomic_exchange(&paused_writes, 0) != 0;
}

esp_err_t pcsx_memcard_forget(const char *path)
{
    uint8_t *work = heap_caps_malloc(PCSX_MCD_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t result = work ? pcsx_mcd_file_forget(path, work) : ESP_ERR_NO_MEM;

    heap_caps_free(work);
    if (result != ESP_OK)
        ESP_LOGE(TAG, "Old card files of %s not removed: %s", path, esp_err_to_name(result));
    return result;
}

void pcsx_memcard_refuse(void)
{
    ESP_LOGE(TAG, "Card files may be changing; the card is not loaded or saved");
    unavailable = true;
    atomic_store(&mode, MODE_DISABLED);
}
