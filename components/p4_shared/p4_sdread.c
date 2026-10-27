/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* FatFs disk functions for the SD card with a read cache. FatFs reads at
   most one cluster per call; a read that continues an earlier one loads
   the whole aligned block that holds it in one card read, and a task on
   CPU0 reads the next block ahead. A foreground card access that times out
   runs the recovery function once and is tried again; after a failed
   recovery the card is unavailable until a restart. */

#include "p4_sdread.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

#define SECTOR_BYTES 512
#define BLOCK_SECTORS 64
#define BLOCKS 4
/* The largest PSRAM cache line (128-byte L2 lines): the card reads into
   aligned blocks directly, without a bounce buffer. */
#define BLOCK_ALIGN 128
/* Read streams, such as a data track and an audio track file */
#define STREAMS 2
#define NO_SECTOR UINT32_MAX

static const char *TAG = "p4_nano_sdread";
static sdmmc_card_t *card;
static p4_sdread_recover_t recover;
/* With card_lock: set by a failed recovery */
static bool card_failed;
/* With card_lock: multi-block writes are not used */
#if CONFIG_PCSX_SD_SINGLE_BLOCK_WRITES
static bool single_writes = true;
#else
static bool single_writes;
#endif
/* card_lock: card access, taken before state_lock; state_lock: blocks and streams */
static SemaphoreHandle_t card_lock, state_lock;
static TaskHandle_t ahead_task;
static uint32_t stamp, ahead = NO_SECTOR;
static struct
{
    uint8_t *data;
    uint32_t first, used;
    bool valid;
} blocks[BLOCKS];
static struct
{
    uint32_t next, used;
} streams[STREAMS];

static DSTATUS sd_init(BYTE pdrv)
{
    (void)pdrv;
    return sdmmc_get_status(card) == ESP_OK ? 0 : STA_NOINIT;
}

static DSTATUS sd_status(BYTE pdrv)
{
    (void)pdrv;
    return 0;
}

/* With card_lock: a card read into dst, or a write from src. With
   may_recover, again after a recovery when it timed out. */
static esp_err_t card_access(void *dst, const void *src, uint32_t sector, uint32_t count,
        bool may_recover)
{
    bool write = src != NULL;

    for (int attempt = 0;; attempt++)
    {
        if (card_failed)
            return ESP_ERR_INVALID_STATE;
        esp_err_t result = ESP_OK;

        /* One block at a time (CMD24, no stop command): when configured, or
           after a timed-out multi-block write until a restart */
        if (write && single_writes && count > 1)
            for (uint32_t i = 0; i < count && result == ESP_OK; i++)
                result = sdmmc_write_sectors(card, (const uint8_t *)src + i * SECTOR_BYTES, sector + i, 1);
        else
            result = write ? sdmmc_write_sectors(card, src, sector, count)
                    : sdmmc_read_sectors(card, dst, sector, count);
        if (result != ESP_ERR_TIMEOUT || attempt || !recover || !may_recover)
            return result;
        esp_err_t recovered = recover(card);
        if (recovered != ESP_OK)
        {
            /* The card may be another one or half initialized: no card
               access and no cached data from now on. */
            card_failed = true;
            xSemaphoreTake(state_lock, portMAX_DELAY);
            for (int i = 0; i < BLOCKS; i++)
                blocks[i].valid = false;
            xSemaphoreGive(state_lock);
            ESP_LOGE(TAG, "SD recovery failed: %s; card unavailable until restart",
                    esp_err_to_name(recovered));
            return result;
        }
        ESP_LOGW(TAG, "SD %s timed out; card initialized again", write ? "write" : "read");
        if (write && count > 1 && !single_writes)
        {
            single_writes = true;
            ESP_LOGW(TAG, "SD writes one block at a time until a restart");
        }
    }
}

static int find_block(uint32_t sector)
{
    for (int i = 0; i < BLOCKS; i++)
        if (blocks[i].valid && sector - blocks[i].first < BLOCK_SECTORS)
            return i;
    return -1;
}

/* With state_lock: copies cached sectors from sector on and asks for the
   block after each one used. Returns the first sector not copied. */
static uint32_t copy_cached(BYTE **buff, uint32_t sector, uint32_t end)
{
    int b;

    while (sector < end && (b = find_block(sector)) >= 0)
    {
        uint32_t n = blocks[b].first + BLOCK_SECTORS - sector;
        if (n > end - sector)
            n = end - sector;
        memcpy(*buff, blocks[b].data + (sector - blocks[b].first) * SECTOR_BYTES,
                n * SECTOR_BYTES);
        blocks[b].used = stamp;
        *buff += n * SECTOR_BYTES;
        sector += n;
        uint32_t next = blocks[b].first + BLOCK_SECTORS;
        if (ahead_task && ahead != next && find_block(next) < 0)
        {
            ahead = next;
            xTaskNotifyGive(ahead_task);
        }
    }
    return sector;
}

/* With card_lock: reads the block that holds sector into the least
   recently used slot; the read-ahead task does not recover the card. */
static int load_block(uint32_t sector, bool may_recover)
{
    uint32_t first = sector & ~(uint32_t)(BLOCK_SECTORS - 1);
    esp_err_t result;
    int b = 0;

    xSemaphoreTake(state_lock, portMAX_DELAY);
    for (int i = 1; i < BLOCKS; i++)
        if (blocks[b].valid && (!blocks[i].valid || blocks[i].used < blocks[b].used))
            b = i;
    blocks[b].valid = false;
    xSemaphoreGive(state_lock);
    /* The last block of the card may be short; such reads go direct. */
    result = card_access(blocks[b].data, NULL, first, BLOCK_SECTORS, may_recover);
    xSemaphoreTake(state_lock, portMAX_DELAY);
    blocks[b].first = first;
    blocks[b].valid = result == ESP_OK;
    blocks[b].used = ++stamp;
    xSemaphoreGive(state_lock);
    return result == ESP_OK ? b : -1;
}

