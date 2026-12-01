/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_dsi/p4_dsi_touch.c with one pass of its task per call */

#include "p4_dsi_touch.c"

void xTaskDelayUntil(TickType_t *wake, TickType_t period)
{
    atomic_store(&s_running, false);
}

void vTaskDelete(void *task)
{
}

/* One read, decode, update and publish, as each 8 ms */
void touch_poll(void)
{
    atomic_store(&s_running, true);
    touch_task(NULL);
    atomic_store(&s_ready, true);
}

/* The task's exit, which shutdown waits for */
void touch_exit(void)
{
    atomic_store(&s_ready, false);
}
