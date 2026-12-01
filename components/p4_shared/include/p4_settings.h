/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Settings in /sdcard/settings.txt, one KEY=VALUE per line:
 *
 *   volume=<dB>    speaker volume, -60 to 0 in steps of 3
 *   interlace=progressive|discard|bob|weave  480-line frames
 *   virtual_pad=off|on            touch controls; double tap shows them
 *   virtual_pad_opacity=25|50|100  touch controls opacity, percent
 *   state_slot=auto|0-9           the menu's state slot
 *   state_auto_save=on|off        auto slot saved on a game change
 *   state_auto_load=on|off        auto slot loaded at boot
 *   wifi_ssid                     the network the Wi-Fi page joins
 *   wifi_password                 its password, until it joins a WPA2 network
 *   wifi_psk                      the WPA2 key of that password, 64 hex digits
 */

#ifndef P4_SETTINGS_H
#define P4_SETTINGS_H

#define P4_SETTINGS_LINE_BYTES 256

#include <stdbool.h>
#include <stddef.h>

/* Both answer false without a mounted SD card. */

/* The value of key; false if it is missing or does not fit size. */
bool p4_setting_get(const char *key, char *value, size_t size);
/* Sets key and keeps the other lines. A failed write keeps the old file. */
bool p4_setting_set(const char *key, const char *value);

#define P4_SETTINGS_MAX 4

struct p4_setting
{
    const char *key, *value;
};

/* Sets up to P4_SETTINGS_MAX keys in one write, as p4_setting_set(). */
bool p4_settings_set(const struct p4_setting *settings, int count);

/* The Wi-Fi network the menu joins. A typed password comes first; after it
   joins a WPA2 network only its key stays. Spaces at either end of a value
   are lost. Empty strings when not set. */
struct p4_settings_wifi
{
    char ssid[33];
    char password[65];
    /* The WPA2 key, 64 hex digits */
    char psk[65];
};

void p4_settings_wifi(struct p4_settings_wifi *wifi);
bool p4_settings_set_wifi(const struct p4_settings_wifi *wifi);

#endif
