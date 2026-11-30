/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_SLEEP_H
#define PCSX_SLEEP_H

#include <stdbool.h>
#include <stdint.h>

/* Blocks the calling task for at least us microseconds with esp_timer
   resolution, independent of the tick rate. One esp_timer per task, up to 4
   tasks; without a timer it logs a warning once and waits a rounded-up tick
   delay.
   Callers: tasks that run for the program's life (the timer and its slot are
   never freed), and that use their task notification for nothing else (the
   wait takes it, and the timer gives it). */
void pcsx_sleep_us(uint32_t us);
/* The same with the esp_timer only: false, without waiting, when this task
   has no timer (no tick delay). */
bool pcsx_sleep_try_us(uint32_t us);

#endif
