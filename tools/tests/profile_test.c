/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pcsx_profile.h"

const char *mock_frames;
int64_t mock_time;
uint32_t mock_idle[portNUM_PROCESSORS];
static char logs[64][512];
static unsigned log_count, stops, resumes, drains;
/* As in the frontend, no frame runs after a stop until resume(). */
static bool stopped;
/* A console request and its resume land just before the next stop. */
static bool inject_measure;
/* Blocks that each frame translates in run(). */
static uint32_t frame_compiles, compiles;
/* Two tasks that use 900 and 100 us of each frame. */
static TaskStatus_t mock_tasks[2] = {
    {(void *)1, "emu", 1, 0}, {(void *)2, "lcd", 2, 0},
};
static unsigned mock_task_count = 2;
/* Snapshots that fail before the next one succeeds. */
static unsigned task_failures;
static bool log_during_drain;
static bool watchdog_during_drain, watchdog_during_snapshot;
/* Time that each log line takes. */
static int64_t log_us;

void mock_log(const char *format, ...)
{
    va_list args;

    assert(log_count < 64);
    va_start(args, format);
    vsnprintf(logs[log_count++], sizeof(logs[0]), format, args);
    va_end(args);
    mock_time += log_us;
}

/* Task snapshots taken */
static unsigned task_samples;

UBaseType_t uxTaskGetSystemState(TaskStatus_t *tasks, UBaseType_t size, uint32_t *total)
{
    assert(size >= mock_task_count);
    task_samples++;
    *total = 0;
    if (task_failures)
    {
        task_failures--;
        return 0;
    }
    if (watchdog_during_snapshot)
    {
        watchdog_during_snapshot = false;
        pcsx_profile_watchdog();
        mock_time += 87000;
        pcsx_profile_output(PCSX_PROFILE_OUT_BLIT, 87000);
    }
    memcpy(tasks, mock_tasks, mock_task_count * sizeof(*tasks));
    return mock_task_count;
}

/* A range start pauses card writes and waits for a running one; the range
   end unpauses. card_busy: one still runs after the wait. */
static unsigned card_pauses, card_unpauses, samples_at_pause, unpause_gap;
static bool card_busy, card_written, pause_open;
bool pcsx_memcard_pause(uint32_t timeout_ms)
{
    assert(timeout_ms == 2000);
    card_pauses++;
    samples_at_pause = task_samples;
    pause_open = true;
    return !card_busy;
}
/* card_written: a forced store ran in the pause. The gap counts the task
   snapshots since the pause (the range's start and end values). */
bool pcsx_memcard_unpause(void)
{
    card_unpauses++;
    /* The first unpause after a pause ends it. */
    if (pause_open)
        unpause_gap = task_samples - samples_at_pause;
    pause_open = false;
    return card_written;
}

void pcsx_control_set_running(bool running)
{
    if (running)
    {
        resumes++;
        stopped = false;
        return;
    }
    if (inject_measure)
    {
        inject_measure = false;
        assert(pcsx_profile_measure(0, 2));
        stopped = false;
    }
    stops++;
    stopped = true;
}

#include "pcsx_profile.c"

#if CONFIG_PCSX_PROFILE_PC
/* The range that PC sampling runs for, or -1. */
static int pc_range = -1;
static unsigned pc_inits, pc_logs;

void pcsx_profile_pc_init(unsigned ranges)
{
    assert(pc_range < 0);
    pc_inits++;
}

void pcsx_profile_pc_begin(unsigned range)
{
    pc_range = range;
}

void pcsx_profile_pc_end(void)
{
    pc_range = -1;
}

void pcsx_profile_pc_log(const char *tag, unsigned range)
{
    assert(pc_range < 0);
    pc_logs++;
}
#endif

static unsigned checks;
/* The state check runs outside the range: it takes 5 ms of the clock. */
static void check(struct pcsx_profile_state *state)
{
    checks++;
    mock_time += 5000;
    state->vram_crc = 0x12345678;
    state->ram_crc = 0x9abcdef0 + checks;
    state->mdec = checks == 2;
    state->mdec_sum = 0x811c9dc5;
    state->mdec_bytes = 1u << 20;
}

