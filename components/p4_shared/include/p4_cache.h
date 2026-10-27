/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_CACHE_H
#define P4_CACHE_H

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

bool p4_cache_covers(const void *addr, size_t size);
/* Pauses nest across cores; each needs a resume, even after timeout.
   False means loads remained in flight after 1 ms. */
bool p4_cache_pause(void);
void p4_cache_resume(void);
/* After a DMA write into addr: drops lines loaded during it. */
esp_err_t p4_cache_settle(void *addr, size_t size);

#endif
