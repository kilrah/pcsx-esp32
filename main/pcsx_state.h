/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_STATE_H
#define PCSX_STATE_H

#include "esp_err.h"

#define PCSX_STATE_PATH_BYTES 600

/* Called on the frontend task, between frames, with GPU work drained. */
esp_err_t pcsx_state_init(const char *game, const char *base);
esp_err_t pcsx_state_save(unsigned slot);
/* A failed load leaves the game as it was. Once the core restores, a byte
   it cannot get as checked restarts the board. */
esp_err_t pcsx_state_load(unsigned slot);
/* After such a restart, once per boot: why; NULL otherwise. */
const char *pcsx_state_restarted(void);

#endif
