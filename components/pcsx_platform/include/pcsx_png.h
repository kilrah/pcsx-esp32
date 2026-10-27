/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PNG_H
#define PCSX_PNG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* State pictures: 160 x 120, 8-bit RGB, one filter-0 row each, a tEXt
   "pcsx-state" with the state's checksum in 8 lower-case hex digits. */
#define PCSX_PNG_WIDTH 160
#define PCSX_PNG_HEIGHT 120
#define PCSX_PNG_RGB_BYTES (PCSX_PNG_WIDTH * PCSX_PNG_HEIGHT * 3)
/* Rows as stored: a filter byte, then the row */
#define PCSX_PNG_ROW_BYTES (1 + PCSX_PNG_WIDTH * 3)
#define PCSX_PNG_RAW_BYTES (PCSX_PNG_HEIGHT * PCSX_PNG_ROW_BYTES)
/* Largest file written or read */
#define PCSX_PNG_FILE_MAX 65536

/* The rows of rgb (PCSX_PNG_RGB_BYTES) as stored, into raw */
void pcsx_png_rows(const uint8_t *rgb, uint8_t *raw);
/* The file of the rows into out (PCSX_PNG_FILE_MAX bytes); returns its size.
   deflated holds the rows as raw deflate, deflated_size bytes; without it
   (0) they are stored. */
size_t pcsx_png_encode(const uint8_t *raw, const uint8_t *deflated, size_t deflated_size,
        uint32_t state_crc, uint8_t *out);
/* Checks and decodes our own form only. file (size bytes, at most
   PCSX_PNG_FILE_MAX) is changed. raw (PCSX_PNG_RAW_BYTES) gets the rows;
   inflater is the decompressor's memory (pcsx_png_inflate_bytes()). On
   success the RGB of row y starts at raw + y * PCSX_PNG_ROW_BYTES + 1. */
bool pcsx_png_decode(uint8_t *file, size_t size, uint8_t *raw, void *inflater,
        uint32_t *state_crc);
size_t pcsx_png_inflate_bytes(void);

#endif
