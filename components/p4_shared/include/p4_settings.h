/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Settings in /sdcard/settings.txt, one KEY=VALUE per line:
 *
 *   volume=<dB>    speaker volume, -60 to 0 in steps of 3
 *   interlace=progressive|discard|bob|weave  480-line frames
 *   virtual_pad=off|on            touch controls; double tap shows them
 *   virtual_pad_opacity=25|50|100  touch controls opacity, percent
 */

#ifndef P4_SETTINGS_H
#define P4_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>

/* Both answer false without a mounted SD card. */

/* The value of key; false if it is missing or does not fit size. */
bool p4_setting_get(const char *key, char *value, size_t size);
/* Sets key and keeps the other lines. A failed write keeps the old file. */
bool p4_setting_set(const char *key, const char *value);

#endif
