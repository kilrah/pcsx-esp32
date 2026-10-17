/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_nano_console.h"
#include "p4_nano_deflate.h"
#include "p4_nano_file.h"
#include "pcsx_control.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_rom_crc.h"

#ifndef P4_NANO_FILE_ROOT
#define P4_NANO_FILE_ROOT "/sdcard"
#endif
#define CHUNK_BYTES (64 * 1024)
#define PATH_BYTES 256
/* A stop waits for the frame in progress. */
#define STOP_WAIT_MS 2000

/* Only the console task runs these commands. */
static char path[PATH_BYTES], entry[PATH_BYTES + 64];

static void error(const char *reason)
{
    p4_nano_console_printf("FILE_ERROR %s\n", reason);
}

/* name is absolute under the root or relative to it, without "..". */
static bool full_path(const char *name)
{
    size_t root = strlen(P4_NANO_FILE_ROOT);
    const char *rest = name;

    if (name[0] == '/')
    {
        if (strncmp(name, P4_NANO_FILE_ROOT, root) || (name[root] && name[root] != '/'))
            return false;
        rest = name + root;
    }
    while (*rest == '/')
        rest++;
    for (const char *p = rest; *p; p++)
        if ((p == rest || p[-1] == '/') && p[0] == '.' && p[1] == '.'
                && (!p[2] || p[2] == '/'))
            return false;
    int n = snprintf(path, sizeof(path), "%s%s%s", P4_NANO_FILE_ROOT, *rest ? "/" : "", rest);
    return n > 0 && (size_t)n < sizeof(path);
}

/* FILE_LS, one "FL SIZE NAME" or "FL - NAME/" line per entry, FILE_LS_END. */
static void list(const char *name)
{
    struct stat info;
    unsigned count = 0;
    DIR *dir;

    if (!full_path(name))
    {
        error("path");
        return;
    }
    dir = opendir(path);
    if (!dir)
    {
        error("not found");
        return;
    }
    p4_nano_console_printf("FILE_LS path=%s\n", path);
    for (struct dirent *e; (e = readdir(dir));)
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        int n = snprintf(entry, sizeof(entry), "%s/%s", path, e->d_name);
        if (n < 0 || (size_t)n >= sizeof(entry) || stat(entry, &info))
            continue;
        if (S_ISDIR(info.st_mode))
            p4_nano_console_printf("FL - %s/\n", e->d_name);
        else
            p4_nano_console_printf("FL %ld %s\n", (long)info.st_size, e->d_name);
        count++;
    }
    closedir(dir);
    p4_nano_console_printf("FILE_LS_END count=%u\n", count);
}

/* A chunk as read, and its deflated copy. */
struct chunk
{
    uint8_t *data, *packed;
    uint32_t index, size;
};

/* Reads chunk index of the file; the deflater, if any, starts on it. */
static bool read_chunk(FILE *file, uint32_t file_size, uint32_t index, struct chunk *c,
        struct p4_nano_deflater *deflater)
{
    uint32_t offset = index * CHUNK_BYTES;

    c->index = index;
    c->size = file_size - offset < CHUNK_BYTES ? file_size - offset : CHUNK_BYTES;
    if (fseek(file, offset, SEEK_SET) || fread(c->data, 1, c->size, file) != c->size)
        return false;
    if (deflater)
        p4_nano_deflater_run(deflater, c->data, c->size, c->packed);
    return true;
}

/* FILE_BEGIN, then per chunk FILE_CHUNK and its base64 "FD" lines, then
   FILE_END with the CRC32 of the whole file when all chunks were sent. With
   deflate, a chunk that gets smaller is sent deflated and its FILE_CHUNK
   line ends with "deflate=" and the deflated size. */
