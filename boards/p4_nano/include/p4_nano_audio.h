/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Speaker output through the ES8311 DAC and the NS4150B amplifier. The
   board audio functions in pcsx_board.h use it. */

#ifndef P4_NANO_AUDIO_H
#define P4_NANO_AUDIO_H

#include <stdbool.h>

#include "esp_err.h"

/* After the SD card mount, which holds the saved volume. */
esp_err_t p4_nano_audio_init(void);
/* Moves the DAC volume by steps of 3 dB, between -60 and 0 dB; 0 steps
   reads it. False without a speaker. The volume is saved 2 s after the
   last change. */
bool p4_nano_audio_volume(int steps, int *db);
/* Turns the speaker on or off and sets the stretch (enum audio_stretch);
   -1 keeps one. Changes take effect at a flush and are saved like the
   volume. False without a speaker. */
bool p4_nano_audio_set(int on, int stretch);
bool p4_nano_audio_state(bool *on, const char **stretch);
/* The stretch for "off", "rate" or "wsola", or -1 */
int p4_nano_audio_stretch(const char *name);
/* Between frames on the frontend task: saves changed settings. */
void p4_nano_audio_upkeep(void);

#endif
