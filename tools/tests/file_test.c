/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* p4_nano_file.c on host files; P4_NANO_FILE_ROOT is a temporary folder. */

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "p4_nano_console.h"
#include "pcsx_control.h"

/* The frontend holds the game when hold_ok; data goes out only while held.
   shrink cuts the file to that size when the hold is given. */
static bool hold_ok = true, held;
static long shrink = -1;
static const char *shrink_name;
static unsigned holds, releases;

/* Console output; base64 calls record their bytes and print "FD <size>". */
static char *out;
static size_t out_size;
static uint8_t *data;
static size_t data_size;

static void append(const char *text)
{
    size_t n = strlen(text);

    out = realloc(out, out_size + n + 1);
    memcpy(out + out_size, text, n + 1);
    out_size += n;
}

int p4_nano_console_printf(const char *format, ...)
{
    char text[600];
    va_list args;

    va_start(args, format);
    int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    assert(n > 0 && (size_t)n < sizeof(text));
    append(text);
    return n;
}

static const uint8_t *running_data, *running_out;
static size_t running_size;

void p4_nano_console_base64(const char *tag, const uint8_t *bytes, size_t size)
{
    char text[64];

    assert(!strcmp(tag, "FD") && held);
    /* Never the buffers of the chunk being deflated. */
    assert(!running_data || bytes + size <= running_data || bytes >= running_data + running_size);
    assert(!running_out || bytes + size <= running_out || bytes >= running_out + running_size);
    data = realloc(data, data_size + size);
    memcpy(data + data_size, bytes, size);
    data_size += size;
    snprintf(text, sizeof(text), "FD %zu\n", size);
    append(text);
}

bool pcsx_control_hold(uint32_t timeout_ms)
{
    assert(!held && timeout_ms);
    holds++;
    held = hold_ok;
    if (held && shrink >= 0)
        assert(!truncate(shrink_name, shrink));
    return hold_ok;
}

void pcsx_control_release(void)
{
    assert(held);
    held = false;
    releases++;
}

/* Buffers: the largest one asked for, and a size that fails. */
static size_t largest, fail_size;

void *heap_caps_malloc(size_t size, unsigned caps)
{
    largest = size > largest ? size : largest;
    return size == fail_size ? NULL : malloc(size);
}

/* Halves full chunks, as if deflated; shorter ones stay as they are. A run
   lasts until its wait; runs and waits pair up. */
static struct p4_nano_deflater
{
    int unused;
} deflater;
static bool no_deflater;
static unsigned deflates, deflaters;
static size_t result;

struct p4_nano_deflater *p4_nano_deflater_start(void)
{
    assert(!deflaters);
    deflaters += !no_deflater;
    return no_deflater ? NULL : &deflater;
}

void p4_nano_deflater_run(struct p4_nano_deflater *d, const uint8_t *bytes, size_t size,
        uint8_t *out)
{
    assert(d == &deflater && deflaters && !running_data);
    deflates++;
    running_data = bytes;
    running_out = out;
    running_size = size;
    result = 0;
    if (size == 65536)
    {
        memcpy(out, bytes, size / 2);
        result = size / 2;
    }
}

size_t p4_nano_deflater_wait(struct p4_nano_deflater *d)
{
    assert(d == &deflater && running_data);
    running_data = running_out = NULL;
    return result;
}

