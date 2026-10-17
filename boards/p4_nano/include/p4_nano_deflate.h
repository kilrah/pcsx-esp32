/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_DEFLATE_H
#define P4_NANO_DEFLATE_H

#include <stddef.h>
#include <stdint.h>

/* Raw deflate (RFC 1951) with the ROM compressor in a task whose stack is in
   PSRAM, so the caller can go on meanwhile. NULL without memory. */
struct p4_nano_deflater *p4_nano_deflater_start(void);
/* Starts deflating size bytes into out, which has room for size bytes. One
   at a time: wait before the next run. */
void p4_nano_deflater_run(struct p4_nano_deflater *deflater, const uint8_t *data, size_t size,
        uint8_t *out);
/* The deflated size, or 0 when it is not smaller. */
size_t p4_nano_deflater_wait(struct p4_nano_deflater *deflater);
/* Waits for a run still going and ends the task; NULL is ignored. */
void p4_nano_deflater_stop(struct p4_nano_deflater *deflater);

/* One run with its own task; 0 also without memory. */
size_t p4_nano_deflate(const uint8_t *data, size_t size, uint8_t *out);

#endif