/* Reads the block asked for unless it is cached by now. */
static void read_ahead(void)
{
    xSemaphoreTake(card_lock, portMAX_DELAY);
    xSemaphoreTake(state_lock, portMAX_DELAY);
    uint32_t sector = ahead;
    bool needed = sector != NO_SECTOR && find_block(sector) < 0;
    xSemaphoreGive(state_lock);
    if (needed)
        load_block(sector, false);
    xSemaphoreGive(card_lock);
}

static void ahead_main(void *arg)
{
    (void)arg;
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        read_ahead();
    }
}

static DRESULT sd_read(BYTE pdrv, BYTE *buff, uint32_t sector, UINT count)
{
    esp_err_t result = ESP_OK;
    uint32_t end = sector + count;
    int s = 0;
    bool stream;

    (void)pdrv;
    xSemaphoreTake(state_lock, portMAX_DELAY);
    for (int i = 1; i < STREAMS; i++)
        if (streams[i].next == sector || (streams[s].next != sector
                && streams[i].used < streams[s].used))
            s = i;
    stream = streams[s].next == sector;
    streams[s].next = end;
    streams[s].used = ++stamp;
    if (count >= BLOCK_SECTORS)
        stream = false;
    else if (find_block(sector) >= 0)
        stream = true;
    if (stream)
        sector = copy_cached(&buff, sector, end);
    xSemaphoreGive(state_lock);
    if (sector == end)
        return RES_OK;
    xSemaphoreTake(card_lock, portMAX_DELAY);
    while (stream && sector < end)
    {
        xSemaphoreTake(state_lock, portMAX_DELAY);
        sector = copy_cached(&buff, sector, end);
        xSemaphoreGive(state_lock);
        if (sector < end && load_block(sector, true) < 0)
            break;
    }
    if (sector < end)
        result = card_access(buff, NULL, sector, end - sector, true);
    xSemaphoreGive(card_lock);
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "SD read failed: %s", esp_err_to_name(result));
        return RES_ERROR;
    }
    return RES_OK;
}

static DRESULT sd_write(BYTE pdrv, const BYTE *buff, uint32_t sector, UINT count)
{
    esp_err_t result;

    (void)pdrv;
    xSemaphoreTake(card_lock, portMAX_DELAY);
    xSemaphoreTake(state_lock, portMAX_DELAY);
    for (int i = 0; i < BLOCKS; i++)
        if (blocks[i].first < sector + count && sector < blocks[i].first + BLOCK_SECTORS)
            blocks[i].valid = false;
    xSemaphoreGive(state_lock);
    result = card_access(NULL, buff, sector, count, true);
    xSemaphoreGive(card_lock);
    if (result != ESP_OK)
    {
        ESP_LOGE(TAG, "SD write failed: %s", esp_err_to_name(result));
        return RES_ERROR;
    }
    return RES_OK;
}

/* As the IDF SD card disk functions; no trim. */
static DRESULT sd_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    switch (cmd)
    {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *(DWORD *)buff = card->csd.capacity;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = card->csd.sector_size;
        return RES_OK;
    }
    return RES_ERROR;
}

esp_err_t p4_sdread_init(sdmmc_card_t *sd_card, p4_sdread_recover_t recover_card)
{
    static const ff_diskio_impl_t impl = {
        .init = sd_init,
        .status = sd_status,
        .read = sd_read,
        .write = sd_write,
        .ioctl = sd_ioctl,
    };
    BYTE pdrv = ff_diskio_get_pdrv_card(sd_card);

    if (pdrv == 0xff || sd_card->csd.sector_size != SECTOR_BYTES)
        return ESP_ERR_NOT_SUPPORTED;
    if (card_lock)
        return ESP_ERR_INVALID_STATE;
    card_lock = xSemaphoreCreateMutex();
    state_lock = card_lock ? xSemaphoreCreateMutex() : NULL;
    bool ok = state_lock != NULL;
    for (int i = 0; ok && i < BLOCKS; i++)
    {
        blocks[i].valid = false;
        blocks[i].data = heap_caps_aligned_alloc(BLOCK_ALIGN, BLOCK_SECTORS * SECTOR_BYTES,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = blocks[i].data != NULL;
    }
    if (!ok)
    {
        /* The IDF functions stay; release what this call took. */
        for (int i = 0; i < BLOCKS; i++)
            heap_caps_free(blocks[i].data);
        memset(blocks, 0, sizeof(blocks));
        if (state_lock)
            vSemaphoreDelete(state_lock);
        if (card_lock)
            vSemaphoreDelete(card_lock);
        card_lock = state_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < STREAMS; i++)
        streams[i].next = NO_SECTOR;
    card = sd_card;
    recover = recover_card;
    /* Stack in PSRAM; the task makes no flash calls. Without it, reads
       load blocks themselves. */
    if (xTaskCreatePinnedToCoreWithCaps(ahead_main, "pcsx_sdread", 3072, NULL,
            tskIDLE_PRIORITY + 2, &ahead_task, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        ahead_task = NULL;
    ff_diskio_register(pdrv, &impl);
    ESP_LOGI(TAG, "SD read cache: %d blocks of %d KiB, read-ahead %s", BLOCKS,
            BLOCK_SECTORS * SECTOR_BYTES / 1024, ahead_task ? "on CPU0" : "off");
    return ESP_OK;
}