void p4_nano_deflater_stop(struct p4_nano_deflater *d)
{
    assert(!d || (d == &deflater && deflaters && !running_data));
    deflaters -= d != NULL;
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *bytes, uint32_t size)
{
    crc = ~crc;
    while (size--)
    {
        crc ^= *bytes++;
        for (int bit = 0; bit < 8; bit++)
            crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

#include "p4_nano_file.c"

static void reset(void)
{
    free(out);
    free(data);
    out = NULL;
    data = NULL;
    out_size = data_size = 0;
    append("");
    holds = releases = deflates = 0;
    largest = 0;
    assert(!deflaters && !running_data);
}

static void write_file(const char *name, const uint8_t *bytes, size_t size)
{
    char full[PATH_BYTES];
    FILE *file;

    snprintf(full, sizeof(full), "%s/%s", P4_NANO_FILE_ROOT, name);
    file = fopen(full, "wb");
    assert(file && fwrite(bytes, 1, size, file) == size && !fclose(file));
}

static void make_dir(const char *name)
{
    char full[PATH_BYTES];

    snprintf(full, sizeof(full), "%s/%s", P4_NANO_FILE_ROOT, name);
    assert(!mkdir(full, 0755));
}

static bool has(const char *text)
{
    return strstr(out, text) != NULL;
}

int main(void)
{
    static uint8_t state[150000];
    char line[PATH_BYTES + 64];

    for (size_t i = 0; i < sizeof(state); i++)
        state[i] = (uint8_t)(i * 2654435761u >> 13);
    make_dir("states");
    make_dir("states/ps1");
    make_dir("states/ps1/Game A");
    write_file("states/ps1/Game A/Game A.state1", state, sizeof(state));
    write_file("empty.bin", state, 0);

    /* ls: entries with sizes, folders with a slash; no game stop. */
    reset();
    p4_nano_file_command("ls");
    snprintf(line, sizeof(line), "FILE_LS path=%s\n", P4_NANO_FILE_ROOT);
    assert(has(line) && has("FL - states/\n") && has("FL 0 empty.bin\n"));
    assert(has("FILE_LS_END count=2\n") && !holds);
    reset();
    p4_nano_file_command("ls states/ps1/Game A");
    assert(has("FL 150000 Game A.state1\n") && has("FILE_LS_END count=1\n"));

    /* raw get: three chunks with their CRCs, then the whole CRC, while the
       game is held. */
    reset();
    p4_nano_file_command("raw get states/ps1/Game A/Game A.state1");
    snprintf(line, sizeof(line), "FILE_BEGIN size=150000 chunk=65536 chunks=3 path=%s/%s\n",
            P4_NANO_FILE_ROOT, "states/ps1/Game A/Game A.state1");
    assert(has(line) && data_size == sizeof(state) && !memcmp(data, state, sizeof(state)));
    for (unsigned i = 0; i < 3; i++)
    {
        uint32_t offset = i * 65536, size = i < 2 ? 65536 : sizeof(state) - 131072;
        snprintf(line, sizeof(line), "FILE_CHUNK index=%u offset=%u size=%u crc=%08x\nFD %u\n",
                i, (unsigned)offset, (unsigned)size,
                (unsigned)esp_rom_crc32_le(0, state + offset, size), (unsigned)size);
        assert(has(line));
    }
    snprintf(line, sizeof(line), "FILE_END crc=%08x\n",
            (unsigned)esp_rom_crc32_le(0, state, sizeof(state)));
    assert(has(line) && holds == 1 && releases == 1 && !held && !deflates);
    assert(strstr(out, "FILE_BEGIN") < strstr(out, "FILE_END"));
    /* As is, one 64 KiB buffer. */
    assert(largest == 65536);

    /* get: chunks that get smaller go deflated, with the size and CRC of the
       data as read; the last chunk stays as it is. Two chunks and their
       deflated copies. */
    reset();
    p4_nano_file_command("get states/ps1/Game A/Game A.state1");
    for (unsigned i = 0; i < 2; i++)
    {
        snprintf(line, sizeof(line), "FILE_CHUNK index=%u offset=%u size=65536 crc=%08x "
                "deflate=32768\nFD 32768\n", i, i * 65536,
                (unsigned)esp_rom_crc32_le(0, state + i * 65536, 65536));
        assert(has(line));
    }
    snprintf(line, sizeof(line), "FILE_CHUNK index=2 offset=131072 size=18928 crc=%08x\nFD 18928\n",
            (unsigned)esp_rom_crc32_le(0, state + 131072, 18928));
    assert(has(line) && deflates == 3);
    assert(data_size == 32768 + 32768 + 18928 && !memcmp(data, state, 32768)
            && !memcmp(data + 32768, state + 65536, 32768)
            && !memcmp(data + 65536, state + 131072, 18928));
    snprintf(line, sizeof(line), "FILE_END crc=%08x\n",
            (unsigned)esp_rom_crc32_le(0, state, sizeof(state)));
    assert(has(line) && holds == 1 && releases == 1 && largest == 4 * 65536);

    /* Absolute path; chunks 1 and 2 only; no whole CRC. */
    reset();
    snprintf(line, sizeof(line), "raw part 1 2 %s/states/ps1/Game A/Game A.state1",
            P4_NANO_FILE_ROOT);
    p4_nano_file_command(line);
    assert(has("FILE_CHUNK index=1 offset=65536 ") && has("FILE_CHUNK index=2 offset=131072 "));
    assert(!has("index=0 ") && has("FILE_END\n") && !has("FILE_END crc"));
    assert(data_size == sizeof(state) - 65536 && !memcmp(data, state + 65536, data_size));
    assert(!has("deflate=") && !deflates);
    reset();
    p4_nano_file_command("part 1 1 states/ps1/Game A/Game A.state1");
    assert(has(" size=65536 ") && has(" deflate=32768\n") && !has("index=2 "));
    assert(data_size == 32768 && !memcmp(data, state + 65536, 32768) && deflates == 1);

    /* Without a deflater, or without memory for deflating, the chunks go as
       is from one 64 KiB buffer; the deflater is stopped (reset checks). */
    no_deflater = true;
    reset();
    p4_nano_file_command("get states/ps1/Game A/Game A.state1");
    assert(!has("deflate=") && has("FILE_END crc=") && data_size == sizeof(state));
    assert(largest == 65536);
    no_deflater = false;
    fail_size = 4 * 65536;
    reset();
    p4_nano_file_command("get states/ps1/Game A/Game A.state1");
    assert(!has("deflate=") && has("FILE_END crc=") && data_size == sizeof(state) && !deflates);
    fail_size = 0;

    /* A read that fails ends the transfer after the chunks before it, which
       were read ahead; the file shrinks once the game is held. */
    char shrunk[PATH_BYTES];
    snprintf(shrunk, sizeof(shrunk), "%s/shrink.bin", P4_NANO_FILE_ROOT);
    shrink_name = shrunk;
    shrink = 70000;
    for (unsigned raw = 0; raw < 2; raw++)
    {
        write_file("shrink.bin", state, sizeof(state));
        reset();
        p4_nano_file_command(raw ? "raw get shrink.bin" : "get shrink.bin");
        assert(has("FILE_BEGIN size=150000 ") && has("FILE_CHUNK index=0 ") && !has("index=1 "));
        assert(has(raw ? "FD 65536\nFILE_ERROR read\n" : "FD 32768\nFILE_ERROR read\n"));
        assert(!has("FILE_END") && releases == 1);
    }
    shrink = -1;

    /* An empty file has no chunks. */
    reset();
    p4_nano_file_command("get empty.bin");
    assert(has("FILE_BEGIN size=0 chunk=65536 chunks=0 ") && has("FILE_END crc=00000000\n"));
    assert(holds == 1 && releases == 1);

    /* Refused when the hold is not given (busy, in a measured range or in
       time): nothing sent, nothing to release. */
    hold_ok = false;
    reset();
    p4_nano_file_command("get empty.bin");
    assert(!strcmp(out, "FILE_ERROR busy\n") && holds == 1 && !releases);
    hold_ok = true;

    /* Paths stay under the root. */
    const char *const bad[] = {
        "get /etc/passwd", "get ../x", "get states/../../x", "ls ..", "get /..",
        "part 0 1 /etc/passwd",
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        reset();
        p4_nano_file_command(bad[i]);
        assert(!strcmp(out, "FILE_ERROR path\n"));
    }
    reset();
    snprintf(line, sizeof(line), "get %sx/empty.bin", P4_NANO_FILE_ROOT);
    p4_nano_file_command(line);
    assert(!strcmp(out, "FILE_ERROR path\n"));

    /* Missing files, folders, chunk ranges and usage. */
    const char *const errors[][2] = {
        {"get nothing", "FILE_ERROR not found\n"},
        {"get states", "FILE_ERROR not found\n"},
        {"ls nothing", "FILE_ERROR not found\n"},
        {"part 3 1 states/ps1/Game A/Game A.state1", "FILE_ERROR chunk\n"},
        {"part 2 2 states/ps1/Game A/Game A.state1", "FILE_ERROR chunk\n"},
    };
    for (unsigned i = 0; i < sizeof(errors) / sizeof(errors[0]); i++)
    {
        reset();
        p4_nano_file_command(errors[i][0]);
        assert(!strcmp(out, errors[i][1]));
    }
    const char *const usage[] = {"", "get", "get ", "part 0 0 empty.bin", "part 1 empty.bin",
            "put x", "lsx", "raw ", "raw ls", "raw ls states", "raw get ", "rawget empty.bin"};
    for (unsigned i = 0; i < sizeof(usage) / sizeof(usage[0]); i++)
    {
        reset();
        p4_nano_file_command(usage[i]);
        assert(!strncmp(out, "FILE_ERROR use ", 15));
    }
    assert(!holds && !releases);
    reset();
    free(out);
    puts("file OK");
    return 0;
}
