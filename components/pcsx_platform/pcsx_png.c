/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_png.h"

#include <stdio.h>
#include <string.h>

#include "miniz.h"

#define TAG_KEY "pcsx-state"
/* Keyword, its NUL and 8 hex digits */
#define TAG_BYTES (sizeof(TAG_KEY) + 8)

static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* A chunk of length data bytes already at p + 8: header and CRC. */
static size_t chunk(uint8_t *p, const char *type, uint32_t length)
{
    put32(p, length);
    memcpy(p + 4, type, 4);
    put32(p + 8 + length, (uint32_t)mz_crc32(0, p + 4, 4 + length));
    return 12 + length;
}

/* A zlib stream of stored blocks; returns its size. */
static size_t stored(const uint8_t *raw, uint8_t *out)
{
    size_t n = 0;

    out[n++] = 0x78;
    out[n++] = 0x01;
    for (size_t at = 0; at < PCSX_PNG_RAW_BYTES;)
    {
        size_t block = PCSX_PNG_RAW_BYTES - at > 65535 ? 65535 : PCSX_PNG_RAW_BYTES - at;

        out[n++] = at + block == PCSX_PNG_RAW_BYTES;
        out[n++] = block;
        out[n++] = block >> 8;
        out[n++] = ~block;
        out[n++] = ~block >> 8;
        memcpy(out + n, raw + at, block);
        n += block;
        at += block;
    }
    put32(out + n, (uint32_t)mz_adler32(1, raw, PCSX_PNG_RAW_BYTES));
    return n + 4;
}

void pcsx_png_rows(const uint8_t *rgb, uint8_t *raw)
{
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
    {
        raw[y * PCSX_PNG_ROW_BYTES] = 0;
        memcpy(raw + y * PCSX_PNG_ROW_BYTES + 1, rgb + y * PCSX_PNG_WIDTH * 3,
                PCSX_PNG_WIDTH * 3);
    }
}

size_t pcsx_png_encode(const uint8_t *raw, const uint8_t *deflated, size_t deflated_size,
        uint32_t state_crc, uint8_t *out)
{
    size_t n = sizeof(signature);

    memcpy(out, signature, sizeof(signature));
    uint8_t *ihdr = out + n + 8;
    put32(ihdr, PCSX_PNG_WIDTH);
    put32(ihdr + 4, PCSX_PNG_HEIGHT);
    ihdr[8] = 8;        /* bit depth */
    ihdr[9] = 2;        /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    n += chunk(out + n, "IHDR", 13);
    snprintf((char *)out + n + 8, TAG_BYTES + 1, "%s%c%08x", TAG_KEY, 0, (unsigned)state_crc);
    n += chunk(out + n, "tEXt", TAG_BYTES);

    /* IDAT: a zlib stream around the deflated rows, if they fit */
    uint8_t *data = out + n + 8;
    size_t size;
    if (deflated_size && deflated_size <= PCSX_PNG_FILE_MAX - n - 12 - 12 - 6)
    {
        data[0] = 0x78;
        data[1] = 0x01;
        memcpy(data + 2, deflated, deflated_size);
        put32(data + 2 + deflated_size, (uint32_t)mz_adler32(1, raw, PCSX_PNG_RAW_BYTES));
        size = deflated_size + 6;
    }
    else
        size = stored(raw, data);
    n += chunk(out + n, "IDAT", size);
    n += chunk(out + n, "IEND", 0);
    return n;
}

size_t pcsx_png_inflate_bytes(void)
{
    return sizeof(tinfl_decompressor);
}

/* The tag value: exactly 8 lower-case hex digits. */
static bool tag_value(const uint8_t *p, uint32_t *value)
{
    uint32_t v = 0;

    for (int i = 0; i < 8; i++)
    {
        int c = p[i];

        if (c >= '0' && c <= '9')
            v = v << 4 | (c - '0');
        else if (c >= 'a' && c <= 'f')
            v = v << 4 | (c - 'a' + 10);
        else
            return false;
    }
    *value = v;
    return true;
}

bool pcsx_png_decode(uint8_t *file, size_t size, uint8_t *raw, void *inflater,
        uint32_t *state_crc)
{
    size_t at = sizeof(signature), compact = 0;
    bool header = false, tag = false, data_done = false, end = false;

    if (size > PCSX_PNG_FILE_MAX || size < at || memcmp(file, signature, at))
        return false;
    /* Every chunk, checked before any of it is used. */
    while (!end)
    {
        if (size - at < 12)
            return false;
        uint32_t length = get32(file + at);
        /* The length must leave room for the header and the CRC. */
        if (length > size - at - 12)
            return false;
        const uint8_t *type = file + at + 4, *body = file + at + 8;
        if (get32(body + length) != (uint32_t)mz_crc32(0, type, 4 + length))
            return false;
        bool idat = !memcmp(type, "IDAT", 4);
        if (!header)
        {
            const uint8_t ihdr[13] = {0, 0, 0, PCSX_PNG_WIDTH, 0, 0, 0, PCSX_PNG_HEIGHT,
                8, 2, 0, 0, 0};
            if (memcmp(type, "IHDR", 4) || length != 13 || memcmp(body, ihdr, 13))
                return false;
            header = true;
        }
        else if (idat)
        {
            /* IDAT chunks follow each other: their data is one stream. */
            if (data_done)
                return false;
            memmove(file + compact, body, length);
            compact += length;
        }
        else if (!memcmp(type, "IEND", 4))
        {
            /* Empty and last */
            if (at + 12 != size)
                return false;
            end = true;
        }
        else if (!memcmp(type, "tEXt", 4))
        {
            if (length >= sizeof(TAG_KEY) && !memcmp(body, TAG_KEY, sizeof(TAG_KEY)))
            {
                if (tag || length != TAG_BYTES || !tag_value(body + sizeof(TAG_KEY), state_crc))
                    return false;
                tag = true;
            }
        }
        /* Other critical chunks, a second IHDR among them, are not ours. */
        else if (!(type[0] & 0x20))
            return false;
        if (compact && !idat)
            data_done = true;
        at += 12 + length;
    }
    if (!tag || !compact)
        return false;

    /* tinfl checks the zlib header: deflate, no preset dictionary. */
    tinfl_decompressor *r = inflater;
    size_t in = compact, out = PCSX_PNG_RAW_BYTES;
    tinfl_init(r);
    tinfl_status status = tinfl_decompress(r, file, &in, raw, raw, &out,
            TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    /* The stream ends exactly at the rows, with nothing left over. */
    if (status != TINFL_STATUS_DONE || out != PCSX_PNG_RAW_BYTES || in != compact)
        return false;
    for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
        if (raw[y * PCSX_PNG_ROW_BYTES])
            return false;
    return true;
}
