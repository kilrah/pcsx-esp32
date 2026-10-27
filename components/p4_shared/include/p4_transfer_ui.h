/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The File Transfer screen of the menu. */

#ifndef P4_TRANSFER_UI_H
#define P4_TRANSFER_UI_H

#include <stdbool.h>
#include <stdint.h>

#include "p4_ui.h"

/**
 * Serve the SD card over Wi-Fi until B or Home. Wi-Fi stops on return.
 *
 * @param game_changed Set when files of the running game are uploaded,
 *        renamed or deleted.
 * @param unsettled Set when the card is not settled: a cut replace could
 *        not be undone, or the server did not stop.
 * @return P4_UI_BACK for B, P4_UI_RESUME for Home, P4_UI_QUIT when the
 *         console closes the menu.
 */
enum p4_ui_exit p4_transfer_ui_run(uint16_t *pixels,
        const uint16_t *frame, bool *game_changed, bool *unsettled);

#endif /* P4_TRANSFER_UI_H */
