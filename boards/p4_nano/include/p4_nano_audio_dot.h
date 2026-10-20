/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_AUDIO_DOT_H
#define P4_NANO_AUDIO_DOT_H

#include <stdbool.h>
#include <stdint.h>

/* audio_dot with the vector unit (audio_dot_fn's conditions) */
int32_t audio_dot_esp_pie(const int16_t *a, const int16_t *b, unsigned n);
/* Checks audio_dot_esp_pie against audio_dot on the calling core; true if
   it may replace it there. */
bool p4_nano_audio_dot_check(void);

#endif
