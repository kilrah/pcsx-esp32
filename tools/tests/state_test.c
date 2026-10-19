/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_err.h"

#define STATE_BYTES 0x440000
static uint8_t core[STATE_BYTES];
static unsigned saves, loads, allocations, live, peak, yields;
static unsigned fail_alloc, fail_save, fail_load, fail_rename, rename_calls;
static bool fail_write, fail_sync;

void *heap_caps_malloc(size_t size, unsigned caps)
{
    assert(caps == 3 && size == STATE_BYTES);
    allocations++;
    if (fail_alloc == allocations)
        return NULL;
    void *p = malloc(size);
    if (p && ++live > peak)
        peak = live;
    return p;
}

void heap_caps_free(void *p)
{
    if (p)
    {
        assert(live);
        live--;
        free(p);
    }
}

void vTaskDelay(unsigned ticks) { assert(ticks == 1); yields++; }

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *p, uint32_t n)
{
    crc = ~crc;
    while (n--)
    {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

size_t retro_serialize_size(void) { return sizeof(core); }
bool retro_serialize(void *data, size_t size)
{
    assert(size == sizeof(core));
    saves++;
    if (fail_save == saves)
        return false;
    memcpy(data, core, size);
    return true;
}

/* A rejected state leaves the guest state unchanged. */
bool retro_unserialize(const void *data, size_t size)
{
    assert(size == sizeof(core));
    if (fail_load == ++loads)
        return false;
    memcpy(core, data, size);
    return true;
}

static size_t test_write(const void *p, size_t size, size_t count, FILE *f)
{
    if (fail_write)
    {
        errno = ENOSPC;
        return 0;
    }
    return fwrite(p, size, count, f);
}

static int test_sync(int fd)
{
    return fail_sync ? -1 : fsync(fd);
}

static int test_rename(const char *a, const char *b)
{
    if (++rename_calls == fail_rename)
        return -1;
    /* FAT refuses an existing destination. */
    struct stat st;
    if (stat(b, &st) == 0)
    {
        errno = EEXIST;
        return -1;
    }
    return rename(a, b);
}

static int test_mkdir(const char *path, mode_t mode)
{
    /* FAT rejects mkdir on the mounted root with EINVAL. */
    if (path[0] == '/' && !strchr(path + 1, '/'))
    {
        errno = EINVAL;
        return -1;
    }
    return mkdir(path, mode);
}

#define fwrite test_write
#define fsync test_sync
#define rename test_rename
#define mkdir test_mkdir
#include "pcsx_state.c"
#undef fwrite
#undef fsync
#undef rename
#undef mkdir
#include "board_path.h"

/* A load takes one buffer and does not serialize the running state. */
static void load_fill(unsigned slot, uint8_t fill)
{
    unsigned before = allocations, saved = saves;

    memset(core, 0xab, sizeof(core));
    peak = 0;
    assert(pcsx_state_load(slot) == ESP_OK);
    for (unsigned i = 0; i < sizeof(core); i++)
        assert(core[i] == fill);
    assert(!live && peak == 1 && allocations == before + 1 && saves == saved);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    char path[PCSX_STATE_PATH_BYTES], bak[PCSX_STATE_PATH_BYTES + 4];
    assert(pcsx_board_state_path("/sdcard/roms/MR/MR.cue", path, sizeof(path)) == ESP_OK);
    assert(!strcmp(path, "/sdcard/states/ps1/MR/MR.state"));
    assert(pcsx_board_state_path("/sdcard/roms/GT2.CUE", path, sizeof(path)) == ESP_OK);
    assert(!strcmp(path, "/sdcard/states/ps1/GT2.state"));
    assert(pcsx_board_state_path("/sdcard/roms/../bad.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/sdcard/roms/x//bad.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/sdcard/roms/bad.bin", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/host/game.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/sdcard/roms/a.cue", path, 5) != ESP_OK);

    snprintf(path, sizeof(path), "%s/states/MR/MR.state", argv[1]);
    snprintf(bak, sizeof(bak), "%s.bak", path);
    assert(pcsx_state_save(0) == ESP_ERR_NOT_SUPPORTED);
    assert(pcsx_state_init("/sdcard/roms/MR/MR.cue", path) == ESP_OK);
    assert(pcsx_state_save(10) == ESP_ERR_INVALID_ARG);
    assert(pcsx_state_load(0) == ESP_ERR_NOT_FOUND);
    memset(core, 0x12, sizeof(core));
    assert(pcsx_state_save(0) == ESP_OK && !live);
    load_fill(0, 0x12);
    memset(core, 0x34, sizeof(core));
    assert(pcsx_state_save(9) == ESP_OK && !live);
    load_fill(9, 0x34);
    load_fill(0, 0x12);

    /* I/O failures keep the old slot. */
    memset(core, 0x56, sizeof(core));
    fail_write = true;
    assert(pcsx_state_save(0) != ESP_OK && !live);
    fail_write = false;
    load_fill(0, 0x12);
    fail_sync = true;
    assert(pcsx_state_save(0) != ESP_OK && !live);
    fail_sync = false;
    load_fill(0, 0x12);
    for (unsigned step = 1; step <= 2; step++)
    {
        fail_rename = rename_calls + step;
        assert(pcsx_state_save(0) != ESP_OK && !live);
        fail_rename = 0;
        load_fill(0, 0x12);
    }
    assert(rename(path, bak) == 0);
    load_fill(0, 0x12);
    memset(core, 0x78, sizeof(core));
    assert(pcsx_state_save(0) == ESP_OK && !exists(bak));
    load_fill(0, 0x78);

    unsigned before = loads;
    assert(pcsx_state_init("/sdcard/roms/other.cue", path) == ESP_OK);
    assert(pcsx_state_load(0) == ESP_ERR_INVALID_RESPONSE && loads == before);
    assert(pcsx_state_init("/sdcard/roms/MR/MR.cue", path) == ESP_OK);
    FILE *f = fopen(path, "r+b");
    assert(f && fseek(f, -1, SEEK_END) == 0);
    fputc(0xff, f);
    assert(fclose(f) == 0);
    assert(pcsx_state_load(0) == ESP_ERR_INVALID_RESPONSE && loads == before && !live);
    assert(pcsx_state_save(0) == ESP_OK);
    f = fopen(path, "ab");
    assert(f);
    fputc(0, f);
    fclose(f);
    assert(pcsx_state_load(0) == ESP_ERR_INVALID_RESPONSE && loads == before && !live);
    assert(pcsx_state_save(0) == ESP_OK);
    assert(truncate(path, 30) == 0);
    assert(pcsx_state_load(0) == ESP_ERR_INVALID_RESPONSE && loads == before && !live);
    assert(pcsx_state_save(0) == ESP_OK);

    fail_alloc = allocations + 1;
    assert(pcsx_state_save(0) == ESP_ERR_NO_MEM && !live);
    fail_alloc = allocations + 1;
    assert(pcsx_state_load(0) == ESP_ERR_NO_MEM && loads == before && !live);
    fail_alloc = 0;
    fail_save = saves + 1;
    assert(pcsx_state_save(0) == ESP_FAIL && !live);
    fail_save = 0;
    /* The core rejects the state: the running game stays as it was. */
    memset(core, 0x9a, sizeof(core));
    fail_load = loads + 1;
    assert(pcsx_state_load(0) == ESP_FAIL && loads == before + 1 && !live);
    for (unsigned i = 0; i < sizeof(core); i++)
        assert(core[i] == 0x9a);
    load_fill(0, 0x78);
    assert(yields > 100);
    puts("state files OK");
    return 0;
}
