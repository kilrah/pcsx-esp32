/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The LCD task of a board on one or two workers: w1 on the GPU thread's core
   (any core without a second one) and, optionally, w0 on CPU0. One worker
   runs the board's serve function at a time. The scale end wakes w0 while the
   GPU thread was drawing on CPU1 and CPU0 has recently waited for it; every
   other wake goes to w1. A wake while the other worker serves leaves the work
   to it. */

#ifndef P4_LCD_WORKERS_H
#define P4_LCD_WORKERS_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

/* Starts the workers once; serve runs after each wake and every 250 ms on w1.
   ESP_ERR_INVALID_ARG without serve, ESP_ERR_NO_MEM without w1; a failed w0
   leaves w1 alone (logged). */
esp_err_t p4_lcd_workers_start(void (*serve)(void), bool cpu0_worker);
/* w1, or NULL before the start: the task whose run time is the LCD's */
void *p4_lcd_workers_task(void);
/* A wake from a task: w1 */
void p4_lcd_workers_wake(void);
/* A wake from the scale end interrupt on CPU1 */
void p4_lcd_workers_wake_from_isr(BaseType_t *woken);
/* Around each emulated frame on CPU0: begin before it, then the GPU wait
   of the frame and the GPU thread task (NULL without one). reset turns the
   w0 choice off until 8 frames have run again. */
void p4_lcd_workers_gpu_wait_begin(void);
void p4_lcd_workers_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset);

#endif
