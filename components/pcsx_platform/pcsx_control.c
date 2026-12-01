/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_control.h"
#include "pcsx_profile.h"

#include <inttypes.h>

#include "esp_log.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#if CONFIG_PCSX_GPU_APPROX
#include "esp_attr.h"
#endif

#define RUN_REQUESTED (1u << 0)
#define STOPPED (1u << 1)
#define STATE_REQUESTED (1u << 2)
/* A hold taken or refused by the frontend task, and its end. */
#define HELD (1u << 3)
#define RELEASED (1u << 4)
#define REFUSED (1u << 5)
/* pcsx_control_held_state(): asked and done */
#define HELD_STATE (1u << 6)
#define HELD_DONE (1u << 7)
#define LOAD_REQUEST 16u
#define RESET_REQUEST 32u
/* Handed to the core, which resets in its next frame. */
#define RESET_RUNNING 64u
#define KEEP_RESULT 128u
/* pcsx_control_hold(), then taken by the frontend task. */
#define HOLD_REQUEST 256u
#define HOLD_TAKEN 512u
#define REQUEST_KIND 0x3ffu
#define TICKET_SHIFT 10
#define RESULTS 4

static EventGroupHandle_t control;
/* One pending request: its ticket << TICKET_SHIFT with slot + 1, plus
   LOAD_REQUEST and KEEP_RESULT, or RESET_REQUEST, then RESET_RUNNING until
   that frame has run, or HOLD_REQUEST, plus HOLD_TAKEN until the release. */
static uint32_t state_request;
static uint32_t tickets;
/* The last finished requests, and the last one with KEEP_RESULT. Only the
   frontend task writes; the count is odd while it does. */
static struct result
{
    uint32_t ticket;
    esp_err_t result;
} results[RESULTS], kept;
static uint32_t results_written;
/* The holder's save or load: LOAD_REQUEST with slot + 1, and its result */
static uint32_t held_request;
static esp_err_t held_result;
static int8_t rule_pins[PCSX_RULES] = {-1};

esp_err_t pcsx_control_init(void)
{
    control = xEventGroupCreate();
    if (!control)
        return ESP_ERR_NO_MEM;
    xEventGroupSetBits(control, RUN_REQUESTED);
    return ESP_OK;
}

void pcsx_control_set_running(bool running)
{
    if (running)
        xEventGroupSetBits(control, RUN_REQUESTED);
    else
        xEventGroupClearBits(control, RUN_REQUESTED);
    ESP_LOGI("pcsx", "%s requested", running ? "Resume" : "Stop");
}

bool pcsx_control_running(void)
{
    return xEventGroupGetBits(control) & RUN_REQUESTED;
}

static uint32_t queue_request(unsigned kind);

bool pcsx_control_hold(uint32_t timeout_ms)
{
    uint32_t ticket = queue_request(HOLD_REQUEST), queued;
    EventBits_t bits;

    if (!ticket)
        return false;
    bits = xEventGroupWaitBits(control, HELD | REFUSED, pdFALSE, pdFALSE,
            pdMS_TO_TICKS(timeout_ms));
    if (!(bits & (HELD | REFUSED)))
    {
        /* Not answered in time: withdraw it, unless the frontend task has it. */
        queued = ticket << TICKET_SHIFT | HOLD_REQUEST;
        if (__atomic_compare_exchange_n(&state_request, &queued, 0, false, __ATOMIC_ACQ_REL,
                __ATOMIC_ACQUIRE))
            return false;
        bits = xEventGroupWaitBits(control, HELD | REFUSED, pdFALSE, pdFALSE, portMAX_DELAY);
    }
    if (bits & HELD)
        return true;
    xEventGroupClearBits(control, REFUSED);
    return false;
}

/* The frontend task waits for RELEASED and does not touch the request
   meanwhile, so the next request can be queued at once. */
void pcsx_control_release(void)
{
    xEventGroupClearBits(control, HELD);
    __atomic_store_n(&state_request, 0, __ATOMIC_RELEASE);
    xEventGroupSetBits(control, RELEASED);
}