static void send(uint32_t first, uint32_t count, bool whole, bool deflate)
{
    struct stat info;
    struct p4_nano_deflater *deflater;
    bool ok;
    uint32_t crc = 0;
    FILE *file;
    uint8_t *buffer;

    if (stat(path, &info) || !S_ISREG(info.st_mode))
    {
        error("not found");
        return;
    }
    uint32_t size = info.st_size, chunks = (size + CHUNK_BYTES - 1) / CHUNK_BYTES;
    if (whole)
    {
        first = 0;
        count = chunks;
    }
    else if (first >= chunks || count > chunks - first)
    {
        error("chunk");
        return;
    }
    /* Deflating takes two chunks and their deflated copies; without the
       memory or a deflater the chunks go as is, one at a time. */
    deflater = deflate ? p4_nano_deflater_start() : NULL;
    buffer = deflater ? heap_caps_malloc(4 * CHUNK_BYTES, MALLOC_CAP_SPIRAM) : NULL;
    if (!buffer)
    {
        p4_nano_deflater_stop(deflater);
        deflater = NULL;
        buffer = heap_caps_malloc(CHUNK_BYTES, MALLOC_CAP_SPIRAM);
    }
    if (!buffer)
    {
        error("memory");
        return;
    }
    struct chunk two[2] = {{.data = buffer}};
    if (deflater)
    {
        two[0].packed = buffer + CHUNK_BYTES;
        two[1].data = buffer + 2 * CHUNK_BYTES;
        two[1].packed = buffer + 3 * CHUNK_BYTES;
    }
    /* The SD card also holds the disc image: the game and state requests
       wait between frames until the transfer ends, then go on as requested. */
    if (!pcsx_control_hold(STOP_WAIT_MS))
    {
        free(buffer);
        p4_nano_deflater_stop(deflater);
        error("busy");
        return;
    }
    file = fopen(path, "rb");
    if (!file)
        error("open");
    else
    {
        p4_nano_console_printf("FILE_BEGIN size=%"PRIu32" chunk=%u chunks=%"PRIu32" path=%s\n",
                size, CHUNK_BYTES, chunks, path);
        /* Start the next compression before sending this chunk. */
        ok = !deflater || !count || read_chunk(file, size, first, &two[0], deflater);
        for (uint32_t i = 0; i < count && ok; i++)
        {
            struct chunk *c = &two[deflater ? i & 1 : 0];
            size_t z = 0;
            char extra[24] = "";

            if (deflater)
            {
                z = p4_nano_deflater_wait(deflater);
                ok = i + 1 == count || read_chunk(file, size, first + i + 1, &two[(i + 1) & 1],
                        deflater);
            }
            else if (!read_chunk(file, size, first + i, c, NULL))
            {
                ok = false;
                break;
            }
            crc = esp_rom_crc32_le(crc, c->data, c->size);
            if (z)
                snprintf(extra, sizeof(extra), " deflate=%zu", z);
            p4_nano_console_printf("FILE_CHUNK index=%"PRIu32" offset=%"PRIu32" size=%"PRIu32
                    " crc=%08"PRIx32"%s\n", c->index, c->index * CHUNK_BYTES, c->size,
                    esp_rom_crc32_le(0, c->data, c->size), extra);
            p4_nano_console_base64("FD", z ? c->packed : c->data, z ? z : c->size);
        }
        if (!ok)
            error("read");
        else if (whole)
            p4_nano_console_printf("FILE_END crc=%08"PRIx32"\n", crc);
        else
            p4_nano_console_printf("FILE_END\n");
        fclose(file);
    }
    free(buffer);
    p4_nano_deflater_stop(deflater);
    pcsx_control_release();
}

/* Reads a decimal number that ends at a space. */
static bool parse_count(const char **text, uint32_t *value)
{
    char *end;
    unsigned long n;

    if (**text < '0' || **text > '9')
        return false;
    n = strtoul(*text, &end, 10);
    if (*end != ' ' || n > UINT32_MAX)
        return false;
    *value = n;
    *text = end + 1;
    return true;
}

void p4_nano_file_command(const char *args)
{
    bool deflate = strncmp(args, "raw ", 4);
    uint32_t first, count;

    if (!deflate)
        args += 4;
    if (deflate && !strcmp(args, "ls"))
        list("");
    else if (deflate && !strncmp(args, "ls ", 3))
        list(args + 3);
    else if (!strncmp(args, "get ", 4) && args[4])
    {
        if (full_path(args + 4))
            send(0, 0, true, deflate);
        else
            error("path");
    }
    else if (!strncmp(args, "part ", 5) && (args += 5, parse_count(&args, &first))
            && parse_count(&args, &count) && count && *args)
    {
        if (full_path(args))
            send(first, count, false, deflate);
        else
            error("path");
    }
    else
        error("use file ls [DIR], file [raw] get PATH or file [raw] part FIRST COUNT PATH");
}
