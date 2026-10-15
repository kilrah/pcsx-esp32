/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_CONTROL_H
#define PCSX_CONTROL_H

#include <stdbool.h>

#include "esp_err.h"

esp_err_t pcsx_control_init(void);
void pcsx_control_set_running(bool running);
void pcsx_control_status(void);
/* Drains pending work before acknowledging a stop. Returns true after resume. */
bool pcsx_control_wait(void (*quiesce)(void));

#endif