esp_err_t pcsx_control_held_state(bool load, unsigned slot)
{
    if (slot > PCSX_CONTROL_AUTO_SLOT)
        return ESP_ERR_INVALID_ARG;
    held_request = (load ? LOAD_REQUEST : 0) | (slot + 1);
    xEventGroupSetBits(control, HELD_STATE);
    xEventGroupWaitBits(control, HELD_DONE, pdTRUE, pdTRUE, portMAX_DELAY);
    return held_result;
}

static void store(struct result *record, uint32_t ticket, esp_err_t result)
{
    __atomic_store_n(&record->ticket, ticket, __ATOMIC_RELAXED);
    __atomic_store_n(&record->result, result, __ATOMIC_RELAXED);
}

static void finish(uint32_t ticket, esp_err_t result, bool keep)
{
    uint32_t count = results_written;

    __atomic_store_n(&results_written, count + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    store(&results[count / 2 % RESULTS], ticket, result);
    if (keep)
        store(&kept, ticket, result);
    __atomic_store_n(&results_written, count + 2, __ATOMIC_RELEASE);
}

static bool load_result(const struct result *record, uint32_t ticket, esp_err_t *value)
{
    if (!ticket || __atomic_load_n(&record->ticket, __ATOMIC_RELAXED) != ticket)
        return false;
    *value = __atomic_load_n(&record->result, __ATOMIC_RELAXED);
    return true;
}

bool pcsx_control_result(uint32_t ticket, esp_err_t *result)
{
    uint32_t count = __atomic_load_n(&results_written, __ATOMIC_ACQUIRE);
    esp_err_t value = ESP_OK;
    bool found = load_result(&kept, ticket, &value);

    for (unsigned i = 0; i < RESULTS; i++)
        found |= load_result(&results[i], ticket, &value);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    /* A record being written reads as not finished; the caller asks again. */
    if (count & 1 || __atomic_load_n(&results_written, __ATOMIC_RELAXED) != count)
        return false;
    if (found && result)
        *result = value;
    return found;
}

void pcsx_control_status(void)
{
    EventBits_t bits = xEventGroupGetBits(control);
    const char *state = bits & STOPPED ? "stopped" :
            bits & RUN_REQUESTED ? "running" : "stopping";

    ESP_LOGI("pcsx", "Game state: %s, frames=%"PRIu32, state, pcsx_profile_frame_count());
}

void pcsx_control_pin_rule(enum pcsx_control_rule rule, int pin)
{
    if (rule < PCSX_RULES)
        __atomic_store_n(&rule_pins[rule], (int8_t)(pin < 0 ? -1 : pin > 0), __ATOMIC_RELAXED);
}

int pcsx_control_rule_pin(enum pcsx_control_rule rule)
{
    return rule < PCSX_RULES ? __atomic_load_n(&rule_pins[rule], __ATOMIC_RELAXED) : -1;
}

#if CONFIG_PCSX_GPU_APPROX
/* The largest texel step (1/1024 texel per pixel) at which pixel pairs
   share a texel: 0 off, all ones everywhere. Read per half triangle,
   command and span by the unai 4 bpp rows and vector passes
   (unai_poly_rows.S, unai_poly_esp_pie_ap.S, unai_poly.c). */
int pcsx_gpu_approx;
/* Nonzero in Full and Auto+: the vector passes also light pixel pairs
   once. Read per command and per C span (unai_poly.c); PSRAM. */
EXT_RAM_BSS_ATTR int pcsx_gpu_approx_light;
/* The largest channel spread of the vertex colors (of 255) at which the
   unai command loop draws a Gouraud polygon as a flat one, plus one: 0 off.
   Read per Gouraud polygon command (gpulib_if.cpp). */
int pcsx_gpu_approx_flat;
/* the menu's and console's choice; PSRAM, as it is read rarely */
static EXT_RAM_BSS_ATTR int approx_mode;
/* Flat Max Diff: the largest channel spread drawn flat in the Flat modes;
   initialized data, so not in PSRAM (EXT_RAM_BSS_ATTR is zero-filled) */
static int flat_max_diff = CONFIG_PCSX_GPU_APPROX_FLAT;

/* The menu (frontend task) and the console set the mode: one setter at a
   time, so the four values are those of one mode. */
static portMUX_TYPE approx_lock = portMUX_INITIALIZER_UNLOCKED;

void pcsx_control_set_gpu_approx(enum pcsx_gpu_approx mode)
{
    bool flat = mode >= PCSX_GPU_APPROX_FLAT;
    enum pcsx_gpu_approx pairs = mode == PCSX_GPU_APPROX_FULL_FLAT ? PCSX_GPU_APPROX_FULL
            : mode == PCSX_GPU_APPROX_AUTO_PLUS_FLAT ? PCSX_GPU_APPROX_AUTO_PLUS
            : flat ? PCSX_GPU_APPROX_OFF : mode;
    int step = pairs == PCSX_GPU_APPROX_FULL ? -1 :
            pairs == PCSX_GPU_APPROX_AUTO_PLUS ? CONFIG_PCSX_GPU_APPROX_STEP_PLUS :
            pairs == PCSX_GPU_APPROX_AUTO ? CONFIG_PCSX_GPU_APPROX_STEP : 0;

    portENTER_CRITICAL(&approx_lock);
    __atomic_store_n(&pcsx_gpu_approx_light,
            pairs == PCSX_GPU_APPROX_FULL || pairs == PCSX_GPU_APPROX_AUTO_PLUS, __ATOMIC_RELAXED);
    __atomic_store_n(&pcsx_gpu_approx, step, __ATOMIC_RELAXED);
    __atomic_store_n(&pcsx_gpu_approx_flat, flat ? flat_max_diff + 1 : 0, __ATOMIC_RELAXED);
    /* the mode shown is the one set last, after its values */
    __atomic_store_n(&approx_mode, mode, __ATOMIC_RELEASE);
    portEXIT_CRITICAL(&approx_lock);
}

enum pcsx_gpu_approx pcsx_control_gpu_approx(void)
{
    return (enum pcsx_gpu_approx)__atomic_load_n(&approx_mode, __ATOMIC_ACQUIRE);
}

void pcsx_control_set_gpu_approx_flat(int max_diff)
{
    max_diff = max_diff < 0 ? 0 : max_diff > 255 ? 255 : max_diff;
    portENTER_CRITICAL(&approx_lock);
    flat_max_diff = max_diff;
    if (approx_mode >= PCSX_GPU_APPROX_FLAT)
        __atomic_store_n(&pcsx_gpu_approx_flat, max_diff + 1, __ATOMIC_RELAXED);
    portEXIT_CRITICAL(&approx_lock);
}

int pcsx_control_gpu_approx_flat(void)
{
    portENTER_CRITICAL(&approx_lock);
    int max_diff = flat_max_diff;
    portEXIT_CRITICAL(&approx_lock);
    return max_diff;
}
#endif

#if CONFIG_PCSX_PACE_GPU_TUNE
/* main/pcsx_pace.h: PCSX_PACE_MARGIN_US, PCSX_PACE_CAP_US */
static uint32_t pace_margin = 700, pace_cap = 4500;

void pcsx_control_set_pace(uint32_t margin_us, uint32_t cap_us)
{
    if (margin_us)
        __atomic_store_n(&pace_margin, margin_us, __ATOMIC_RELAXED);
    if (cap_us)
        __atomic_store_n(&pace_cap, cap_us, __ATOMIC_RELAXED);
}

void pcsx_control_pace(uint32_t *margin_us, uint32_t *cap_us)
{
    *margin_us = __atomic_load_n(&pace_margin, __ATOMIC_RELAXED);
    *cap_us = __atomic_load_n(&pace_cap, __ATOMIC_RELAXED);
}
#endif

/* The ticket goes into the request word, so the frontend task reads both
   at once. */
static uint32_t queue_request(unsigned kind)
{
    uint32_t empty = 0, ticket;

    do
        ticket = __atomic_add_fetch(&tickets, 1, __ATOMIC_RELAXED) & (UINT32_MAX >> TICKET_SHIFT);
    while (!ticket);
    if (!control || !__atomic_compare_exchange_n(&state_request, &empty,
            ticket << TICKET_SHIFT | kind, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return 0;
    xEventGroupSetBits(control, STATE_REQUESTED);
    return ticket;
}

uint32_t pcsx_control_request_state(bool load, unsigned slot, bool keep)
{
    return slot <= PCSX_CONTROL_AUTO_SLOT ? queue_request((load ? LOAD_REQUEST : 0) | (keep ? KEEP_RESULT : 0)
            | (slot + 1)) : 0;
}

uint32_t pcsx_control_request_reset(void)
{
    return queue_request(RESET_REQUEST);
}

static void stop(void (*quiesce)(void), bool *stopped)
{
    if (*stopped)
        return;
    if (quiesce)
        quiesce();
    *stopped = true;
    xEventGroupSetBits(control, STOPPED);
    ESP_LOGI("pcsx", "Game stopped at frame %"PRIu32"; send resume to continue",
            pcsx_profile_frame_count());
}

bool pcsx_control_wait(void (*quiesce)(void), esp_err_t (*state)(bool load, unsigned slot),
        void (*reset)(void))
{
    bool interrupted = false, stopped = false;

    /* The reset ran in the frame since the last call; requests were busy. */
    uint32_t running = __atomic_load_n(&state_request, __ATOMIC_RELAXED);
    if ((running & REQUEST_KIND) == RESET_RUNNING)
    {
        ESP_LOGI("pcsx", "Game reset at frame %"PRIu32, pcsx_profile_frame_count());
        finish(running >> TICKET_SHIFT, ESP_OK, false);
        __atomic_store_n(&state_request, 0, __ATOMIC_RELEASE);
    }
    for (;;)
    {
        EventBits_t bits = xEventGroupGetBits(control);
        if (bits & STATE_REQUESTED)
        {
            xEventGroupClearBits(control, STATE_REQUESTED);
            uint32_t request = __atomic_load_n(&state_request, __ATOMIC_ACQUIRE);
            uint32_t ticket = request >> TICKET_SHIFT;
            unsigned kind = request & REQUEST_KIND;
            if (kind == HOLD_REQUEST)
            {
                /* A measured range goes on undisturbed: the hold is refused. */
                bool refuse = pcsx_profile_quiet();
                /* Skipped if the holder withdrew it. */
                if (!__atomic_compare_exchange_n(&state_request, &request,
                        refuse ? 0 : request | HOLD_TAKEN, false, __ATOMIC_ACQ_REL,
                        __ATOMIC_ACQUIRE))
                    continue;
                if (refuse)
                {
                    xEventGroupSetBits(control, REFUSED);
                    continue;
                }
                /* Stopped between frames, no other request: the holder goes on. */
                stop(quiesce, &stopped);
                interrupted = true;
                xEventGroupSetBits(control, HELD);
                /* Until the release: the holder's saves and loads */
                while (xEventGroupWaitBits(control, RELEASED | HELD_STATE, pdFALSE, pdFALSE,
                        portMAX_DELAY) & HELD_STATE)
                {
                    xEventGroupClearBits(control, HELD_STATE);
                    held_result = state ? state(!!(held_request & LOAD_REQUEST),
                            (held_request & 15) - 1) : ESP_OK;
                    xEventGroupSetBits(control, HELD_DONE);
                }
                xEventGroupClearBits(control, RELEASED);
                continue;
            }
            if (!request)
                continue;
            if (kind == RESET_REQUEST && reset)
                reset();
            else if (kind != RESET_REQUEST)
                finish(ticket, state ? state(!!(kind & LOAD_REQUEST), (kind & 15) - 1) : ESP_OK,
                        kind & KEEP_RESULT);
            __atomic_store_n(&state_request,
                    kind == RESET_REQUEST ? ticket << TICKET_SHIFT | RESET_RUNNING : 0,
                    __ATOMIC_RELEASE);
            interrupted = true;
            continue;
        }
        if (bits & RUN_REQUESTED)
            break;
        stop(quiesce, &stopped);
        interrupted = true;
        xEventGroupWaitBits(control, RUN_REQUESTED | STATE_REQUESTED,
                pdFALSE, pdFALSE, portMAX_DELAY);
    }
    if (stopped)
    {
        xEventGroupClearBits(control, STOPPED);
        ESP_LOGI("pcsx", "Game resumed at frame %"PRIu32, pcsx_profile_frame_count());
    }
    /* Status intervals with this time in them are left out. */
    if (interrupted)
        pcsx_profile_interrupted();
    return interrupted;
}
