/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_STATE_H
#define PCSX_STATE_H

#include <stdint.h>

#include "esp_err.h"

#define PCSX_STATE_PATH_BYTES 600
/* <slot 0 file>.auto */
#define PCSX_STATE_AUTO_SLOT 10

/* Called on the frontend task, between frames, with GPU work drained.
   Slots 0-9 and PCSX_STATE_AUTO_SLOT. */
esp_err_t pcsx_state_init(const char *game, const char *base);
/* After the state file is in place, picture (160 x 120 RGB8, or NULL)
   becomes <slot file>.png; a picture that fails leaves none. */
esp_err_t pcsx_state_save(unsigned slot, const uint8_t *picture);
/* A failed load leaves the game as it was. Once the core restores, a byte
   it cannot get as checked restarts the board. */
esp_err_t pcsx_state_load(unsigned slot);
/* After such a restart, once per boot: why; NULL otherwise. */
const char *pcsx_state_restarted(void);

#endif