static esp_err_t sink(const char *json, size_t size)
{
    return ESP_OK;
}

static void drain(void)
{
    drains++;
    if (watchdog_during_drain)
        pcsx_profile_watchdog();
    if (log_during_drain)
    {
        pcsx_profile_output_begin(false);
        pcsx_profile_output_end(false);
    }
}

static void start(const char *frames)
{
    mock_frames = frames;
    log_count = stops = resumes = drains = 0;
    stopped = false;
    pcsx_profile_av(60.0, 44100.0, 0);
    assert(pcsx_profile_start(sink, drain) == ESP_OK);
}

/* Runs frames 1 to last or up to a stop; each frame takes 1000 us with
   half idle. */
static void run(uint32_t last)
{
    while (!stopped && pcsx_profile_frame_count() < last)
    {
        mock_time += 1000;
        for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
            mock_idle[core] += 500;
        mock_tasks[0].ulRunTimeCounter += 900;
        mock_tasks[1].ulRunTimeCounter += 100;
        pcsx_profile_record(PCSX_PROFILE_RUN, 1000);
        if (frame_compiles)
            pcsx_profile_code_cache(150 * 1024, 8 << 20, 3, 0, compiles += frame_compiles);
        pcsx_profile_frame();
    }
}

/* The frontend after a stop: a resume ends the wait, then the window resets. */
static void resume(void)
{
    stopped = false;
    pcsx_profile_reset_window();
}

static bool stop_marking;

static void *mark_ranges(void *arg)
{
    while (!__atomic_load_n(&stop_marking, __ATOMIC_RELAXED))
    {
        pcsx_profile_disturb(PCSX_PROFILE_COMMAND);
        pcsx_profile_skip_log();
        pcsx_profile_output_begin(false);
        pcsx_profile_output_end(false);
    }
    return NULL;
}

static const char *find(const char *text)
{
    for (unsigned i = 0; i < log_count; i++)
        if (strstr(logs[i], text))
            return logs[i];
    return NULL;
}

static void check_ranges(const char *text, unsigned count)
{
    log_count = 0;
    parse_ranges(text);
    assert(range_count == count);
    assert(!count == !!find("Invalid frame ranges"));
}

static bool stop_outputs;
static unsigned output_writers;
/* The main thread's round, and the last round each writer recorded for */
static unsigned output_round, served_rounds[2];

/* At most one event per round, racing with the range edges. */
static void *record_outputs(void *arg)
{
    unsigned *served_round = arg, served = 0;

    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, 7);
    __atomic_fetch_add(&output_writers, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&stop_outputs, __ATOMIC_RELAXED))
    {
        unsigned round = __atomic_load_n(&output_round, __ATOMIC_ACQUIRE);
        if (round == served)
        {
            sched_yield();
            continue;
        }
        served = round;
        pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, 7);
        __atomic_store_n(served_round, round, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void check_output_snapshots(void)
{
    struct output_stat saved[PCSX_PROFILE_OUTPUTS];
    pthread_t writers[2];
    uint32_t observed = 0;

    /* A previous maximum must not leak into a new or empty range. */
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, 90000);
    sample_outputs(saved);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, 11);
    pcsx_profile_output(PCSX_PROFILE_OUT_CONVERT, 7);
    end_outputs(saved);
    assert(saved[PCSX_PROFILE_OUT_CONVERT].count == 2);
    assert(saved[PCSX_PROFILE_OUT_CONVERT].total == 18);
    assert(saved[PCSX_PROFILE_OUT_CONVERT].max == 11);
    sample_outputs(saved);
    end_outputs(saved);
    assert(saved[PCSX_PROFILE_OUT_CONVERT].count == 0);
    assert(saved[PCSX_PROFILE_OUT_CONVERT].total == 0);
    assert(saved[PCSX_PROFILE_OUT_CONVERT].max == 0);

    /* Concurrent events must stay whole at both range edges. Every 20th
       range starts its round only after it begins and ends only after both
       writers recorded for it, so those events fall inside. */
    for (unsigned i = 0; i < 2; i++)
        assert(!pthread_create(&writers[i], NULL, record_outputs, &served_rounds[i]));
    while (__atomic_load_n(&output_writers, __ATOMIC_ACQUIRE) != 2)
        sched_yield();
    for (unsigned i = 0; i < 2000; i++)
    {
        bool inside = !(i % 20);

        if (!inside)
            __atomic_store_n(&output_round, i + 1, __ATOMIC_RELEASE);
        sample_outputs(saved);
        if (inside)
            __atomic_store_n(&output_round, i + 1, __ATOMIC_RELEASE);
        sched_yield();
        while (inside && (__atomic_load_n(&served_rounds[0], __ATOMIC_ACQUIRE) != i + 1
                || __atomic_load_n(&served_rounds[1], __ATOMIC_ACQUIRE) != i + 1))
            sched_yield();
        end_outputs(saved);
        struct output_stat s = saved[PCSX_PROFILE_OUT_CONVERT];
        assert(s.total == s.count * 7);
        assert(s.max == (s.count ? 7u : 0u));
        observed += s.count;
    }
    __atomic_store_n(&stop_outputs, true, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < 2; i++)
        assert(!pthread_join(writers[i], NULL));
    assert(observed >= 200);
}

