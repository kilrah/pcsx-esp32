/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* pcsx_png.c on the miniz of libchdr, built with TDEFL_LESS_MEMORY as in
   the ROM. */

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "miniz.h"
#include "pcsx_png.h"

static uint8_t rgb[PCSX_PNG_RGB_BYTES], raw[PCSX_PNG_RAW_BYTES];
static uint8_t file[PCSX_PNG_FILE_MAX + 64];
static void *inflater;

/* From a copy of exactly size bytes, so reads past it are caught */
static bool decode(const uint8_t *data, size_t size, uint32_t *crc)
{
    uint8_t *copy = malloc(size ? size : 1);

    assert(copy);
    memcpy(copy, data, size);
    bool ok = pcsx_png_decode(copy, size, raw, inflater, crc);
    free(copy);
    return ok;
}

static void same_picture(void)
{
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        assert(!memcmp(raw + y * PCSX_PNG_ROW_BYTES + 1, rgb + y * PCSX_PNG_WIDTH * 3,
                PCSX_PNG_WIDTH * 3));
}

/* Files put together chunk by chunk */
static uint8_t built[2 * PCSX_PNG_FILE_MAX];
static size_t built_size;

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static void start(void)
{
    memcpy(built, "\x89PNG\r\n\x1a\n", 8);
    built_size = 8;
}

static void add(const char *type, const void *data, size_t length)
{
    uint8_t *p = built + built_size;

    put32(p, length);
    memcpy(p + 4, type, 4);
    memcpy(p + 8, data, length);
    put32(p + 8 + length, (uint32_t)mz_crc32(0, p + 4, 4 + length));
    built_size += 12 + length;
}

static const uint8_t ihdr[13] = {0, 0, 0, 160, 0, 0, 0, 120, 8, 2, 0, 0, 0};
static const char tag[] = "pcsx-state\0" "0123abcd";

static uint8_t rows[PCSX_PNG_RAW_BYTES + 4096], stream[PCSX_PNG_FILE_MAX * 2];

/* A zlib stream of the first count bytes of rows */
static size_t zlib(size_t count)
{
    mz_ulong n = sizeof(stream);

    assert(mz_compress2(stream, &n, rows, count, 6) == MZ_OK);
    return n;
}

/* The usual file around a zlib stream */
static void usual(const uint8_t *data, size_t size)
{
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", data, size);
    add("IEND", NULL, 0);
}

static void rejected(const char *what)
{
    uint32_t crc;

    if (decode(built, built_size, &crc))
    {
        printf("accepted: %s\n", what);
        exit(1);
    }
}

static void accepted(const char *what)
{
    uint32_t crc = 0;

    if (!decode(built, built_size, &crc) || crc != 0x0123abcd)
    {
        printf("rejected: %s\n", what);
        exit(1);
    }
}

/* The rows as the board's deflater gives them: raw deflate, or 0 */
static uint8_t deflated[PCSX_PNG_RAW_BYTES];

static size_t deflate_rows(void)
{
    return tdefl_compress_mem_to_mem(deflated, sizeof(deflated), raw, PCSX_PNG_RAW_BYTES,
            TDEFL_GREEDY_PARSING_FLAG | 6);
}

