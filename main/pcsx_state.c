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

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libretro.h"
#include "pcsx_board.h"
#include "pcsx_memcard.h"
#include "pcsx_png.h"
#include "pcsx_sleep.h"

#define CHUNK_BYTES 65536
/* Other tasks run this long once per chunk. */
#define YIELD_US 500
#define HEADER_BYTES 24

/* The core reads and writes states through these (libpcsxcore/psxcommon.h). */
struct PcsxSaveFuncs
{
    void *(*open)(const char *name, const char *mode);
    int (*read)(void *file, void *buf, uint32_t len);
    int (*write)(void *file, const void *buf, uint32_t len);
    long (*seek)(void *file, long offs, int whence);
    void (*close)(void *file);
};
extern struct PcsxSaveFuncs SaveFuncs;

/* A state streamed through its slot file at offset start, with no state
   buffer. A save writes in order and adds to crc. A load's first pass keeps
   the CRC of every CHUNK_BYTES chunk in crcs; the second hands the core
   bytes only from the chunk in buffer once its CRC matches. */
struct stream
{
    FILE *file;
    const char *path;
    uint8_t *buffer;
    uint32_t *crcs;
    long start;
    size_t size, pos, chunk;
    uint32_t crc;
    bool write, failed;
};

/* Why the last load restarted the board, kept across that restart */
enum restart_reason
{
    RESTART_READ = 1,
    RESTART_PAST,
};
#define RESTART_MAGIC 0x53544c00u

static const char *TAG = "pcsx_state";
static RTC_NOINIT_ATTR uint32_t restart_mark[2];
static const uint8_t magic[8] = {'P', 'C', 'S', 'X', 'S', 'T', '1', 0};
static const uint8_t zeros[1024];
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

