/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Program counter samples in frame ranges. The assist_debug module records
   each core's PC in real time. A timer interrupt on the other core reads it,
   so the sampled core runs no profiling code. */

#include "pcsx_profile_pc.h"
#include "pcsx_profile_calls.h"

#if CONFIG_PCSX_PROFILE_PC

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gptimer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/assist_debug_reg.h"
#include "soc/soc.h"

#define TAG "pcsx_profile"
#define CPUS 2
#define PERIOD_US (1000000 / CONFIG_PCSX_PROFILE_PC_HZ)
#define SLOT_BITS 12
#define SLOTS (1u << SLOT_BITS)
#define PROBES 32
/* Pairs per log line */
#define LINE_PCS 8

#if CONFIG_PCSX_PROFILE_PC_CPU1
#define TARGETS 2
#else
#define TARGETS 1
#endif

struct slot
{
    uint32_t pc, count;
};

/* Samples of one core in one range. While attached, only the interrupt that
   samples this core writes it. */
struct table
{
    uint32_t samples;
    /* PCs in PSRAM outside the application code: generated code */
    uint32_t generated;
    /* PC 0: the record was not available */
    uint32_t zero;
    /* PCs that found no free slot */
    uint32_t lost;
    uint32_t used;
    struct slot slot[SLOTS];
};

/* Application code; PSRAM code outside it is generated. */
extern char _text_start[], _text_end[];

/* Indexed by the sampled core; the timer interrupt runs on the other core. */
static gptimer_handle_t timers[TARGETS];
/* The attached table. The lock keeps it in use until the interrupt has
   finished with it; gptimer_stop() does not wait for a running or pending
   interrupt. */
static struct table *current[TARGETS];
static portMUX_TYPE locks[TARGETS] = {[0 ... TARGETS - 1] = portMUX_INITIALIZER_UNLOCKED};
static struct table *tables;
static unsigned table_ranges;
static bool running;

static void add_sample(struct table *t, uint32_t pc)
{
    uint32_t i;

    t->samples++;
    if (!pc)
    {
        t->zero++;
        return;
    }
    if (pc >= SOC_EXTRAM_LOW && pc < SOC_EXTRAM_HIGH
            && (pc < (uintptr_t)_text_start || pc >= (uintptr_t)_text_end))
    {
        t->generated++;
        return;
    }
    i = pc * 2654435761u >> (32 - SLOT_BITS);
    for (unsigned n = 0; n < PROBES; n++, i = (i + 1) & (SLOTS - 1))
    {
        struct slot *s = &t->slot[i];

        if (s->pc == pc)
        {
            s->count++;
            return;
        }
        if (!s->pc)
        {
            s->pc = pc;
            s->count = 1;
            t->used++;
            return;
        }
    }
    t->lost++;
}

static bool on_alarm(gptimer_handle_t timer, const gptimer_alarm_event_data_t *event,
        void *arg)
{
    unsigned core = (uintptr_t)arg;
    uint32_t pc = REG_READ(core ? ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC_REG
            : ASSIST_DEBUG_CORE_0_RCD_PDEBUGPC_REG);

    (void)timer;
    (void)event;
    portENTER_CRITICAL_ISR(&locks[core]);
    if (current[core])
        add_sample(current[core], pc);
    portEXIT_CRITICAL_ISR(&locks[core]);
    return false;
}

static esp_err_t new_timer(unsigned core)
{
    const gptimer_config_t config = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
    };
    const gptimer_alarm_config_t alarm = {
        .alarm_count = PERIOD_US,
        .flags.auto_reload_on_alarm = true,
    };
    const gptimer_event_callbacks_t callbacks = {.on_alarm = on_alarm};
    gptimer_handle_t timer;
    esp_err_t err = gptimer_new_timer(&config, &timer);

    if (err != ESP_OK)
        return err;
    /* The interrupt goes to the core that registers the callback. */
    err = gptimer_set_alarm_action(timer, &alarm);
    if (err == ESP_OK)
        err = gptimer_register_event_callbacks(timer, &callbacks, (void *)(uintptr_t)core);
    if (err == ESP_OK)
        err = gptimer_enable(timer);
    if (err != ESP_OK)
    {
        gptimer_del_timer(timer);
        return err;
    }
    timers[core] = timer;
    return ESP_OK;
}

static void attach(unsigned core, struct table *t)
{
    portENTER_CRITICAL(&locks[core]);
    current[core] = t;
    portEXIT_CRITICAL(&locks[core]);
}

struct setup
{
    unsigned core;
    SemaphoreHandle_t done;
    esp_err_t err;
};