/* Progress for the status bars: an interruption is published with the end
   of the next frame, never with the time of the frame before it; the time
   keeps all 64 bits; a reader in another thread sees frames and time of one
   write. */
static int progress_go;
static void *progress_writer(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&progress_go, __ATOMIC_ACQUIRE))
        ;
    for (uint32_t i = 1; i <= 200000; i++)
        progress_write(i, ((int64_t)i << 32) | i, i / 10);
    return NULL;
}

static void check_progress(void)
{
    int64_t us;
    uint32_t count;

    pcsx_profile_frame();
    uint32_t frames = pcsx_profile_progress(&us, &count);
    int64_t before = us;
    uint32_t counted = count;
    assert(us == mock_time);
    mock_time += 1000;
    pcsx_profile_interrupted();
    assert(pcsx_profile_progress(&us, &count) == frames && us == before && count == counted);
    mock_time += 3000000;
    pcsx_profile_frame();
    assert(pcsx_profile_progress(&us, &count) == frames + 1 && us == mock_time &&
            count == counted + 1);
    pcsx_profile_frame();
    assert(pcsx_profile_progress(&us, &count) == frames + 2 && count == counted + 1);

    pthread_t writer;
    assert(!pthread_create(&writer, NULL, progress_writer, NULL));
    __atomic_store_n(&progress_go, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 200000; i++)
    {
        uint32_t n = pcsx_profile_progress(&us, &count);
        assert(us == (((int64_t)n << 32) | n) || n == frames + 2);
        assert(n == frames + 2 || count == n / 10);
    }
    assert(!pthread_join(writer, NULL));
    progress_write(0, 0, 0);
}

