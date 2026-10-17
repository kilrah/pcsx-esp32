/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_state.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libretro.h"

#define CHUNK_BYTES 65536
#define HEADER_BYTES 24

static const char *TAG = "pcsx_state";
static const uint8_t magic[8] = {'P', 'C', 'S', 'X', 'S', 'T', '1', 0};
static char game_path[512], base_path[PCSX_STATE_PATH_BYTES];

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = value >> (i * 8);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16
            | (uint32_t)p[3] << 24;
}

static uint32_t checksum(const uint8_t *data, size_t size)
{
    uint32_t crc = 0;

    while (size)
    {
        size_t n = size < CHUNK_BYTES ? size : CHUNK_BYTES;
        crc = esp_rom_crc32_le(crc, data, n);
        data += n;
        size -= n;
        vTaskDelay(1);
    }
    return crc;
}

static bool transfer(FILE *file, uint8_t *data, size_t size, bool write)
{
    while (size)
    {
        size_t n = size < CHUNK_BYTES ? size : CHUNK_BYTES;
        size_t done = write ? fwrite(data, 1, n, file) : fread(data, 1, n, file);
        if (done != n)
            return false;
        data += n;
        size -= n;
        vTaskDelay(1);
    }
    return true;
}

static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static bool make_dirs(const char *path)
{
    char dir[PCSX_STATE_PATH_BYTES];

    snprintf(dir, sizeof(dir), "%s", path);
    /* The first component is the mounted volume, not a FAT directory. */
    char *p = strchr(dir + 1, '/');
    if (!p)
        return false;
    for (p++; *p; p++)
    {
        if (*p != '/')
            continue;
        *p = 0;
        if (mkdir(dir, 0777) != 0 && errno != EEXIST)
            return false;
        *p = '/';
    }
    return true;
}

static esp_err_t slot_path(unsigned slot, char *path, size_t capacity)
{
    if (!base_path[0])
        return ESP_ERR_NOT_SUPPORTED;
    if (slot > 9)
        return ESP_ERR_INVALID_ARG;
    int n = slot ? snprintf(path, capacity, "%s%u", base_path, slot)
                 : snprintf(path, capacity, "%s", base_path);
    return n > 0 && (size_t)n < capacity ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t pcsx_state_init(const char *game, const char *base)
{
    game_path[0] = base_path[0] = 0;
    if (!game || !base)
        return ESP_ERR_NOT_SUPPORTED;
    if (!game[0] || !base[0] || strlen(game) >= sizeof(game_path)
            || strlen(base) + 1 >= sizeof(base_path))
        return ESP_ERR_INVALID_SIZE;
    strcpy(game_path, game);
    strcpy(base_path, base);
    return ESP_OK;
}

esp_err_t pcsx_state_save(unsigned slot)
{
    char path[PCSX_STATE_PATH_BYTES], temp[PCSX_STATE_PATH_BYTES + 4];
    char backup[PCSX_STATE_PATH_BYTES + 4];
    uint8_t header[HEADER_BYTES] = {0};
    size_t size = retro_serialize_size(), name_size = strlen(game_path);
    esp_err_t result = slot_path(slot, path, sizeof(path));

    if (result != ESP_OK)
        return result;
    if (!size || size > UINT32_MAX)
        return ESP_ERR_INVALID_SIZE;
    uint8_t *data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data)
        return ESP_ERR_NO_MEM;
    bool valid = retro_serialize(data, size);
    if (!valid)
    {
        heap_caps_free(data);
        return ESP_FAIL;
    }
    memcpy(header, magic, sizeof(magic));
    put32(header + 8, 1);
    put32(header + 12, size);
    put32(header + 16, name_size);
    put32(header + 20, checksum(data, size));
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    snprintf(backup, sizeof(backup), "%s.bak", path);

    FILE *file = make_dirs(path) ? fopen(temp, "wb") : NULL;
    valid = file && fwrite(header, 1, sizeof(header), file) == sizeof(header)
            && fwrite(game_path, 1, name_size, file) == name_size
            && transfer(file, data, size, true) && fflush(file) == 0
            && fsync(fileno(file)) == 0;
    if (file && fclose(file) != 0)
        valid = false;
    heap_caps_free(data);

    /* FAT cannot replace a file by rename. Keep the old slot until the
       complete temporary file is in place. A lone backup remains loadable. */
    if (valid && !exists(path) && exists(backup))
        valid = rename(backup, path) == 0;
    bool had_file = exists(path);
    if (valid && had_file)
    {
        if (exists(backup) && remove(backup) != 0)
            valid = false;
        if (valid)
            valid = rename(path, backup) == 0;
    }
    if (valid && rename(temp, path) != 0)
    {
        valid = false;
        if (had_file)
            rename(backup, path);
    }
    if (valid)
    {
        remove(backup);
        ESP_LOGI(TAG, "State saved: %s", path);
    }
    else
        remove(temp);
    return valid ? ESP_OK : ESP_FAIL;
}

esp_err_t pcsx_state_load(unsigned slot)
{
    char path[PCSX_STATE_PATH_BYTES], backup[PCSX_STATE_PATH_BYTES + 4];
    char saved_game[sizeof(game_path)];
    uint8_t header[HEADER_BYTES];
    size_t size = retro_serialize_size(), name_size = strlen(game_path);
    esp_err_t result = slot_path(slot, path, sizeof(path));

    if (result != ESP_OK)
        return result;
    if (!size || size > UINT32_MAX)
        return ESP_ERR_INVALID_SIZE;
    snprintf(backup, sizeof(backup), "%s.bak", path);
    const char *source = exists(path) ? path : backup;
    FILE *file = fopen(source, "rb");
    if (!file)
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    bool valid = fread(header, 1, sizeof(header), file) == sizeof(header)
            && !memcmp(header, magic, sizeof(magic)) && get32(header + 8) == 1
            && get32(header + 12) == size && get32(header + 16) == name_size
            && fread(saved_game, 1, name_size, file) == name_size
            && !memcmp(saved_game, game_path, name_size);
    uint8_t *data = valid ? heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    result = valid ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
    if (data)
    {
        valid = transfer(file, data, size, false) && fgetc(file) == EOF && !ferror(file);
        if (valid)
            valid = checksum(data, size) == get32(header + 20);
        result = valid ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }
    if (fclose(file) != 0)
        result = ESP_FAIL;
    if (result == ESP_OK)
    {
        uint8_t *current = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!current)
            result = ESP_ERR_NO_MEM;
        else if (!retro_serialize(current, size))
            result = ESP_FAIL;
        else if (!retro_unserialize(data, size))
        {
            result = ESP_FAIL;
            /* Do not resume a partially restored core. */
            ESP_ERROR_CHECK(retro_unserialize(current, size) ? ESP_OK : ESP_FAIL);
        }
        heap_caps_free(current);
    }
    heap_caps_free(data);
    if (result == ESP_OK)
        ESP_LOGI(TAG, "State loaded: %s", source);
    return result;
}
