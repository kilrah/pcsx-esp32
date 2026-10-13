/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_PROFILE_H
#define PCSX_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum pcsx_profile_phase
{
    PCSX_PROFILE_RUN,
    PCSX_PROFILE_CORE,
    /* Parts of core, once per frame. */
    PCSX_PROFILE_CPU,
    PCSX_PROFILE_GTE,
    PCSX_PROFILE_GPU,
    PCSX_PROFILE_SPU,
    PCSX_PROFILE_MDEC,
    PCSX_PROFILE_CD,
    PCSX_PROFILE_VOUT,
    PCSX_PROFILE_HW,
    PCSX_PROFILE_RCNT,
    PCSX_PROFILE_WAIT,
    PCSX_PROFILE_COPY,
    PCSX_PROFILE_SCALE,
    PCSX_PROFILE_SCALE_WAIT,
    PCSX_PROFILE_VIDEO_RPC,
    PCSX_PROFILE_INPUT_RPC,
    PCSX_PROFILE_DISC_RPC,
    PCSX_PROFILE_REPORT,
    PCSX_PROFILE_PHASES
};

enum pcsx_profile_disc_op
{
    PCSX_PROFILE_FILE_OTHER,
    PCSX_PROFILE_FILE_READ,
    PCSX_PROFILE_FILE_SEEK
};

/* Receives each JSON report. */
typedef esp_err_t (*pcsx_profile_sink)(const char *json, size_t size);

/* All counters belong to the frontend task. Times use the guest clock. */
void pcsx_profile_record(enum pcsx_profile_phase phase, uint32_t duration_us);
uint64_t pcsx_profile_io_time(void);
void pcsx_profile_disc(enum pcsx_profile_disc_op op, int result);
void pcsx_profile_video(bool duplicate, unsigned width, unsigned height);
void pcsx_profile_audio(unsigned frames);
void pcsx_profile_av(double fps, double sample_rate, unsigned region);
esp_err_t pcsx_profile_start(pcsx_profile_sink sink);
/* Discards the current interval after a stop without resetting frame totals. */
void pcsx_profile_reset_window(void);
esp_err_t pcsx_profile_frame(void);
/* Readable from any task. */
uint32_t pcsx_profile_frame_count(void);
uint32_t pcsx_profile_rate_millihz(void);

#endif
