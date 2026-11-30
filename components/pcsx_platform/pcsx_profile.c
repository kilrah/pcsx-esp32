/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_profile.h"
#include "pcsx_control.h"
#include "pcsx_memcard.h"
#include "pcsx_profile_pc.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if !CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
#error "PCSX profiling requires ESP timer runtime statistics"
#endif

struct phase
{
    uint64_t total_us;
    uint32_t count, max_us;
};

/* Frontend GPU waits by call site. */
#define WAIT_SITES 8
struct wait_site
{
    const void *caller;
    bool cond;
    uint32_t count;
    uint64_t total_us;
};

struct window
{
    struct phase phase[PCSX_PROFILE_PHASES];
    uint32_t frames, video, duplicates, audio_frames;
    uint32_t read_calls, read_bytes, seek_calls, disc_errors;
    struct wait_site sites[WAIT_SITES];
    uint32_t other_site_us;
    /* Speaker queue and stretch ratio after each frame; shortages, I2S send
       queue overflows, stretched blocks and their time in the window */
    uint32_t speaker_frames, speaker_ms_total, speaker_ms_min, underruns, overflows;
    uint32_t stretch_blocks, stretch_us, stretch_max_us, ratio_total;
};

static struct window window;
/* Speaker totals at the last frame */
static struct pcsx_board_audio_stats speaker;
static uint32_t code_used, code_size, code_flushes, code_drops, code_compiles;
static uint32_t total_frames, sequence, width, height, fps_millihz, sample_rate, region;
static int64_t start_us;
static pcsx_profile_sink report_sink;
static pcsx_profile_drain drain_output;
static configRUN_TIME_COUNTER_TYPE idle[portNUM_PROCESSORS];
/* Reports always show two cores; a missing core reads 0. */
#define CPUS 2

/* Run time of the busiest tasks in a range. */
#define TASKS 32
#define RANGE_TASKS 10
struct task_time
{
    char name[configMAX_TASK_NAME_LEN];
    uint32_t us;
};
static TaskStatus_t task_start[TASKS];
static UBaseType_t task_start_count;

/* Output events from any task; 32-bit totals cover ranges up to 71 minutes. */
struct output_stat
{
    uint32_t count, total, max;
};
static struct output_stat outputs[PCSX_PROFILE_OUTPUTS];
/* Keeps each event and range snapshot whole; events come from interrupts too. */
static portMUX_TYPE output_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t output_clock;

/* Frame times of a range: the distribution in FRAME_BIN_US steps (the last
   bin holds all longer frames), the worst frames and the worst run of
   FRAME_RUN frames. */
#define FRAME_BIN_US 250
#define FRAME_BINS 512
#define FRAME_RUN 30
#define FRAME_WORST 5
/* What one frame spent: retro_run time and its I/O waits, GPU waits, the
   wait after the frame (pacing and yields), and code blocks translated */
struct frame_cause
{
    uint32_t run_us, io_us, gpu_wait_us, wait_us, compiles;
};
struct frame_times
{
    uint32_t budget_us, max_us, max_frame, p99_us, p999_us, over, run;
    uint32_t worst_run_us, worst_run_frame;
    uint32_t worst_us[FRAME_WORST], worst_frame[FRAME_WORST];
    struct frame_cause worst_cause[FRAME_WORST];
};

/* Frame ranges from CONFIG_PCSX_PROFILE_FRAMES; see measure_frame(). */
#define RANGES 8
static struct range
{
    uint32_t start, end, elapsed;
    unsigned cpu[CPUS];
    bool interrupted, too_long;
    unsigned disturbed, skipped_logs;
    uint32_t watchdogs;
    struct window window;
    /* Sum over all tasks; counters of running tasks lag at both edges. */
    uint64_t task_total_us;
    unsigned task_count;
    bool tasks_unavailable, tasks_changed;
    struct task_time tasks[RANGE_TASKS];
    /* Totals at the start, then the range values. */
    struct output_stat outputs[PCSX_PROFILE_OUTPUTS];
    /* Code cache counters at the start, then the changes; use at the end. */
    uint32_t jit_flushes, jit_drops, jit_compiles, jit_used;
    /* State after the range, from the check hook. */
    bool checked;
    struct pcsx_profile_state state;
    struct frame_times frames;
} ranges[RANGES];
/* The active range's frame times so far */
static uint32_t frame_bins[FRAME_BINS], frame_last[FRAME_RUN], frame_run_sum, frame_count,
        frame_over_run;
static int64_t frame_end_us;
/* Window totals and the compile count at the end of the last frame */
static uint64_t frame_mark_us[PCSX_PROFILE_PHASES];
static uint32_t frame_mark_compiles;
static unsigned range_count, range_next;
/* Orders marks from other tasks with the end of a range. */
static portMUX_TYPE range_lock = portMUX_INITIALIZER_UNLOCKED;
static unsigned active_range = RANGES;
/* Log and screenshot writers, including those waiting for the console. */
static unsigned output_active[2], output_started[2];
/* Dump completion is not reported; later ranges stay disturbed until reboot. */
static uint32_t watchdogs;
/* A range requested at run time: another task fills it (WRITING), the
   frontend task takes it (READY) and owns it until the range ends. */
enum
{
    MEASURE_IDLE,
    MEASURE_WRITING,
    MEASURE_READY,
    MEASURE_ACTIVE
};
#define MEASURE_MAX_FRAMES 1000000
/* Longest wait for a card write at a range start */
#define CARD_WAIT_MS 2000
static unsigned measure_state;
static uint32_t measure_warmup, measure_frames, measure_count;
static pcsx_profile_check check_state;

void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t duration_us)
{
    struct phase *p = &window.phase[phase];
    p->count++;
    p->total_us += duration_us;
    if (duration_us > p->max_us)
        p->max_us = duration_us;
}

void pcsx_profile_output(enum pcsx_profile_output event, uint32_t value)
{
    struct output_stat *stat = &outputs[event];

    portENTER_CRITICAL_SAFE(&output_lock);
    stat->count++;
    stat->total += value;
    if (value > stat->max)
        stat->max = value;
    portEXIT_CRITICAL_SAFE(&output_lock);
}

void pcsx_profile_outputs(enum pcsx_profile_output first, const uint32_t *values, unsigned count)
{
    portENTER_CRITICAL_SAFE(&output_lock);
    for (unsigned i = 0; i < count; i++)
    {
        struct output_stat *stat = &outputs[first + i];

        if (values[i] == PCSX_PROFILE_OUTPUT_NONE)
            continue;
        stat->count++;
        stat->total += values[i];
        if (values[i] > stat->max)
            stat->max = values[i];
    }
    portEXIT_CRITICAL_SAFE(&output_lock);
}

