/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_control.h"
#include "pcsx_profile.h"

#include <inttypes.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#define RUN_REQUESTED (1u << 0)
#define STOPPED (1u << 1)

static EventGroupHandle_t control;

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

void pcsx_control_status(void)
{
    EventBits_t bits = xEventGroupGetBits(control);
    const char *state = bits & STOPPED ? "stopped" :
            bits & RUN_REQUESTED ? "running" : "stopping";

    ESP_LOGI("pcsx", "Game state: %s, frames=%"PRIu32, state, pcsx_profile_frame_count());
}

bool pcsx_control_wait(void (*quiesce)(void))
{
    if (xEventGroupGetBits(control) & RUN_REQUESTED)
        return false;

    if (quiesce)
        quiesce();
    xEventGroupSetBits(control, STOPPED);
    ESP_LOGI("pcsx", "Game stopped at frame %"PRIu32"; send resume to continue",
            pcsx_profile_frame_count());
    /* Keep the core's state and let the idle task run until resume. */
    do
    {
        xEventGroupWaitBits(control, RUN_REQUESTED, pdFALSE, pdFALSE, portMAX_DELAY);
    } while (!(xEventGroupGetBits(control) & RUN_REQUESTED));
    xEventGroupClearBits(control, STOPPED);
    ESP_LOGI("pcsx", "Game resumed at frame %"PRIu32, pcsx_profile_frame_count());
    return true;
}
