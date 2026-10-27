/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* HTTP file transfer for the SD card. */

#ifndef P4_TRANSFER_H
#define P4_TRANSFER_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

struct p4_transfer_status
{
    /* The file in transfer, or empty. */
    char file[64];
    bool upload;
    uint32_t done;
    uint32_t total;
    unsigned uploads;
    unsigned downloads;
    /* A file of the running game changed. */
    bool game_changed;
    /* A cut replace is not undone yet: a file may be only in the backup. */
    bool recovery_pending;
    /* The server did not stop: its handlers may still change files. */
    bool stop_failed;
    /* The running game's memory card file was (or was about to be)
       replaced, deleted or renamed: its older versions are gone. */
    bool card_changed;
};

/** Start the server on port 80; the network must be up. */
esp_err_t p4_transfer_start(void);

/** Recover an interrupted upload after the SD card is mounted. */
esp_err_t p4_transfer_recover(void);

/** Stop the server; a transfer in progress is cut off. Then undoes a cut
    replace; recovery_pending tells whether that failed. A server that does
    not stop keeps its handle and sets stop_failed. */
esp_err_t p4_transfer_stop(void);

void p4_transfer_status(struct p4_transfer_status *status);

#endif /* P4_TRANSFER_H */