void pcsx_profile_output_clock(uint32_t frame)
{
    __atomic_store_n(&output_clock, frame, __ATOMIC_RELAXED);
}

uint32_t pcsx_profile_output_age(uint32_t frame)
{
    /* A request is made at the end of a frontend frame, before the clock of
       that frame is set. */
    int32_t age = __atomic_load_n(&output_clock, __ATOMIC_RELAXED) - frame;
    return age > 0 ? age : 0;
}

static void sample_outputs(struct output_stat *saved)
{
    portENTER_CRITICAL_SAFE(&output_lock);
    for (unsigned i = 0; i < PCSX_PROFILE_OUTPUTS; i++)
    {
        saved[i] = outputs[i];
        saved[i].max = 0;
        outputs[i].max = 0;
    }
    portEXIT_CRITICAL_SAFE(&output_lock);
}

static void end_outputs(struct output_stat *range)
{
    portENTER_CRITICAL_SAFE(&output_lock);
    for (unsigned i = 0; i < PCSX_PROFILE_OUTPUTS; i++)
    {
        range[i].count = outputs[i].count - range[i].count;
        range[i].total = outputs[i].total - range[i].total;
        range[i].max = outputs[i].max;
    }
    portEXIT_CRITICAL_SAFE(&output_lock);
}

void pcsx_profile_gpu_wait(const void *caller, bool cond, uint32_t duration_us)
{
    for (unsigned i = 0; i < WAIT_SITES; i++)
    {
        struct wait_site *site = &window.sites[i];
        if (!site->caller)
        {
            site->caller = caller;
            site->cond = cond;
        }
        if (site->caller == caller && site->cond == cond)
        {
            site->count++;
            site->total_us += duration_us;
            return;
        }
    }
    window.other_site_us += duration_us;
}

uint64_t pcsx_profile_io_time(void)
{
    return window.phase[PCSX_PROFILE_COPY].total_us
         + window.phase[PCSX_PROFILE_SCALE_WAIT].total_us
         + window.phase[PCSX_PROFILE_SCALE_SUBMIT].total_us
         + window.phase[PCSX_PROFILE_VIDEO_RPC].total_us
         + window.phase[PCSX_PROFILE_INPUT_RPC].total_us
         + window.phase[PCSX_PROFILE_DISC_RPC].total_us;
}

void pcsx_profile_disc(enum pcsx_profile_disc_op op, int result)
{
    if (result < 0)
        window.disc_errors++;
    if (op == PCSX_PROFILE_FILE_READ)
    {
        window.read_calls++;
        if (result > 0)
            window.read_bytes += result;
    }
    if (op == PCSX_PROFILE_FILE_SEEK)
        window.seek_calls++;
}

void pcsx_profile_video(bool duplicate, unsigned w, unsigned h)
{
    if (duplicate)
        window.duplicates++;
    else
    {
        window.video++;
        width = w;
        height = h;
    }
}

void pcsx_profile_audio(unsigned frames)
{
    window.audio_frames += frames;
}

void pcsx_profile_speaker(const struct pcsx_board_audio_stats *stats)
{
    if (!window.speaker_frames++ || stats->queued_ms < window.speaker_ms_min)
        window.speaker_ms_min = stats->queued_ms;
    window.speaker_ms_total += stats->queued_ms;
    window.ratio_total += stats->ratio_milli;
    window.underruns += stats->underruns - speaker.underruns;
    window.overflows += stats->overflows - speaker.overflows;
    window.stretch_blocks += stats->stretch_blocks - speaker.stretch_blocks;
    window.stretch_us += stats->stretch_us - speaker.stretch_us;
    if (stats->stretch_max_us > window.stretch_max_us)
        window.stretch_max_us = stats->stretch_max_us;
    speaker = *stats;
}

void pcsx_profile_av(double fps, double rate, unsigned video_region)
{
    fps_millihz = fps * 1000.0 + 0.5;
    sample_rate = rate + 0.5;
    region = video_region;
}

/* Use of each core since the last sample, in percent. */
static void sample_cpu(uint32_t elapsed, unsigned cpu[CPUS])
{
    memset(cpu, 0, CPUS * sizeof(*cpu));
    for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
    {
        configRUN_TIME_COUNTER_TYPE current = ulTaskGetIdleRunTimeCounterForCore(core);
        uint32_t idle_us = current - idle[core];
        idle[core] = current;
        cpu[core] = elapsed && idle_us < elapsed ? 100 - (uint64_t)idle_us * 100 / elapsed : 0;
    }
}