static void round_trip(void)
{
    uint32_t crc;

    /* Noise, then flat colour: worst and best case for deflate */
    srand(5);
    for (size_t i = 0; i < sizeof(rgb); i++)
        rgb[i] = rand();
    for (int fill = 0; fill < 2; fill++)
    {
        /* Deflated, not deflated, deflated too large for the file */
        for (int form = 0; form < 3; form++)
        {
            pcsx_png_rows(rgb, raw);
            size_t n = form == 0 ? deflate_rows() : form == 1 ? 0 : PCSX_PNG_FILE_MAX;
            assert(form || n || !fill);
            size_t size = pcsx_png_encode(raw, deflated, n, 0xdeadbeef, file);
            assert(size > 0 && size <= PCSX_PNG_FILE_MAX);
            /* Without deflated rows they are stored. */
            if (!n || n == PCSX_PNG_FILE_MAX)
                assert(size == 8 + 25 + 31 + 12 + 2 + 5 + PCSX_PNG_RAW_BYTES + 4 + 12);
            else
                assert(size == 8 + 25 + 31 + 12 + 2 + n + 4 + 12 && (!fill || size < 2000));
            memset(raw, 0x55, sizeof(raw));
            assert(decode(file, size, &crc) && crc == 0xdeadbeef);
            same_picture();
            /* Every cut of the file is rejected. */
            for (size_t cut = 0; cut < size; cut += cut < 64 ? 1 : 997)
                assert(!decode(file, cut, &crc));
            /* So is any extra byte. */
            file[size] = 0;
            assert(!decode(file, size + 1, &crc));
        }
        memset(rgb, 0x3c, sizeof(rgb));
    }
    /* The tag holds the checksum in lower-case hex. */
    size_t size = pcsx_png_encode(raw, NULL, 0, 0x0a1b2c3d, file);
    assert(!memcmp(file + 8 + 25 + 8, "pcsx-state\0" "0a1b2c3d", 19));
    assert(decode(file, size, &crc) && crc == 0x0a1b2c3d);
}

