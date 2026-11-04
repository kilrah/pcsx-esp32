/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The LCD workers (p4_lcd_workers.c, included) against FreeRTOS stubs from
   test_lcd_workers.py: use before the start, one or two workers, a failed
   CPU0 worker, the scale end's choice of worker, the CPU0 wait hint, and a
   wake while another worker serves. Built with and without
   CONFIG_FREERTOS_UNICORE. */
#include <stdio.h>
#include <string.h>

#include "p4_lcd_workers.c"

static int serves, nested;
static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void serve(void)
{
    serves++;
    /* Another worker wakes while this one serves */
    if (nested)
    {
        nested--;
        woken();
        CHECK(state == RUN_PENDING);
    }
}

static void reset_all(void)
{
    stub_reset();
    w0 = w1 = NULL;
    serve_fn = NULL;
    state = IDLE;
    chosen_gpu_task = NULL;
    w0_begun = false;
    serves = nested = 0;
}

static void frames(int n, uint32_t wait_us, uint32_t w0_us, void *gpu)
{
    for (int i = 0; i < n; i++)
    {
        p4_lcd_workers_gpu_wait_begin();
        stub_runtime += w0_us;
        p4_lcd_workers_gpu_wait(wait_us, gpu, false);
    }
}

int main(void)
{
    void *gpu = (void *)0x1234;
    BaseType_t woke = 0;

    /* Before the start: nothing is touched */
    reset_all();
    CHECK(p4_lcd_workers_task() == NULL);
    p4_lcd_workers_wake();
    p4_lcd_workers_wake_from_isr(&woke);
    p4_lcd_workers_gpu_wait_begin();
    p4_lcd_workers_gpu_wait(5000, gpu, false);
    CHECK(stub_notified == NULL && stub_info_calls == 0);

    /* No serve function */
    reset_all();
    CHECK(p4_lcd_workers_start(NULL, true) == ESP_ERR_INVALID_ARG);
    CHECK(p4_lcd_workers_task() == NULL && stub_created == 0);

    /* One worker */
    reset_all();
    CHECK(p4_lcd_workers_start(serve, false) == ESP_OK);
    CHECK(p4_lcd_workers_start(serve, false) == ESP_ERR_INVALID_STATE);
    CHECK(w1 && !w0 && stub_created == 1 && stub_core[0] == W1_CORE);
    frames(20, 5000, 0, gpu);
    stub_current1 = gpu;
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1 && stub_info_calls == 0);

    /* No w1: an error */
    reset_all();
    stub_fail_at = 1;
    CHECK(p4_lcd_workers_start(serve, true) == ESP_ERR_NO_MEM);
    CHECK(p4_lcd_workers_task() == NULL);

#if !CONFIG_FREERTOS_UNICORE
    /* A failed w0: w1 alone, logged */
    reset_all();
    stub_fail_at = 2;
    CHECK(p4_lcd_workers_start(serve, true) == ESP_OK);
    CHECK(w1 && !w0 && stub_warnings == 1);
    frames(20, 5000, 0, gpu);
    stub_current1 = gpu;
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);

    /* Two workers: the choice of the scale end */
    reset_all();
    CHECK(p4_lcd_workers_start(serve, true) == ESP_OK);
    CHECK(w1 && w0 && stub_core[0] == 1 && stub_core[1] == 0);
    stub_current1 = gpu;
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);            /* no hint yet */
    frames(7, 4000, 450, gpu);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);            /* 7 samples */
    frames(1, 4000, 450, gpu);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w0);            /* on */
    stub_current1 = (void *)0x99;
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);            /* CPU1 not drawing */
    stub_current1 = gpu;
    p4_lcd_workers_wake();
    CHECK(stub_notified == w1);            /* task wakes */
    p4_lcd_workers_gpu_wait(0, NULL, true);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);            /* reset */
    frames(8, 1200, 1000, gpu);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);            /* w0's own time is not waiting */
    frames(8, 4000, 0, gpu);
    frames(8, 800, 0, gpu);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w0);            /* 0.8 ms stays on (hysteresis) */
    frames(8, 400, 0, gpu);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);            /* off below 0.5 ms */
#else
    /* One core: w1 on any core, never a second worker */
    reset_all();
    CHECK(p4_lcd_workers_start(serve, true) == ESP_OK);
    CHECK(w1 && !w0 && stub_created == 1 && stub_core[0] == tskNO_AFFINITY);
    p4_lcd_workers_wake_from_isr(&woke);
    CHECK(stub_notified == w1);
#endif

    /* A wake while serving runs serve once more, then the state is idle */
    reset_all();
    CHECK(p4_lcd_workers_start(serve, true) == ESP_OK);
    nested = 1;
    woken();
    CHECK(serves == 2 && state == IDLE);
    nested = 3;
    serves = 0;
    woken();
    CHECK(serves == 4 && state == IDLE);

    printf(failures ? "FAIL %d\n" : "PASS\n", failures);
    return failures != 0;
}
