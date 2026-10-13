/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_FRONTEND_H
#define PCSX_FRONTEND_H

#include "esp_err.h"

/* A NULL path runs the core startup check. */
esp_err_t pcsx_frontend_run(const char *path);

#endif
