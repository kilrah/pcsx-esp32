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
/* Called by the frontend between frames. Returns true after a stop. */
bool pcsx_control_wait(void);

#endif