int main(void)
{
    check_progress();
    check_ranges("1-3,3-5", 2);
    check_ranges("0-4294967295", 1);
    check_ranges("0--1", 0);
    check_ranges("0-4294967296", 0);
    check_ranges("1-3;5-6", 0);
    check_ranges("1-3,", 0);
    check_ranges("1-3x", 0);
    check_ranges("3-1", 0);
    check_ranges("1-5,4-6", 0);
    check_ranges("1-2,2-3,3-4,4-5,5-6,6-7,7-8,8-9", 8);
    check_ranges("1-2,2-3,3-4,4-5,5-6,6-7,7-8,8-9,9-10", 0);

    /* Output ages count finished frames and stay 0 before the clock moves. */
    pcsx_profile_output_clock(1000);
    assert(pcsx_profile_output_age(998) == 2 && pcsx_profile_output_age(1000) == 0);
    assert(pcsx_profile_output_age(1001) == 0);
    pcsx_profile_output_clock(1);
    assert(pcsx_profile_output_age(UINT32_MAX) == 2);
    check_output_snapshots();

    /* Log time stays outside the ranges. */
    log_us = 10000;
    start("0-2,2-4");
    run(4);
    assert(strstr(find("0-2 STAT"), "guest_fps=1000.00 "));
    assert(strstr(find("2-4 STAT"), "guest_fps=1000.00 "));
    log_us = 0;

    start("1-3,3-5");
    run(5);
    assert(stops == 1);
    assert(find("1-3 STAT") && strstr(find("1-3 STAT"), " frames=2 "));
    assert(find("3-5 STAT") && strstr(find("3-5 STAT"), " frames=2 "));
    assert(strstr(find("3-5 STAT"), " cpu0=50% "));
    assert(strstr(find("3-5 SPLIT"), " run=1.00 "));
    run(8);
    assert(stops == 1);

    /* A stop inside a range invalidates it. */
    start("1-5,6-8");
    run(3);
    pcsx_profile_reset_window();
    run(8);
    assert(stops == 1);
    assert(find("1-5 interrupted") && !find("1-5 STAT"));
    assert(find("6-8 STAT") && strstr(find("6-8 STAT"), " frames=2 "));

    /* A stop before a range starts, or at its start, does not. */
    start("3-5,7-9");
    run(1);
    pcsx_profile_reset_window();
    run(7);
    pcsx_profile_reset_window();
    run(9);
    assert(stops == 1);
    assert(strstr(find("3-5 STAT"), " frames=2 "));
    assert(strstr(find("7-9 STAT"), " frames=2 "));

    /* Logs, events, task times and GPU waits inside a range. */
    start("2-4");
    assert(drains == 1);
    run(1);
    assert(!pcsx_profile_quiet());
    pcsx_profile_skip_log();
    pcsx_profile_disturb(PCSX_PROFILE_INPUT);
    run(2);
    assert(drains == 2 && pcsx_profile_quiet());
    pcsx_profile_skip_log();
    pcsx_profile_skip_log();
    pcsx_profile_disturb(PCSX_PROFILE_SCREENSHOT);
    pcsx_profile_disturb(PCSX_PROFILE_LOG);
    pcsx_profile_gpu_wait((void *)0x10, true, 2000);
    pcsx_profile_gpu_wait((void *)0x10, true, 1000);
    pcsx_profile_gpu_wait((void *)0x10, false, 500);
    run(4);
    assert(!pcsx_profile_quiet());
    assert(find("2-4 disturbed by screenshot") && find("2-4 disturbed by log"));
    assert(!find("disturbed by input"));
    assert(find("2-4 skipped 2 logs"));
    assert(strstr(find("2-4 STAT"), "STAT frame_ms=1.000 "));
    assert(strstr(find("2-4 GPU_WAIT"), "/cond=1.50/2 "));
    assert(strstr(find("2-4 GPU_WAIT"), "/lock=0.25/1 other=0.00"));
    assert(strstr(find("2-4 TASKS"), "TASKS emu=0.90 lcd=0.10 ms/frame, all="));

    start("0-2");
    pcsx_profile_record(PCSX_PROFILE_SCALE_SUBMIT, 400);
    pcsx_profile_record(PCSX_PROFILE_SCALE_SUBMIT, 200);
    assert(pcsx_profile_io_time() == 600);
    run(2);
    assert(strstr(find("0-2 STAT"), " scale_submit=300/400us "));

    /* A writer waiting before entry can span several adjacent ranges. */
    start("1-3,3-5");
    pcsx_profile_output_begin(true);
    pcsx_profile_output_begin(true);
    pcsx_profile_output_end(true);
    run(5);
    pcsx_profile_output_end(true);
    assert(find("1-3 disturbed by screenshot") && find("3-5 disturbed by screenshot"));
    start("0-1");
    run(1);
    assert(!find("disturbed"));

    /* A writer that finishes during entry still leaves a mark. */
    start("1-3");
    log_during_drain = true;
    run(1);
    log_during_drain = false;
    run(3);
    assert(find("1-3 disturbed by log"));

    /* GPU yield samples are reported in their own range. */
    start("1-2,3-4");
    run(3);
    pcsx_profile_output(PCSX_PROFILE_OUT_GPU_YIELD, 1200);
    run(4);
    assert(find("3-4 GPU_YIELD 1 1200/1200us") && !find("1-2 GPU_YIELD"));

    /* VRAM prefetch windows are reported also when all of them were off. */
    start("1-2,3-4");
    run(3);
    pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_WINDOW, 0);
    pcsx_profile_output(PCSX_PROFILE_OUT_VRAM_OFF_WAIT, 700);
    run(4);
    assert(find("3-4 VRAM_PREFETCH windows=1 on=0 changes=0 0/0us off_wait=700/700us") &&
            !find("1-2 VRAM_PREFETCH"));

    /* A timeout between ranges cannot have a known dump completion time. */
    start("1-2,3-4");
    run(2);
    pcsx_profile_watchdog();
    run(4);
    assert(!find("1-2 disturbed") && find("3-4 disturbed by watchdog (1 since boot)"));

    /* Restarting the profiler does not clear a watchdog timeout. */
    start("0-1");
    run(1);
    assert(find("0-1 disturbed by watchdog (1 since boot)"));
    __atomic_store_n(&watchdogs, 0, __ATOMIC_RELAXED); /* Simulate reboot. */

    /* Counts belong to each range end, not the later reporting time. */
    start("0-2,2-4");
    pcsx_profile_watchdog();
    run(2);
    pcsx_profile_watchdog();
    run(4);
    assert(find("0-2 disturbed by watchdog (1 since boot)"));
    assert(find("2-4 disturbed by watchdog (2 since boot)"));
    __atomic_store_n(&watchdogs, 0, __ATOMIC_RELAXED); /* Simulate reboot. */

    /* A timeout while draining can still be dumping after range entry. */
    start("1-2");
    watchdog_during_drain = true;
    run(1);
    watchdog_during_drain = false;
    run(2);
    assert(find("1-2 disturbed by watchdog (1 since boot)"));
    __atomic_store_n(&watchdogs, 0, __ATOMIC_RELAXED);

    /* The ending output snapshot can include work interrupted by a timeout. */
    start("1-2");
    run(1);
    watchdog_during_snapshot = true;
    run(2);
    assert(ranges[0].outputs[PCSX_PROFILE_OUT_BLIT].max == 87000);
    assert(find("1-2 disturbed by watchdog (1 since boot)"));
    __atomic_store_n(&watchdogs, 0, __ATOMIC_RELAXED);

    start("1-2");
    run(2);
    assert(!find("disturbed"));

    /* A stop at the start refreshes task counters as well as elapsed time. */
    start("1-3");
    run(1);
    mock_time += 1000000;
    mock_tasks[1].ulRunTimeCounter += 1000000;
    pcsx_profile_reset_window();
    run(3);
    assert(strstr(find("1-3 TASKS"), "TASKS emu=0.90 lcd=0.10 "));

    /* Failed snapshots at either edge. */
    start("1-2,3-4");
    task_failures = 1;
    run(1);
    run(3);
    task_failures = 1;
    run(4);
    assert(find("1-2 TASKS unavailable") && find("3-4 TASKS unavailable"));

    /* A task that reuses a handle is new; a missing one is deleted. */
    start("1-3");
    run(2);
    mock_tasks[1].xTaskNumber = 3;
    mock_tasks[1].ulRunTimeCounter = 100;
    run(3);
    assert(strstr(find("1-3 TASKS"), " emu=0.90 lcd=0.10 "));
    assert(strstr(find("1-3 TASKS"), ", tasks created or deleted"));
    start("1-2");
    run(1);
    mock_task_count = 1;
    run(2);
    assert(strstr(find("1-2 TASKS"), ", tasks created or deleted"));
    mock_task_count = 2;
    mock_tasks[1].xTaskNumber = 2;

    /* Marks from another task race with the end of each range. */
    for (unsigned i = 0; i < 500; i++)
    {
        pthread_t thread;
        stop_marking = false;
        start("1-2,2-3,3-4,4-5,5-6,6-7,7-8,8-9");
        assert(!pthread_create(&thread, NULL, mark_ranges, NULL));
        run(9);
        __atomic_store_n(&stop_marking, true, __ATOMIC_RELAXED);
        pthread_join(thread, NULL);
        assert(stops == 1);
    }

    /* A stop after the last range marks nothing. */
    pcsx_profile_reset_window();
    assert(!find("interrupted"));

    /* An oversized interval is invalid; its adjacent range still works. */
    start("0-300000,300000-300002");
    for (unsigned i = 0; i < 300000; i++)
    {
        mock_time += 16667;
        for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
            mock_idle[core] += 8000;
        pcsx_profile_record(PCSX_PROFILE_RUN, 16667);
        pcsx_profile_frame();
    }
    run(300002);
    assert(stops == 1);
    assert(find("0-300000 exceeds") && !find("0-300000 STAT"));
    assert(!find("0-300000 SPLIT"));
    assert(strstr(find("300000-300002 STAT"), "guest_fps=1000.00 "));
    assert(strstr(find("300000-300002 STAT"), " cpu0=50% "));

    /* The largest valid interval includes a wrapped idle counter. */
    for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
        mock_idle[core] = UINT32_MAX - 100;
    start("0-1");
    mock_time += UINT32_MAX;
    for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
        mock_idle[core] += UINT32_MAX / 2;
    pcsx_profile_frame();
    assert(find("0-1 STAT") && !find("exceeds"));
    assert(strstr(find("0-1 STAT"), " cpu0=51% "));

    start("0-1");
    mock_time += (int64_t)UINT32_MAX + 1;
    pcsx_profile_frame();
    assert(find("0-1 exceeds") && !find("0-1 STAT"));