static void chunks(void)
{
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        rows[y * PCSX_PNG_ROW_BYTES] = 0;
    size_t z = zlib(PCSX_PNG_RAW_BYTES);

    usual(stream, z);
    accepted("usual");
    built[3]++;
    rejected("signature");
    usual(stream, z);
    built[built_size - 13] ^= 1;
    rejected("IDAT CRC");
    usual(stream, z);
    built[8 + 25 + 31 + 12 + z + 8] ^= 1;
    rejected("IEND CRC");

    /* Lengths past the end */
    usual(stream, z);
    put32(built + 8, 0xffffffff);
    rejected("huge length");
    usual(stream, z);
    put32(built + 8 + 25 + 31, z + 13);
    rejected("IDAT length past IEND");
    /* The last chunk one byte longer than the file */
    usual(stream, z);
    put32(built + built_size - 12, 1);
    rejected("IEND length past the end");

    /* IHDR first and once, with our form */
    start();
    add("tEXt", tag, sizeof(tag) - 1);
    add("IHDR", ihdr, 13);
    add("IDAT", stream, z);
    add("IEND", NULL, 0);
    rejected("IHDR second");
    start();
    add("IHDR", ihdr, 13);
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", stream, z);
    add("IEND", NULL, 0);
    rejected("two IHDR");
    for (int i = 0; i < 13; i++)
    {
        uint8_t other[13];

        memcpy(other, ihdr, 13);
        other[i] ^= 0x10;
        start();
        add("IHDR", other, 13);
        add("tEXt", tag, sizeof(tag) - 1);
        add("IDAT", stream, z);
        add("IEND", NULL, 0);
        rejected("IHDR field");
    }
    start();
    add("IHDR", ihdr, 12);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", stream, z);
    add("IEND", NULL, 0);
    rejected("short IHDR");

    /* The tag: once, exact length, lower-case hex */
    start();
    add("IHDR", ihdr, 13);
    add("IDAT", stream, z);
    add("IEND", NULL, 0);
    rejected("no tag");
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", stream, z);
    add("IEND", NULL, 0);
    rejected("two tags");
    const char *bad[] = {"pcsx-state\0" "0123ABCD", "pcsx-state\0" "0123abc ",
        "pcsx-state\0" "0123abc", "pcsx-state\0" "0123abcd0", "pcsx-state\0" "0123abcg"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
    {
        start();
        add("IHDR", ihdr, 13);
        add("tEXt", bad[i], 11 + strlen(bad[i] + 11));
        add("IDAT", stream, z);
        add("IEND", NULL, 0);
        rejected("tag value");
    }
    /* Other text, ancillary chunks and a tag after the data are fine. */
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", "Comment\0x", 9);
    add("tIME", "\x07\xea\x0a\x1a\0\0\0", 7);
    add("IDAT", stream, z);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IEND", NULL, 0);
    accepted("ancillary chunks");
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("PLTE", "\0\0\0", 3);
    add("IDAT", stream, z);
    add("IEND", NULL, 0);
    rejected("PLTE");

    /* IDAT chunks follow each other. */
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", stream, 1);
    add("IDAT", stream + 1, 0);
    add("IDAT", stream + 1, z - 1);
    add("IEND", NULL, 0);
    accepted("split IDAT");
    start();
    add("IHDR", ihdr, 13);
    add("IDAT", stream, 1);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", stream + 1, z - 1);
    add("IEND", NULL, 0);
    rejected("IDAT apart");
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IEND", NULL, 0);
    rejected("no IDAT");
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", NULL, 0);
    add("IEND", NULL, 0);
    rejected("empty IDAT");

    /* IEND empty and last */
    start();
    add("IHDR", ihdr, 13);
    add("tEXt", tag, sizeof(tag) - 1);
    add("IDAT", stream, z);
    add("IEND", "x", 1);
    rejected("IEND data");
    usual(stream, z);
    add("tIME", "\x07\xea\x0a\x1a\0\0\0", 7);
    rejected("chunk after IEND");
    usual(stream, z);
    built_size -= 12;
    rejected("no IEND");

    /* The stream */
    stream[z - 1] ^= 1;
    usual(stream, z);
    rejected("Adler-32");
    stream[z - 1] ^= 1;
    usual(stream, z + 1);
    rejected("bytes after the stream");
    uint8_t header = stream[1];
    stream[1] = (header & 0xc0) | 0x20;
    stream[1] |= (31 - (stream[0] << 8 | stream[1]) % 31) % 31;
    usual(stream, z);
    rejected("preset dictionary");
    stream[1] = header + 1;
    usual(stream, z);
    rejected("header check");
    stream[1] = header;
    z = zlib(PCSX_PNG_RAW_BYTES - 1);
    usual(stream, z);
    rejected("short rows");
    z = zlib(PCSX_PNG_RAW_BYTES + 1);
    usual(stream, z);
    rejected("long rows");
    for (int y = 0; y < PCSX_PNG_HEIGHT; y += 119)
    {
        rows[y * PCSX_PNG_ROW_BYTES] = 1;
        usual(stream, zlib(PCSX_PNG_RAW_BYTES));
        rejected("row filter");
        rows[y * PCSX_PNG_ROW_BYTES] = 0;
    }
}

/* A small file that inflates far past the rows */
static void oversized(void)
{
    size_t count = 8 << 20;
    uint8_t *zeros = calloc(1, count), *big = malloc(count / 64);
    mz_ulong n = count / 64;

    assert(zeros && big);
    assert(mz_compress2(big, &n, zeros, count, 9) == MZ_OK);
    usual(big, n);
    assert(built_size <= PCSX_PNG_FILE_MAX);
    rejected("8 MiB of rows");
    free(zeros);
    free(big);

    /* Over the file limit */
    uint8_t *filler = calloc(1, PCSX_PNG_FILE_MAX);
    assert(filler);
    size_t z = zlib(PCSX_PNG_RAW_BYTES);
    for (int over = 0; over < 2; over++)
    {
        usual(stream, z);
        built_size -= 12;
        add("tIME", filler, PCSX_PNG_FILE_MAX - built_size - 24 + over);
        add("IEND", NULL, 0);
        assert(built_size == PCSX_PNG_FILE_MAX + (size_t)over);
        if (over)
            rejected("over the file limit");
        else
            accepted("at the file limit");
    }
    free(filler);
}

int main(void)
{
    inflater = malloc(pcsx_png_inflate_bytes());
    assert(inflater);
    round_trip();
    chunks();
    oversized();
    free(inflater);
    puts("PASS");
    return 0;
}