/* Runs on the core that samples setup->core. */
static void setup_task(void *arg)
{
    struct setup *setup = arg;

    setup->err = new_timer(setup->core);
    xSemaphoreGive(setup->done);
    vTaskDelete(NULL);
}

/* Makes the missing timers, each from a task on the core of its interrupt. */
static esp_err_t new_timers(void)
{
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    esp_err_t err = ESP_OK;

    if (!done)
    {
        ESP_LOGW(TAG, "PC samples off: no semaphore");
        return ESP_ERR_NO_MEM;
    }
    for (unsigned core = 0; core < TARGETS && err == ESP_OK; core++)
    {
        struct setup setup = {core, done, ESP_FAIL};

        if (timers[core])
            continue;
        if (xTaskCreatePinnedToCore(setup_task, "pcsx_pc", 3072, &setup,
                uxTaskPriorityGet(NULL), NULL, core ^ 1) != pdPASS)
            setup.err = ESP_ERR_NO_MEM;
        else
            xSemaphoreTake(done, portMAX_DELAY);
        if (setup.err != ESP_OK)
            ESP_LOGW(TAG, "PC samples off: CPU%u timer: %s", core, esp_err_to_name(setup.err));
        err = setup.err;
    }
    vSemaphoreDelete(done);
    return err;
}

void pcsx_profile_pc_init(unsigned ranges)
{
    pcsx_profile_pc_end();
    free(tables);
    tables = heap_caps_calloc(ranges * TARGETS, sizeof(*tables), MALLOC_CAP_SPIRAM);
    table_ranges = tables ? ranges : 0;
    if (!tables)
    {
        ESP_LOGW(TAG, "PC samples off: no memory for %u ranges", ranges);
        return;
    }
    if (new_timers() != ESP_OK)
    {
        free(tables);
        tables = NULL;
        table_ranges = 0;
    }
}

void pcsx_profile_pc_begin(unsigned range)
{
    pcsx_profile_pc_end();
    if (range >= table_ranges)
        return;
    for (unsigned core = 0; core < TARGETS; core++)
    {
        struct table *t = &tables[range * TARGETS + core];

        memset(t, 0, sizeof(*t));
        attach(core, t);
        /* Half a period apart, so one interrupt does not sample the other. */
        gptimer_set_raw_count(timers[core], core ? PERIOD_US / 2 : 0);
    }
    for (unsigned core = 0; core < TARGETS; core++)
        gptimer_start(timers[core]);
    running = true;
    pcsx_profile_calls_begin(range);
}

void pcsx_profile_pc_end(void)
{
    if (!running)
        return;
    pcsx_profile_calls_end();
    for (unsigned core = 0; core < TARGETS; core++)
    {
        gptimer_stop(timers[core]);
        attach(core, NULL);
    }
    running = false;
}

static int by_count(const void *a, const void *b)
{
    const struct slot *x = a, *y = b;

    if (x->count != y->count)
        return x->count < y->count ? 1 : -1;
    return x->pc < y->pc ? -1 : x->pc > y->pc;
}

void pcsx_profile_pc_log(const char *tag, unsigned range)
{
    if (range >= table_ranges)
        return;
    for (unsigned core = 0; core < TARGETS; core++)
    {
        const struct table *t = &tables[range * TARGETS + core];
        struct slot *list = heap_caps_malloc((t->used ? t->used : 1) * sizeof(*list),
                MALLOC_CAP_SPIRAM);
        unsigned n = 0;

        ESP_LOGI(TAG, "%sPC cpu%u period_us=%u samples=%"PRIu32" generated=%"PRIu32
                " zero=%"PRIu32" lost=%"PRIu32" pcs=%"PRIu32, tag, core, PERIOD_US,
                t->samples, t->generated, t->zero, t->lost, t->used);
        if (!list)
        {
            ESP_LOGW(TAG, "%sPC cpu%u list: no memory", tag, core);
            continue;
        }
        for (unsigned i = 0; i < SLOTS; i++)
            if (t->slot[i].pc)
                list[n++] = t->slot[i];
        qsort(list, n, sizeof(*list), by_count);
        for (unsigned i = 0; i < n; i += LINE_PCS)
        {
            char text[LINE_PCS * 20 + 1];
            int length = 0;

            for (unsigned k = i; k < n && k < i + LINE_PCS; k++)
                length += snprintf(text + length, sizeof(text) - length, " %08"PRIx32":%"PRIu32,
                        list[k].pc, list[k].count);
            ESP_LOGI(TAG, "%sPCS cpu%u%s", tag, core, text);
        }
        free(list);
    }
    pcsx_profile_calls_log(tag, range);
}

#endif