static void log_memory(void)
{
    ESP_LOGI(TAG, "PSRAM for the state: free %u KiB, largest block %u KiB",
            (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
            (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
}

static size_t chunk_count(size_t size)
{
    return (size + CHUNK_BYTES - 1) / CHUNK_BYTES;
}

static size_t chunk_bytes(size_t size, size_t i)
{
    size_t left = size - i * CHUNK_BYTES;
    return left < CHUNK_BYTES ? left : CHUNK_BYTES;
}

/* Other tasks run once per CHUNK_BYTES of the state. */
static void advance(struct stream *s, size_t n)
{
    size_t before = s->pos;

    s->pos += n;
    if (before / CHUNK_BYTES != s->pos / CHUNK_BYTES)
        pcsx_sleep_us(YIELD_US);
}

static bool read_chunk(struct stream *s, size_t i)
{
    size_t n = chunk_bytes(s->size, i);

    return s->file && fseek(s->file, s->start + (long)(i * CHUNK_BYTES), SEEK_SET) == 0
            && fread(s->buffer, 1, n, s->file) == n
            && esp_rom_crc32_le(0, s->buffer, n) == s->crcs[i];
}

/* The core has begun to restore and does not check its reads: a byte it
   cannot get as checked restarts the board instead of going back to it.
   The next boot skips its boot load once (pcsx_state_restarted()). The
   memory card was stored before the restore began. */
static void restart(enum restart_reason reason, size_t chunk)
{
    if (reason == RESTART_READ)
        ESP_LOGE(TAG, "State chunk %u unreadable while restoring; restarting", (unsigned)chunk);
    else
        ESP_LOGE(TAG, "State read past its size while restoring; restarting");
    restart_mark[0] = RESTART_MAGIC | reason;
    restart_mark[1] = ~restart_mark[0];
    esp_restart();
}

/* Chunk i in buffer, as the first pass checked it, after up to three
   tries (the last two with the file opened again). */
static void load_chunk(struct stream *s, size_t i)
{
    if (s->chunk == i)
        return;
    s->chunk = SIZE_MAX;
    for (unsigned tries = 0; tries < 3; tries++)
    {
        if (tries)
        {
            if (s->file)
                fclose(s->file);
            s->file = fopen(s->path, "rb");
        }
        if (read_chunk(s, i))
        {
            s->chunk = i;
            pcsx_sleep_us(YIELD_US);
            return;
        }
    }
    restart(RESTART_READ, i);
}

/* SaveFuncs over the stream, as the core's buffer functions. A save fails on
   a write error, a seek or bytes past the state size; a load restarts the
   board instead (restart()). */
static void *stream_open(const char *name, const char *mode)
{
    struct stream *s = (struct stream *)name;

    s->pos = 0;
    s->write = mode[0] == 'w' || mode[1] == 'w';
    return s;
}

static bool stream_span(struct stream *s, bool write, uint32_t len)
{
    if (s->write == write && !s->failed && s->pos <= s->size && len <= s->size - s->pos)
        return true;
    s->failed = true;
    return false;
}

static int stream_read(void *file, void *buf, uint32_t len)
{
    struct stream *s = file;
    uint8_t *p = buf;

    for (uint32_t done = 0; done < len;)
    {
        /* The file has no bytes past the state size. */
        if (s->write || s->pos >= s->size)
            restart(RESTART_PAST, 0);
        size_t i = s->pos / CHUNK_BYTES, at = s->pos % CHUNK_BYTES;
        size_t n = chunk_bytes(s->size, i) - at;
        if (n > len - done)
            n = len - done;
        load_chunk(s, i);
        memcpy(p + done, s->buffer + at, n);
        done += n;
        s->pos += n;
    }
    return len;
}

static int stream_write(void *file, const void *buf, uint32_t len)
{
    struct stream *s = file;
    const uint8_t *p = buf;

    if (!stream_span(s, true, len))
        return -1;
    for (uint32_t done = 0; done < len;)
    {
        size_t n = len - done < CHUNK_BYTES ? len - done : CHUNK_BYTES;
        if (fwrite(p + done, 1, n, s->file) != n)
        {
            s->failed = true;
            return -1;
        }
        s->crc = esp_rom_crc32_le(s->crc, p + done, n);
        done += n;
        advance(s, n);
    }
    return len;
}

static long stream_seek(void *file, long offs, int whence)
{
    struct stream *s = file;

    if (s->write)
        s->failed = true;
    else if (whence == SEEK_CUR)
        s->pos += offs;
    else if (whence == SEEK_SET)
        s->pos = offs;
    else
        return -1;
    return s->failed ? -1 : (long)s->pos;
}

/* A save ends with zeros up to the state size. */
static void stream_close(void *file)
{
    struct stream *s = file;

    if (!s->write)
        return;
    if (s->pos > s->size)
        s->failed = true;
    else
    {
        while (!s->failed && s->pos < s->size)
        {
            size_t n = s->size - s->pos;
            stream_write(s, zeros, n < sizeof(zeros) ? n : sizeof(zeros));
        }
    }
}

/* The core's state code over the stream; its own functions are back on
   return. The core rejects a state only before it restores any of it
   (tools/tests/test_state_core.py). */
static esp_err_t core_state(struct stream *s, bool save)
{
    const struct PcsxSaveFuncs funcs = SaveFuncs;

    SaveFuncs = (struct PcsxSaveFuncs){stream_open, stream_read, stream_write, stream_seek,
            stream_close};
    s->failed = false;
    bool valid = save ? retro_serialize(s, s->size) : retro_unserialize(s, s->size);
    SaveFuncs = funcs;
    return valid && !s->failed ? ESP_OK : ESP_FAIL;
}

/* A load's first pass: the CRC of the whole state and of every chunk, and
   nothing after the state. */
static bool checksum(struct stream *s, uint32_t *crc)
{
    *crc = 0;
    for (size_t i = 0; i < chunk_count(s->size); i++)
    {
        size_t n = chunk_bytes(s->size, i);
        if (fread(s->buffer, 1, n, s->file) != n)
            return false;
        *crc = esp_rom_crc32_le(*crc, s->buffer, n);
        s->crcs[i] = esp_rom_crc32_le(0, s->buffer, n);
        pcsx_sleep_us(YIELD_US);
    }
    return fgetc(s->file) == EOF && !ferror(s->file);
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
    if (slot > PCSX_STATE_AUTO_SLOT)
        return ESP_ERR_INVALID_ARG;
    int n = slot == PCSX_STATE_AUTO_SLOT ? snprintf(path, capacity, "%s.auto", base_path)
            : slot ? snprintf(path, capacity, "%s%u", base_path, slot)
                   : snprintf(path, capacity, "%s", base_path);
    return n > 0 && (size_t)n < capacity ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

const char *pcsx_state_restarted(void)
{
    static const char *const reasons[] = {
        [RESTART_READ] = "a chunk was unreadable",
        [RESTART_PAST] = "a read past the state size",
    };
    uint32_t mark = restart_mark[0], reason = mark & 0xff;
    bool set = restart_mark[1] == ~mark && (mark & ~0xffu) == RESTART_MAGIC
            && reason >= RESTART_READ && reason <= RESTART_PAST;

    restart_mark[0] = restart_mark[1] = 0;
    return set ? reasons[reason] : NULL;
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

/* <state>.png for the state of checksum crc, in place only once complete:
   .tmp, then the old picture to .bak. Read as the state: the file, else
   its .bak. A picture that fails removes the old one, which names an older
   state. */
static void save_picture(const char *path, uint32_t crc, const uint8_t *rgb)
{
    char picture[PCSX_STATE_PATH_BYTES + 4], temp[PCSX_STATE_PATH_BYTES + 8];
    char backup[PCSX_STATE_PATH_BYTES + 8];
    /* rows, deflated rows, file */
    uint8_t *buffer = rgb ? heap_caps_malloc(2 * PCSX_PNG_RAW_BYTES + PCSX_PNG_FILE_MAX,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    bool valid = buffer != NULL;

    snprintf(picture, sizeof(picture), "%s.png", path);
    snprintf(temp, sizeof(temp), "%s.tmp", picture);
    snprintf(backup, sizeof(backup), "%s.bak", picture);
    if (valid)
    {
        uint8_t *raw = buffer, *deflated = buffer + PCSX_PNG_RAW_BYTES;
        uint8_t *out = deflated + PCSX_PNG_RAW_BYTES;

        pcsx_png_rows(rgb, raw);
        size_t deflated_size = pcsx_board_deflate(raw, PCSX_PNG_RAW_BYTES, deflated);
        size_t size = pcsx_png_encode(raw, deflated, deflated_size, crc, out);
        FILE *file = fopen(temp, "wb");
        valid = file && fwrite(out, 1, size, file) == size && fflush(file) == 0
                && fsync(fileno(file)) == 0;
        if (file && fclose(file) != 0)
            valid = false;
        heap_caps_free(buffer);
    }
    if (valid && exists(picture))
    {
        if (exists(backup) && remove(backup) != 0)
            valid = false;
        if (valid)
            valid = rename(picture, backup) == 0;
    }
    if (valid)
        valid = rename(temp, picture) == 0;
    remove(backup);
    if (valid)
        ESP_LOGI(TAG, "State picture saved: %s", picture);
    else
    {
        remove(temp);
        remove(picture);
        if (rgb)
            ESP_LOGW(TAG, "State picture not saved: %s", picture);
    }
}

esp_err_t pcsx_state_save(unsigned slot, const uint8_t *picture)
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
    log_memory();
    memcpy(header, magic, sizeof(magic));
    put32(header + 8, 1);
    put32(header + 12, size);
    put32(header + 16, name_size);
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    snprintf(backup, sizeof(backup), "%s.bak", path);

    /* The state goes straight into the temporary file; its CRC goes into
       the header last. */
    FILE *file = make_dirs(path) ? fopen(temp, "wb") : NULL;
    struct stream s = {.file = file, .size = size};
    bool valid = file && fwrite(header, 1, sizeof(header), file) == sizeof(header)
            && fwrite(game_path, 1, name_size, file) == name_size
            && core_state(&s, true) == ESP_OK;
    put32(header + 20, s.crc);
    valid = valid && fseek(file, 20, SEEK_SET) == 0 && fwrite(header + 20, 1, 4, file) == 4
            && fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (file && fclose(file) != 0)
        valid = false;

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
        /* The old picture stays with the old state until this one is in
           place: it names that state's checksum. */
        save_picture(path, s.crc, picture);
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
    struct stream s = {.file = file, .path = source, .size = size,
            .start = HEADER_BYTES + (long)name_size, .chunk = SIZE_MAX};
    result = valid ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
    if (valid)
    {
        log_memory();
        s.buffer = heap_caps_malloc(CHUNK_BYTES + chunk_count(size) * sizeof(*s.crcs),
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s.buffer)
            s.crcs = (uint32_t *)(s.buffer + CHUNK_BYTES);
    }
    /* First pass: the whole state is intact before the core restores any of
       it. Second: the core reads it from the file, chunk by checked chunk. */
    if (s.buffer)
    {
        uint32_t crc;
        result = checksum(&s, &crc) && crc == get32(header + 20) ? ESP_OK
                : ESP_ERR_INVALID_RESPONSE;
    }
    /* The memory card is not in the state. It is stored before the core
       restores anything: without that the game goes on as it was, and a
       restart during the restore loses no card change. */
    if (result == ESP_OK && pcsx_memcard_commit() != ESP_OK)
    {
        ESP_LOGW(TAG, "State not loaded: memory card save failed");
        result = PCSX_MEMCARD_NOT_SAVED;
    }
    if (result == ESP_OK)
        result = core_state(&s, false);
    heap_caps_free(s.buffer);
    if (s.file)
        fclose(s.file);
    if (result == ESP_OK)
        ESP_LOGI(TAG, "State loaded: %s", source);
    return result;
}
