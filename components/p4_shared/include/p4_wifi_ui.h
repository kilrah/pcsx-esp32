/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Wi-Fi network list for the menu. */

#ifndef P4_WIFI_UI_H
#define P4_WIFI_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "p4_ui.h"

/**
 * Scan for networks and let the pad pick one, or type a hidden one's
 * name. Wi-Fi must be open.
 *
 * @param ssid Set to the chosen network's name.
 * @return P4_UI_DONE with a network; P4_UI_BACK for B, P4_UI_RESUME
 *         for Home and P4_UI_QUIT when the console closes the menu.
 */
enum p4_ui_exit p4_wifi_ui_choose(uint16_t *pixels,
        const uint16_t *frame, char *ssid, size_t size);

#endif /* P4_WIFI_UI_H */
