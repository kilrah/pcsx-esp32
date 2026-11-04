/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_THREADS_H
#define PCSX_THREADS_H

#include <stdint.h>

/* Total time CPU0 waited for the GPU thread, in microseconds; wraps. */
uint32_t pcsx_threads_wait_us(void);
/* The GPU thread task, or NULL */
void *pcsx_threads_gpu_task(void);

#endif
