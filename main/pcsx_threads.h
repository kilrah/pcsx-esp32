/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_THREADS_H
#define PCSX_THREADS_H

#include <stdint.h>

/* Total time CPU0 waited for the GPU thread, in microseconds; wraps. The
   holds at the frame boundary count too (they are waits moved there). */
uint32_t pcsx_threads_wait_us(void);
/* CONFIG_PCSX_PACE_GPU: the frontend task blocks us microseconds before a
   frame while the GPU thread limits (pcsx_pace.h), with the esp_timer only;
   returns the time it took, or 0 without holding when the task has no
   timer. gpu_idle: total time the GPU thread waited for commands, a wait
   still open counted up to now (one snapshot); wraps. */
uint32_t pcsx_threads_hold_us(uint32_t us);
uint32_t pcsx_threads_gpu_idle_us(void);
/* The GPU thread task, or NULL */
void *pcsx_threads_gpu_task(void);

#endif