static void log_window(const char *tag, const struct window *w, uint32_t elapsed,
        const unsigned cpu[CPUS])
{
    char disc[16] = "N/A";
#if !CONFIG_PCSX_PROFILE_NO_DISC
    snprintf(disc, sizeof(disc), "%"PRIu32"B", w->read_bytes);
#endif
    const struct phase *copy = &w->phase[PCSX_PROFILE_COPY];
    const struct phase *scale = &w->phase[PCSX_PROFILE_SCALE];
    const struct phase *scale_wait = &w->phase[PCSX_PROFILE_SCALE_WAIT];
    const struct phase *submit = &w->phase[PCSX_PROFILE_SCALE_SUBMIT];
    const struct phase *reporting = &w->phase[PCSX_PROFILE_REPORT];
    if (elapsed)
        ESP_LOGI("pcsx_profile", "%sSTAT frame_ms=%.3f guest_fps=%.2f speed=%.1f%% "
                "cpu0=%u%% cpu1=%u%% "
                "frames=%"PRIu32" video=%"PRIu32" dupe=%"PRIu32" cd=%s "
                "copy=%"PRIu64"/%"PRIu32"us scale=%"PRIu64"/%"PRIu32"us "
                "scale_wait=%"PRIu64"/%"PRIu32"us scale_submit=%"PRIu64"/%"PRIu32"us "
                "report=%"PRIu64"/%"PRIu32"us", tag,
                w->frames ? elapsed / 1000.0 / w->frames : 0.0,
                w->frames * 1000000.0 / elapsed,
                w->frames * 100000000000.0 / elapsed / fps_millihz,
                cpu[0], cpu[1], w->frames, w->video, w->duplicates, disc,
                copy->count ? copy->total_us / copy->count : 0, copy->max_us,
                scale->count ? scale->total_us / scale->count : 0, scale->max_us,
                scale_wait->count ? scale_wait->total_us / scale_wait->count : 0,
                scale_wait->max_us, submit->count ? submit->total_us / submit->count : 0,
                submit->max_us, reporting->count ? reporting->total_us / reporting->count : 0,
                reporting->max_us);
    if (w->frames)
    {
        /* Milliseconds per executed frame. */
        double ms[PCSX_PROFILE_PHASES];
        for (unsigned i = 0; i < PCSX_PROFILE_PHASES; i++)
            ms[i] = w->phase[i].total_us / 1000.0 / w->frames;
        ESP_LOGI("pcsx_profile", "%sSPLIT run=%.2f core=%.2f cpu=%.2f gte=%.2f gpu=%.2f "
                "spu=%.2f mdec=%.2f cd=%.2f vout=%.2f hw=%.2f rcnt=%.2f io=%.2f "
                "wait=%.2f gpu_wait=%.2f scale_wait=%.2f report=%.2f ms/frame", tag,
                ms[PCSX_PROFILE_RUN], ms[PCSX_PROFILE_CORE], ms[PCSX_PROFILE_CPU],
                ms[PCSX_PROFILE_GTE], ms[PCSX_PROFILE_GPU], ms[PCSX_PROFILE_SPU],
                ms[PCSX_PROFILE_MDEC], ms[PCSX_PROFILE_CD], ms[PCSX_PROFILE_VOUT],
                ms[PCSX_PROFILE_HW], ms[PCSX_PROFILE_RCNT],
                ms[PCSX_PROFILE_RUN] - ms[PCSX_PROFILE_CORE], ms[PCSX_PROFILE_WAIT],
                ms[PCSX_PROFILE_GPU_WAIT], ms[PCSX_PROFILE_SCALE_WAIT],
                ms[PCSX_PROFILE_REPORT]);
    }
    if (w->frames && w->sites[0].caller)
    {
        char text[400];
        int length = 0;
        for (unsigned i = 0; i < WAIT_SITES && w->sites[i].caller; i++)
        {
            const struct wait_site *site = &w->sites[i];
            int added = snprintf(text + length, sizeof(text) - length,
                    " %p/%s=%.2f/%"PRIu32, site->caller, site->cond ? "cond" : "lock",
                    site->total_us / 1000.0 / w->frames, site->count);
            if (added < 0 || (size_t)added >= sizeof(text) - length)
                break;
            length += added;
        }
        ESP_LOGI("pcsx_profile", "%sGPU_WAIT%s other=%.2f ms/frame/count", tag, text,
                w->other_site_us / 1000.0 / w->frames);
    }
    if (w->speaker_frames)
        ESP_LOGI("pcsx_profile", "%sAUDIO queued_ms=%.1f min_ms=%"PRIu32" underruns=%"PRIu32
                " i2s_ovf=%"PRIu32" ratio=%.3f wsola=%"PRIu32" wsola_us=%.1f/%"PRIu32
                " wsola_ms_s=%.2f", tag, (double)w->speaker_ms_total / w->speaker_frames,
                w->speaker_ms_min, w->underruns, w->overflows,
                w->ratio_total / 1000.0 / w->speaker_frames, w->stretch_blocks,
                w->stretch_blocks ? (double)w->stretch_us / w->stretch_blocks : 0.0,
                w->stretch_max_us, elapsed ? w->stretch_us * 1000.0 / elapsed : 0.0);
}

