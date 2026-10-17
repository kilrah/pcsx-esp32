/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_PPA_H
#define P4_NANO_PPA_H

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* Token of the PPA blend engine (fills and blends). A caller takes it
   before a non-blocking call; the done callback of the operation hands it on.
   ready is the caller's own binary semaphore, with one waiter. False: the
   queue is full or no handover in wait ticks. A waiter already chosen keeps
   the token even when its signal comes later. */
bool p4_nano_ppa_blend_take(SemaphoreHandle_t ready, TickType_t wait);
/* After a call the driver refused */
void p4_nano_ppa_blend_give(void);
/* In done callbacks; true when a higher-priority task woke */
bool p4_nano_ppa_blend_give_from_isr(void);

#endif