#if CONFIG_PCSX_PROFILE_PC
    /* PC sampling runs only inside ranges and stops at a stop inside one. */
    pc_inits = pc_logs = 0;
    start("3-5,7-9");
    assert(pc_inits == 1 && pc_range < 0);
    run(2);
    assert(pc_range < 0);
    run(3);
    assert(pc_range == 0);
    run(4);
    assert(pc_range == 0);
    run(5);
    assert(pc_range < 0);
    run(7);
    assert(pc_range == 1);
    /* A stop at the start begins the range again. */
    pcsx_profile_reset_window();
    assert(pc_range == 1);
    run(8);
    pcsx_profile_reset_window();
    assert(pc_range < 0);
    run(9);
    assert(stops == 1 && pc_range < 0);
    /* The interrupted range logs nothing. */
    assert(pc_logs == 1);
    start("0-2");
    assert(pc_inits == 2 && pc_range == 0);
    run(2);
    assert(pc_range < 0 && pc_logs == 2);
#endif

    /* A range requested at run time. While running, the frame after the
       current one is the first one counted. */
    start("");
    log_us = 0;
    run(10);
    assert(!pcsx_profile_measure(3, 0));
    pcsx_profile_code_cache(100 * 1024, 8 << 20, 2, 4, 10);
    assert(pcsx_profile_measure(3, 4));
    assert(!pcsx_profile_measure(1, 1));
    run(15);
    assert(find("Measure 1: frames 14-18") && pcsx_profile_quiet());
    pcsx_profile_code_cache(150 * 1024, 8 << 20, 3, 7, 25);
    run(30);
    assert(stops == 1 && pcsx_profile_frame_count() == 18 && !pcsx_profile_quiet());
    assert(strstr(find("14-18 STAT"), " frame_ms=1.000 "));
    assert(strstr(find("14-18 STAT"), " frames=4 "));
    assert(strstr(find("14-18 SPLIT"), " run=1.00 "));
    assert(strstr(find("14-18 TASKS"), " emu=0.90 lcd=0.10 ms/frame"));
    assert(strstr(find("14-18 JIT"), "code=150/8192KiB flushes=+1 compiles=+15 drops=+3"));
    assert(!find("14-18 CRC"));
    /* After a stop, the first frame after the resume is the first one
       counted, also without a warm-up: its time, tasks and blocks count. */
    assert(pcsx_profile_measure(0, 2));
    run(30);
    assert(pcsx_profile_frame_count() == 18 && !find("Measure 2"));
    resume();
    assert(find("Measure 2: frames 18-20") && pcsx_profile_quiet());
    compiles = 25;
    frame_compiles = 1;
    run(30);
    frame_compiles = 0;
    assert(stops == 2 && pcsx_profile_frame_count() == 20);
    assert(strstr(find("18-20 STAT"), " frame_ms=1.000 "));
    assert(strstr(find("18-20 STAT"), " frames=2 "));
    assert(strstr(find("18-20 SPLIT"), " run=1.00 "));
    assert(strstr(find("18-20 TASKS"), " emu=0.90 lcd=0.10 ms/frame"));
    assert(strstr(find("18-20 JIT"), " compiles=+2"));
    /* A warm-up after a stop starts with that frame too, as a boot range
       does after a boot load. */
    assert(pcsx_profile_measure(3, 2));
    resume();
    assert(find("Measure 3: frames 23-25"));
    run(30);
    assert(stops == 3 && pcsx_profile_frame_count() == 25);
    assert(strstr(find("23-25 STAT"), " frame_ms=1.000 "));
    assert(strstr(find("23-25 STAT"), " frames=2 "));
    /* A request made during configured ranges starts when they end; the
       game runs on until it ends. */
    start("2-4");
    assert(pcsx_profile_measure(1, 2));
    run(10);
    assert(stops == 2 && resumes == 1 && pcsx_profile_frame_count() == 7);
    assert(find("Measure 4: frames 5-7"));
    assert(strstr(find("2-4 STAT"), " frames=2 "));
    assert(strstr(find("5-7 STAT"), " frame_ms=1.000 "));
    assert(strstr(find("5-7 STAT"), " frames=2 "));
    /* A request and its resume just before the stop at the end of the
       ranges do not stay behind the stop. */
    start("2-4");
    inject_measure = true;
    run(10);
    assert(stops == 2 && resumes == 1 && pcsx_profile_frame_count() == 6);
    assert(find("Measure 5: frames 4-6"));
    assert(strstr(find("4-6 STAT"), " frame_ms=1.000 "));
    assert(strstr(find("4-6 STAT"), " frames=2 "));
    pcsx_profile_code_cache(0, 0, 0, 0, 0);
    /* With a check hook, its CRCs follow the range report; its time is not
       in this range or in an adjacent one. */
    pcsx_profile_set_check(check);
    start("1-3,3-5");
    run(5);
    assert(checks == 2);
    assert(strstr(find("1-3 CRC"), "vram=12345678 ram=9abcdef1"));
    assert(!strstr(find("1-3 CRC"), "mdec"));
    assert(strstr(find("3-5 CRC"), "ram=9abcdef2 mdec=811c9dc5 mdec_bytes=1048576"));
    assert(strstr(find("1-3 STAT"), " frame_ms=1.000 "));
    assert(strstr(find("3-5 STAT"), " frame_ms=1.000 "));
    pcsx_profile_set_check(NULL);

    /* Periodic reports every 2 s without ranges. */
    start("");
    log_us = 3000;
    run(2000);
    assert(find("STAT") && strstr(find("STAT"), " frames=2000 "));
    assert(strstr(find("STAT"), " report=0/0us"));
    /* Each report is charged to the next window. */
    run(4000);
    assert(log_count == 4 && strstr(logs[2], " report=6000/6000us"));
    assert(strstr(find("STAT"), portNUM_PROCESSORS > 1 ? " cpu1=50% " : " cpu1=0% "));
    /* Every range start paused card writes; every range end resumed them. */
    assert(card_pauses && card_unpauses >= card_pauses);
    /* A card write still running at the start disturbs the range. */
    card_busy = true;
    start("1-2");
    run(3);
    card_busy = false;
    assert(find("1-2 disturbed by card write"));
    /* A forced store during the range: counted at its end, after the end
       values are taken. */
    card_written = true;
    start("1-2");
    run(3);
    card_written = false;
    assert(find("1-2 disturbed by card write") && unpause_gap >= 2);
    puts("profile ranges OK");
    return 0;
}