#if !CONFIG_PCSX_PROFILE_NO_JSON
static int format_json(char *json, size_t size, int64_t now, uint32_t elapsed,
        const unsigned cpu[CPUS])
{
    static const char *names[] = {
        "run", "core", "cpu", "gte", "gpu", "spu", "mdec", "cd", "vout", "hw",
        "rcnt", "wait", "gpu_wait", "copy",
        "scale", "scale_wait", "scale_submit", "video_rpc", "input_rpc", "disc_rpc", "report"
    };
    int length = snprintf(json, size,
        "{\"version\":1,\"sequence\":%"PRIu32",\"guest_us\":%"PRId64","
        "\"interval_us\":%"PRIu32",\"frames\":%"PRIu32",\"total_frames\":%"PRIu32","
        "\"video\":%"PRIu32",\"duplicates\":%"PRIu32",\"audio_frames\":%"PRIu32","
        "\"read_calls\":%"PRIu32",\"read_bytes\":%"PRIu32",\"seek_calls\":%"PRIu32","
        "\"disc_errors\":%"PRIu32",\"width\":%"PRIu32",\"height\":%"PRIu32","
        "\"fps_millihz\":%"PRIu32",\"sample_rate\":%"PRIu32",\"region\":%"PRIu32","
        "\"video_output\":%u,\"cpu0\":%u,\"cpu1\":%u,"
        "\"sram_free\":%zu,\"sram_min\":%zu,\"sram_block\":%zu,"
        "\"psram_free\":%zu,\"psram_min\":%zu,\"psram_total\":%zu,"
        "\"stack_free\":%u",
        sequence++, now, elapsed, window.frames, total_frames,
        window.video, window.duplicates, window.audio_frames,
        window.read_calls, window.read_bytes, window.seek_calls, window.disc_errors,
        width, height, fps_millihz, sample_rate, region,
#if CONFIG_PCSX_VIDEO_OUTPUT
        1u,
#else
        0u,
#endif
        cpu[0], cpu[1],
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM), esp_psram_get_size(),
        (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (length < 0 || length >= size)
        return -1;
    for (unsigned i = 0; i < PCSX_PROFILE_PHASES; i++)
    {
        struct phase *p = &window.phase[i];
        int added = snprintf(json + length, size - length,
                ",\"%s\":{\"count\":%"PRIu32",\"total_us\":%"PRIu64",\"max_us\":%"PRIu32"}",
                names[i], p->count, p->total_us, p->max_us);
        if (added < 0 || added >= size - length)
            return -1;
        length += added;
    }
    if (length + 1 >= size)
        return -1;
    json[length++] = '}';
    return length;
}
#endif

static esp_err_t report(int64_t now)
{
    uint32_t elapsed = now - start_us;
    unsigned cpu[CPUS];
    esp_err_t result = ESP_OK;

    sample_cpu(elapsed, cpu);
#if !CONFIG_PCSX_PROFILE_NO_JSON
    char json[3072];
    int length = format_json(json, sizeof(json), now, elapsed, cpu);
    if (length < 0)
        return ESP_ERR_INVALID_SIZE;
#endif
    log_window("", &window, elapsed, cpu);
    memset(&window, 0, sizeof(window));
    start_us = now;
#if !CONFIG_PCSX_PROFILE_NO_JSON
    result = report_sink(json, length);
#endif
    /* Includes sampling, logging and transport; charged to the next window. */
    pcsx_profile_record(PCSX_PROFILE_REPORT, esp_timer_get_time() - now);
    return result;
}

static bool parse_number(const char **text, uint32_t *value)
{
    char *end;
    unsigned long long number;

    if (**text < '0' || **text > '9')
        return false;
    errno = 0;
    number = strtoull(*text, &end, 10);
    if (errno || number > UINT32_MAX)
        return false;
    *value = number;
    *text = end;
    return true;
}

/* Reads "a-b,c-d" ranges in increasing order. Invalid text disables them. */
static void parse_ranges(const char *text)
{
    const char *p = text;

    range_count = range_next = 0;
    memset(ranges, 0, sizeof(ranges));
    while (*p)
    {
        struct range *r = &ranges[range_count];

        if (range_count == RANGES || !parse_number(&p, &r->start) || *p++ != '-'
                || !parse_number(&p, &r->end) || r->end <= r->start
                || (range_count && r->start < r[-1].end) || (*p && (*p++ != ',' || !*p)))
        {
            ESP_LOGW("pcsx_profile", "Invalid frame ranges \"%s\"", text);
            range_count = 0;
            return;
        }
        range_count++;
    }
}

static void log_tasks(const char *tag, const struct range *r)
{
    char text[400] = "";
    int length = 0;

    if (r->tasks_unavailable)
    {
        ESP_LOGW("pcsx_profile", "%sTASKS unavailable", tag);
        return;
    }
    for (unsigned i = 0; i < r->task_count; i++)
    {
        int added = snprintf(text + length, sizeof(text) - length, " %s=%.2f",
                r->tasks[i].name, r->tasks[i].us / 1000.0 / r->window.frames);
        if (added < 0 || (size_t)added >= sizeof(text) - length)
            break;
        length += added;
    }
    ESP_LOGI("pcsx_profile", "%sTASKS%s ms/frame, all=%.1f%% of %u cores%s", tag, text,
            r->task_total_us * 100.0 / r->elapsed / portNUM_PROCESSORS, portNUM_PROCESSORS,
            r->tasks_changed ? ", tasks created or deleted" : "");
}

static void log_outputs(const char *tag, const struct output_stat *o)
{
    const struct output_stat *convert = &o[PCSX_PROFILE_OUT_CONVERT];
    const struct output_stat *convert_age = &o[PCSX_PROFILE_OUT_CONVERT_AGE];
    const struct output_stat *clear = &o[PCSX_PROFILE_OUT_CLEAR];
    const struct output_stat *wait = &o[PCSX_PROFILE_OUT_WAIT];
    const struct output_stat *blit = &o[PCSX_PROFILE_OUT_BLIT];
    const struct output_stat *run = &o[PCSX_PROFILE_OUT_BLIT_RUN];
    const struct output_stat *submit = &o[PCSX_PROFILE_OUT_SUBMIT];
    const struct output_stat *sent = &o[PCSX_PROFILE_OUT_SENT_AGE];

    ESP_LOGI("pcsx_profile", "%sOUTPUT convert=%"PRIu32" %"PRIu32"/%"PRIu32"us "
            "age=%.2f/%"PRIu32" wait=%"PRIu32"/%"PRIu32"us "
            "clear=%"PRIu32" %"PRIu32"/%"PRIu32"us "
            "blit=%"PRIu32" %"PRIu32"/%"PRIu32"us run=%"PRIu32"/%"PRIu32"us drop=%"PRIu32" "
            "submit=%"PRIu32" %"PRIu32"/%"PRIu32"us "
            "lcd_drop=%"PRIu32" sent=%"PRIu32" age=%.2f/%"PRIu32" frames", tag,
            convert->count, convert->total / convert->count, convert->max,
            convert_age->count ? (double)convert_age->total / convert_age->count : 0.0,
            convert_age->max, wait->count ? wait->total / wait->count : 0, wait->max,
            clear->count, clear->count ? clear->total / clear->count : 0,
            clear->max, blit->count, blit->count ? blit->total / blit->count : 0, blit->max,
            run->count ? run->total / run->count : 0, run->max,
            o[PCSX_PROFILE_OUT_DROP].count,
            submit->count, submit->count ? submit->total / submit->count : 0, submit->max,
            o[PCSX_PROFILE_OUT_LCD_DROP].count, sent->count,
            sent->count ? (double)sent->total / sent->count : 0.0, sent->max);
}

static void log_ranges(void)
{
    static const char *events[] = {"input", "screenshot", "command", "log"};

    for (unsigned i = 0; i < range_count; i++)
    {
        const struct range *r = &ranges[i];
        char tag[32];
        snprintf(tag, sizeof(tag), "%"PRIu32"-%"PRIu32" ", r->start, r->end);
        if (r->interrupted)
        {
            ESP_LOGW("pcsx_profile", "%sinterrupted by a stop", tag);
            continue;
        }
        if (r->too_long)
        {
            ESP_LOGW("pcsx_profile", "%sexceeds the 32-bit runtime counter interval", tag);
            continue;
        }
        for (unsigned e = 0; e < sizeof(events) / sizeof(events[0]); e++)
            if (r->disturbed & 1u << e)
                ESP_LOGW("pcsx_profile", "%sdisturbed by %s", tag, events[e]);
        if (r->disturbed & PCSX_PROFILE_CARD)
            ESP_LOGW("pcsx_profile", "%sdisturbed by card write", tag);
        if (r->disturbed & PCSX_PROFILE_WATCHDOG)
            ESP_LOGW("pcsx_profile", "%sdisturbed by watchdog (%"PRIu32" since boot)",
                    tag, r->watchdogs);
        if (r->skipped_logs)
            ESP_LOGI("pcsx_profile", "%sskipped %u logs", tag, r->skipped_logs);
        log_window(tag, &r->window, r->elapsed, r->cpu);
        const struct frame_times *f = &r->frames;
        if (f->max_us)
        {
            char worst[96], why[224];
            int len = 0, why_len = 0;
            for (unsigned w = 0; w < FRAME_WORST && f->worst_us[w]; w++)
            {
                const struct frame_cause *c = &f->worst_cause[w];
                len += snprintf(worst + len, sizeof(worst) - len, "%s%"PRIu32":%.2f",
                        w ? "," : "", f->worst_frame[w], f->worst_us[w] / 1000.0);
                why_len += snprintf(why + why_len, sizeof(why) - why_len,
                        "%s%.2f:%.2f:%.2f:%.2f:%"PRIu32, w ? "," : "", c->run_us / 1000.0,
                        c->io_us / 1000.0, c->gpu_wait_us / 1000.0, c->wait_us / 1000.0,
                        c->compiles);
            }
            ESP_LOGI("pcsx_profile", "%sFRAMES budget=%.2f max=%.2f max_frame=%"PRIu32
                    " p99=%.2f p999=%.2f over=%"PRIu32" run=%"PRIu32" worst30=%.2f"
                    " worst30_frame=%"PRIu32" worst=%s worst_why=%s", tag,
                    f->budget_us / 1000.0, f->max_us / 1000.0, f->max_frame, f->p99_us / 1000.0,
                    f->p999_us / 1000.0, f->over, f->run, f->worst_run_us / 1000.0,
                    f->worst_run_frame, len ? worst : "-", why_len ? why : "-");
        }
        if (r->window.frames && r->elapsed)
            log_tasks(tag, r);
        if (code_size)
            ESP_LOGI("pcsx_profile", "%sJIT code=%"PRIu32"/%"PRIu32"KiB flushes=+%"PRIu32
                    " compiles=+%"PRIu32" drops=+%"PRIu32, tag, r->jit_used / 1024,
                    code_size / 1024, r->jit_flushes, r->jit_compiles, r->jit_drops);
        if (r->checked && r->state.mdec)
            ESP_LOGI("pcsx_profile", "%sCRC vram=%08"PRIx32" ram=%08"PRIx32" mdec=%08"PRIx32
                    " mdec_bytes=%"PRIu64, tag, r->state.vram_crc, r->state.ram_crc,
                    r->state.mdec_sum, r->state.mdec_bytes);
        else if (r->checked)
            ESP_LOGI("pcsx_profile", "%sCRC vram=%08"PRIx32" ram=%08"PRIx32, tag,
                    r->state.vram_crc, r->state.ram_crc);
        pcsx_profile_pc_log(tag, i);
        if (r->outputs[PCSX_PROFILE_OUT_CONVERT].count)
            log_outputs(tag, r->outputs);
        const struct output_stat *yield = &r->outputs[PCSX_PROFILE_OUT_GPU_YIELD];
        if (yield->count)
            ESP_LOGI("pcsx_profile", "%sGPU_YIELD %"PRIu32" %"PRIu32"/%"PRIu32"us", tag,
                    yield->count, yield->total / yield->count, yield->max);
        const struct output_stat *window = &r->outputs[PCSX_PROFILE_OUT_VRAM_WINDOW];
        const struct output_stat *change = &r->outputs[PCSX_PROFILE_OUT_VRAM_CHANGE];
        const struct output_stat *off_wait = &r->outputs[PCSX_PROFILE_OUT_VRAM_OFF_WAIT];
        if (window->count || change->count)
            ESP_LOGI("pcsx_profile", "%sVRAM_PREFETCH windows=%"PRIu32" on=%"PRIu32
                    " changes=%"PRIu32" %"PRIu32"/%"PRIu32"us off_wait=%"PRIu32"/%"PRIu32"us",
                    tag, window->count, window->total, change->count,
                    change->count ? change->total / change->count : 0, change->max,
                    off_wait->count ? off_wait->total / off_wait->count : 0, off_wait->max);
        const struct output_stat *ov = &r->outputs[PCSX_PROFILE_OUT_OVERLAP];
        if (ov->count)
        {
            const struct output_stat *dma = &r->outputs[PCSX_PROFILE_OUT_OVERLAP_DMA];
            const struct output_stat *cmds = &r->outputs[PCSX_PROFILE_OUT_OVERLAP_CMDS];
            const struct output_stat *words = &r->outputs[PCSX_PROFILE_OUT_OVERLAP_WORDS];
            const struct output_stat *end = &r->outputs[PCSX_PROFILE_OUT_OVERLAP_END];
            const struct output_stat *helper = &r->outputs[PCSX_PROFILE_OUT_FLIP_HELPER];
            ESP_LOGI("pcsx_profile", "%sOVERLAP fields=%"PRIu32" time=%"PRIu32"/%"PRIu32"us dma=%"
                    PRIu32"/%"PRIu32"us cmds=%"PRIu32"/%"PRIu32" words=%"PRIu32"/%"PRIu32
                    " end done=%"PRIu32" draw=%"PRIu32" queue=%"PRIu32" empty=%"PRIu32
                    " exit=%"PRIu32, tag, ov->count, ov->total / ov->count, ov->max,
                    dma->count ? dma->total / dma->count : 0, dma->max,
                    cmds->total / ov->count, cmds->max, words->total / ov->count, words->max,
                    end[0].count, end[1].count, end[2].count, end[3].count, end[4].count);
            if (helper->count)
            {
                const struct output_stat *span = &r->outputs[PCSX_PROFILE_OUT_FLIP_HELPER_SPAN];
                const struct output_stat *hw = &r->outputs[PCSX_PROFILE_OUT_FLIP_HELPER_WAIT];
                ESP_LOGI("pcsx_profile", "%sFLIP_HELPER jobs=%"PRIu32" busy=%"PRIu32"/%"PRIu32
                        "us span=%"PRIu32"/%"PRIu32"us finish_wait=%"PRIu32"/%"PRIu32"us", tag,
                        helper->count, helper->total / helper->count, helper->max,
                        span->total / helper->count, span->max, hw->total / helper->count,
                        hw->max);
            }
        }
        const struct output_stat *hold = &r->outputs[PCSX_PROFILE_OUT_PACE_HOLD];
        if (hold->count)
        {
            const struct output_stat *pw = &r->outputs[PCSX_PROFILE_OUT_PACE_WAIT];
            const struct output_stat *idle = &r->outputs[PCSX_PROFILE_OUT_PACE_IDLE];
            const struct output_stat *raw = &r->outputs[PCSX_PROFILE_OUT_PACE_RAW];
            ESP_LOGI("pcsx_profile", "%sPACE frames=%"PRIu32" hold=%"PRIu32"/%"PRIu32"us flip_wait=%"PRIu32
                    "/%"PRIu32"us late=%"PRIu32" zero=%"PRIu32" cap=%"PRIu32" gpu_idle=%"PRIu32"/%"PRIu32
                    "us idle_frames=%"PRIu32" run_wait=%"PRIu32"/%"PRIu32"us over=%"PRIu32"/%"PRIu32
                    "us over_frames=%"PRIu32" ceiled=%"PRIu32" hold_idle=%"PRIu32"/%"PRIu32"us hold_idle_frames=%"
                    PRIu32, tag, hold->count,
                    hold->total / hold->count, hold->max, pw->count ? pw->total / pw->count : 0, pw->max,
                    r->outputs[PCSX_PROFILE_OUT_PACE_LATE].count, r->outputs[PCSX_PROFILE_OUT_PACE_ZERO].count,
                    r->outputs[PCSX_PROFILE_OUT_PACE_CAP].count, idle->total / hold->count, idle->max,
                    idle->count, raw->count ? raw->total / raw->count : 0, raw->max,
                    r->outputs[PCSX_PROFILE_OUT_PACE_OVER].count
                        ? r->outputs[PCSX_PROFILE_OUT_PACE_OVER].total / r->outputs[PCSX_PROFILE_OUT_PACE_OVER].count : 0,
                    r->outputs[PCSX_PROFILE_OUT_PACE_OVER].max, r->outputs[PCSX_PROFILE_OUT_PACE_OVER].count,
                    r->outputs[PCSX_PROFILE_OUT_PACE_CEILED].count,
                    r->outputs[PCSX_PROFILE_OUT_PACE_HOLD_IDLE].total / hold->count,
                    r->outputs[PCSX_PROFILE_OUT_PACE_HOLD_IDLE].max,
                    r->outputs[PCSX_PROFILE_OUT_PACE_HOLD_IDLE].count);
        }
        const struct output_stat *hw = &r->outputs[PCSX_PROFILE_OUT_CONVERT_HW];
        if (hw->total)
            ESP_LOGI("pcsx_profile", "%sCONVERT_HW %"PRIu32" of %"PRIu32" frames", tag,
                    hw->total, hw->count);
    }
}

/* Snapshot of task run time at a range start. */
static void sample_tasks(void)
{
    configRUN_TIME_COUNTER_TYPE total;

    task_start_count = uxTaskGetSystemState(task_start, TASKS, &total);
}

/* Keeps the busiest tasks since sample_tasks(). */
static void end_tasks(struct range *r)
{
    static TaskStatus_t now[TASKS];
    configRUN_TIME_COUNTER_TYPE total;
    UBaseType_t count = uxTaskGetSystemState(now, TASKS, &total);

    UBaseType_t matched = 0;

    r->task_total_us = r->task_count = 0;
    r->tasks_changed = false;
    /* The array is too small or the start snapshot failed. */
    r->tasks_unavailable = !count || !task_start_count;
    if (r->tasks_unavailable)
        return;
    for (UBaseType_t i = 0; i < count; i++)
    {
        uint32_t us = now[i].ulRunTimeCounter;
        bool found = false;
        /* A new task can reuse the handle of a deleted one. */
        for (UBaseType_t j = 0; j < task_start_count && !found; j++)
            if (task_start[j].xHandle == now[i].xHandle
                    && task_start[j].xTaskNumber == now[i].xTaskNumber)
            {
                us -= task_start[j].ulRunTimeCounter;
                found = true;
            }
        if (found)
            matched++;
        else
            r->tasks_changed = true;
        r->task_total_us += us;
        unsigned k = r->task_count < RANGE_TASKS ? r->task_count++ : RANGE_TASKS;
        while (k > 0 && r->tasks[k - 1].us < us)
        {
            if (k < RANGE_TASKS)
                r->tasks[k] = r->tasks[k - 1];
            k--;
        }
        if (k < RANGE_TASKS)
        {
            strlcpy(r->tasks[k].name, now[i].pcTaskName, sizeof(r->tasks[k].name));
            r->tasks[k].us = us;
        }
    }
    if (matched != task_start_count)
        r->tasks_changed = true;
}

static void reset_window(void)
{
    memset(&window, 0, sizeof(window));
    start_us = esp_timer_get_time();
    for (unsigned core = 0; core < portNUM_PROCESSORS; core++)
        idle[core] = ulTaskGetIdleRunTimeCounterForCore(core);
}

static void frames_begin(struct frame_times *f)
{
    memset(frame_bins, 0, sizeof(frame_bins));
    memset(frame_last, 0, sizeof(frame_last));
    frame_run_sum = frame_count = frame_over_run = 0;
    memset(f, 0, sizeof(*f));
    uint32_t rate = __atomic_load_n(&fps_millihz, __ATOMIC_RELAXED);
    f->budget_us = rate ? 1000000000u / rate : 16683;
}

/* One frame of us ending the frame numbered frame */
static void frames_add(struct frame_times *f, uint32_t us, uint32_t frame,
        const struct frame_cause *cause)
{
    unsigned bin = us / FRAME_BIN_US;
    frame_bins[bin < FRAME_BINS ? bin : FRAME_BINS - 1]++;
    if (us > f->max_us)
    {
        f->max_us = us;
        f->max_frame = frame;
    }
    frame_over_run = us > f->budget_us ? frame_over_run + 1 : 0;
    f->over += us > f->budget_us;
    if (frame_over_run > f->run)
        f->run = frame_over_run;
    unsigned slot = frame_count % FRAME_RUN;
    frame_run_sum += us - frame_last[slot];
    frame_last[slot] = us;
    if (++frame_count >= FRAME_RUN && frame_run_sum > f->worst_run_us)
    {
        f->worst_run_us = frame_run_sum;
        f->worst_run_frame = frame - (FRAME_RUN - 1);
    }
    for (unsigned i = 0; i < FRAME_WORST; i++)
        if (us > f->worst_us[i])
        {
            memmove(&f->worst_us[i + 1], &f->worst_us[i],
                    (FRAME_WORST - 1 - i) * sizeof(f->worst_us[0]));
            memmove(&f->worst_frame[i + 1], &f->worst_frame[i],
                    (FRAME_WORST - 1 - i) * sizeof(f->worst_frame[0]));
            memmove(&f->worst_cause[i + 1], &f->worst_cause[i],
                    (FRAME_WORST - 1 - i) * sizeof(f->worst_cause[0]));
            f->worst_us[i] = us;
            f->worst_frame[i] = frame;
            f->worst_cause[i] = *cause;
            break;
        }
}

/* The upper edge of the bin holding the given share (per mille) of frames;
   the longest frame when that is the last bin */
static uint32_t frames_share(const struct frame_times *f, unsigned per_mille)
{
    uint32_t need = ((uint64_t)frame_count * per_mille + 999) / 1000, seen = 0;

    for (unsigned bin = 0; bin < FRAME_BINS - 1; bin++)
        if ((seen += frame_bins[bin]) >= need)
            return (bin + 1) * FRAME_BIN_US < f->max_us ? (bin + 1) * FRAME_BIN_US : f->max_us;
    return f->max_us;
}

static void frames_end(struct frame_times *f)
{
    f->p99_us = frames_share(f, 990);
    f->p999_us = frames_share(f, 999);
    f->worst_run_us = frame_count >= FRAME_RUN ? f->worst_run_us / FRAME_RUN : 0;
}

/* Earlier output is sent first; logs stop until the range ends. */
static void begin_range(void)
{
    unsigned active[2], started[2];
    bool begun = false;

    portENTER_CRITICAL(&range_lock);
    memcpy(active, output_active, sizeof(active));
    memcpy(started, output_started, sizeof(started));
    portEXIT_CRITICAL(&range_lock);
    if (drain_output)
        drain_output();
    /* No card write starts in a range; one still running disturbs it. */
    bool card_idle = pcsx_memcard_pause(CARD_WAIT_MS);
    sample_tasks();
    sample_outputs(ranges[range_next].outputs);
    ranges[range_next].jit_flushes = code_flushes;
    ranges[range_next].jit_drops = code_drops;
    ranges[range_next].jit_compiles = code_compiles;
    portENTER_CRITICAL(&range_lock);
    if (total_frames == ranges[range_next].start)
    {
        begun = true;
        active_range = range_next;
        if (!card_idle)
            ranges[active_range].disturbed |= PCSX_PROFILE_CARD;
        for (unsigned i = 0; i < 2; i++)
            if (active[i] || output_active[i] || started[i] != output_started[i])
                ranges[active_range].disturbed |= i ? PCSX_PROFILE_SCREENSHOT : PCSX_PROFILE_LOG;
    }
    portEXIT_CRITICAL(&range_lock);
    if (begun)
        pcsx_profile_pc_begin(range_next);
    else
        pcsx_memcard_unpause();
    reset_window();
    frames_begin(&ranges[range_next].frames);
    memset(frame_mark_us, 0, sizeof(frame_mark_us));
    frame_mark_compiles = code_compiles;
    frame_end_us = esp_timer_get_time();
}

/* Takes a requested range between frames; the next frame is the first one
   counted. After a stop and a load, that is the first frame after the load,
   as with a boot load of the same range. */
static void start_measure(void)
{
    struct range *r = &ranges[0];

    if (range_count || __atomic_load_n(&measure_state, __ATOMIC_ACQUIRE) != MEASURE_READY)
        return;
    memset(ranges, 0, sizeof(ranges));
    r->start = total_frames + measure_warmup;
    r->end = r->start + measure_frames;
    range_count = 1;
    range_next = 0;
    __atomic_store_n(&measure_state, MEASURE_ACTIVE, __ATOMIC_RELAXED);
    ESP_LOGI("pcsx_profile", "Measure %"PRIu32": frames %"PRIu32"-%"PRIu32,
            ++measure_count, r->start, r->end);
    pcsx_profile_pc_init(1);
    if (!measure_warmup)
        begin_range();
}

/* The cause values of the frame that just ended; moves the marks */
static void frame_cause(struct frame_cause *cause)
{
    uint64_t now[PCSX_PROFILE_PHASES];

    for (unsigned i = 0; i < PCSX_PROFILE_PHASES; i++)
        now[i] = window.phase[i].total_us;
    uint32_t run = now[PCSX_PROFILE_RUN] - frame_mark_us[PCSX_PROFILE_RUN];
    uint32_t core = now[PCSX_PROFILE_CORE] - frame_mark_us[PCSX_PROFILE_CORE];
    *cause = (struct frame_cause){
        .run_us = run,
        .io_us = run - core,
        .gpu_wait_us = now[PCSX_PROFILE_GPU_WAIT] - frame_mark_us[PCSX_PROFILE_GPU_WAIT],
        .wait_us = now[PCSX_PROFILE_WAIT] - frame_mark_us[PCSX_PROFILE_WAIT],
        .compiles = code_compiles - frame_mark_compiles,
    };
    memcpy(frame_mark_us, now, sizeof(now));
    frame_mark_compiles = code_compiles;
}

/* Keeps one window per range and logs nothing until the last range ends,
   then stops the game or takes a waiting request. Frames after start, up to
   end, are counted. */
static void measure_frame(int64_t now)
{
    struct range *r = &ranges[range_next];

    if (active_range < RANGES)
    {
        struct frame_cause cause;
        frame_cause(&cause);
        frames_add(&ranges[active_range].frames, now - frame_end_us, total_frames, &cause);
    }
    frame_end_us = now;
    if (total_frames == r->end)
    {
        frames_end(&r->frames);
        pcsx_profile_pc_end();
        portENTER_CRITICAL(&range_lock);
        active_range = RANGES;
        portEXIT_CRITICAL(&range_lock);
        /* Longer intervals cannot distinguish idle counter wraps. */
        int64_t elapsed = now - start_us;
        r->too_long = elapsed > UINT32_MAX;
        if (!r->too_long)
        {
            r->elapsed = elapsed;
            sample_cpu(r->elapsed, r->cpu);
            r->window = window;
            end_tasks(r);
            end_outputs(r->outputs);
        }
        r->jit_flushes = code_flushes - r->jit_flushes;
        r->jit_drops = code_drops - r->jit_drops;
        r->jit_compiles = code_compiles - r->jit_compiles;
        r->jit_used = code_used;
        /* Card writes resume after the range's values are taken. */
        if (pcsx_memcard_unpause())
            r->disturbed |= PCSX_PROFILE_CARD;
        /* After the elapsed time is taken; a next range begins after it. */
        r->checked = check_state != NULL;
        if (check_state)
            check_state(&r->state);
        r->watchdogs = __atomic_load_n(&watchdogs, __ATOMIC_RELAXED);
        if (r->watchdogs)
            r->disturbed |= PCSX_PROFILE_WATCHDOG;
        bool last = ++range_next == range_count;
        if (last)
        {
            ESP_LOGI("pcsx_profile", "Measured %u frame ranges", range_count);
            log_ranges();
            range_count = 0;
            reset_window();
            unsigned active = MEASURE_ACTIVE;
            __atomic_compare_exchange_n(&measure_state, &active, MEASURE_IDLE, false,
                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            /* Stop before checking for a request, so a concurrent resume is not lost. */
            pcsx_control_set_running(false);
            if (__atomic_load_n(&measure_state, __ATOMIC_ACQUIRE) == MEASURE_READY)
            {
                pcsx_control_set_running(true);
                start_measure();
            }
            return;
        }
        r++;
    }
    if (total_frames == r->start)
        begin_range();
}

void pcsx_profile_reset_window(void)
{
    if (range_count && total_frames > ranges[range_next].start)
    {
        ranges[range_next].interrupted = true;
        pcsx_profile_pc_end();
    }
    if (range_count && total_frames == ranges[range_next].start)
    {
        begin_range();
        return;
    }
    reset_window();
    start_measure();
}

esp_err_t pcsx_profile_start(pcsx_profile_sink sink, pcsx_profile_drain drain)
{
    report_sink = sink;
    drain_output = drain;
    pcsx_profile_pc_end();
    portENTER_CRITICAL(&range_lock);
    active_range = RANGES;
    portEXIT_CRITICAL(&range_lock);
    pcsx_memcard_unpause();
    __atomic_store_n(&total_frames, 0, __ATOMIC_RELAXED);
    sequence = width = height = 0;
    parse_ranges(CONFIG_PCSX_PROFILE_FRAMES);
    if (range_count)
    {
        ESP_LOGI("pcsx_profile", "Measuring frame ranges %s", CONFIG_PCSX_PROFILE_FRAMES);
        pcsx_profile_pc_init(range_count);
        begin_range();
        return ESP_OK;
    }
    reset_window();
    return report(start_us);
}

uint32_t pcsx_profile_frame_count(void)
{
    return __atomic_load_n(&total_frames, __ATOMIC_RELAXED);
}

/* Written by the frontend task only. The lock masks interrupts on its
   core, so neither side is preempted while it holds it. */
static portMUX_TYPE progress_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t progress_frames, progress_interruptions;
static int64_t progress_us;
static uint32_t skipped_frames;

void pcsx_profile_skipped_add(uint32_t frames)
{
    __atomic_fetch_add(&skipped_frames, frames, __ATOMIC_RELAXED);
}

uint32_t pcsx_profile_skipped(void)
{
    return __atomic_load_n(&skipped_frames, __ATOMIC_RELAXED);
}

/* Interruptions not yet published: they go out with the next frame end */
static uint32_t interruptions_pending;

static void progress_write(uint32_t frames, int64_t now, uint32_t interruptions)
{
    portENTER_CRITICAL(&progress_lock);
    progress_frames = frames;
    progress_us = now;
    progress_interruptions = interruptions;
    portEXIT_CRITICAL(&progress_lock);
}

uint32_t pcsx_profile_progress(int64_t *last_us, uint32_t *interruptions)
{
    portENTER_CRITICAL(&progress_lock);
    uint32_t frames = progress_frames;
    *last_us = progress_us;
    *interruptions = progress_interruptions;
    portEXIT_CRITICAL(&progress_lock);
    return frames;
}

void pcsx_profile_interrupted(void)
{
    interruptions_pending++;
}

uint32_t pcsx_profile_rate_millihz(void)
{
    return __atomic_load_n(&fps_millihz, __ATOMIC_RELAXED);
}

void pcsx_profile_code_cache(uint32_t used, uint32_t size, uint32_t flushes, uint32_t drops,
        uint32_t compiles)
{
    __atomic_store_n(&code_used, used, __ATOMIC_RELAXED);
    __atomic_store_n(&code_size, size, __ATOMIC_RELAXED);
    __atomic_store_n(&code_flushes, flushes, __ATOMIC_RELAXED);
    code_drops = drops;
    code_compiles = compiles;
}

uint32_t pcsx_profile_code_cache_usage(uint32_t *used, uint32_t *flushes)
{
    *used = __atomic_load_n(&code_used, __ATOMIC_RELAXED);
    *flushes = __atomic_load_n(&code_flushes, __ATOMIC_RELAXED);
    return __atomic_load_n(&code_size, __ATOMIC_RELAXED);
}

void pcsx_profile_set_check(pcsx_profile_check check)
{
    check_state = check;
}

bool pcsx_profile_measure(uint32_t warmup, uint32_t frames)
{
    unsigned idle = MEASURE_IDLE;

    if (!frames || warmup > MEASURE_MAX_FRAMES || frames > MEASURE_MAX_FRAMES
            || !__atomic_compare_exchange_n(&measure_state, &idle, MEASURE_WRITING, false,
                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return false;
    measure_warmup = warmup;
    measure_frames = frames;
    __atomic_store_n(&measure_state, MEASURE_READY, __ATOMIC_RELEASE);
    return true;
}

esp_err_t pcsx_profile_frame(void)
{
    window.frames++;
    __atomic_store_n(&total_frames, total_frames + 1, __ATOMIC_RELAXED);
    int64_t now = esp_timer_get_time();
    /* An interruption is published with the end of the first frame after it,
       so a reader never pairs the new count with a time from before it. */
    progress_write(total_frames, now,
            progress_interruptions + interruptions_pending);
    interruptions_pending = 0;
    if (range_count)
    {
        measure_frame(now);
        return ESP_OK;
    }
    esp_err_t result = now - start_us >= 2000000 ? report(now) : ESP_OK;
    start_measure();
    return result;
}

bool pcsx_profile_quiet(void)
{
    portENTER_CRITICAL(&range_lock);
    bool active = active_range < RANGES;
    portEXIT_CRITICAL(&range_lock);
    return active;
}

/* Caller holds range_lock. */
static void mark_range(unsigned events, unsigned skipped)
{
    if (active_range < RANGES)
    {
        ranges[active_range].disturbed |= events;
        ranges[active_range].skipped_logs += skipped;
    }
}

void pcsx_profile_skip_log(void)
{
    portENTER_CRITICAL(&range_lock);
    mark_range(0, 1);
    portEXIT_CRITICAL(&range_lock);
}

void pcsx_profile_disturb(enum pcsx_profile_disturbance event)
{
    portENTER_CRITICAL(&range_lock);
    mark_range(event, 0);
    portEXIT_CRITICAL(&range_lock);
}

void pcsx_profile_watchdog(void)
{
    __atomic_fetch_add(&watchdogs, 1, __ATOMIC_RELAXED);
}

void pcsx_profile_output_begin(bool screenshot)
{
    portENTER_CRITICAL(&range_lock);
    output_active[screenshot]++;
    output_started[screenshot]++;
    mark_range(screenshot ? PCSX_PROFILE_SCREENSHOT : PCSX_PROFILE_LOG, 0);
    portEXIT_CRITICAL(&range_lock);
}

void pcsx_profile_output_end(bool screenshot)
{
    portENTER_CRITICAL(&range_lock);
    mark_range(screenshot ? PCSX_PROFILE_SCREENSHOT : PCSX_PROFILE_LOG, 0);
    output_active[screenshot]--;
    portEXIT_CRITICAL(&range_lock);
}
