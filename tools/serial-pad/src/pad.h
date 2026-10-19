/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SERIAL_PAD_PAD_H
#define SERIAL_PAD_PAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pcsx_serial_protocol.h"

/* Buttons are sent again at this interval; the firmware releases them
   500 ms after the last message. */
#define PAD_RESEND_MS 100u
/* Until the first SERIAL reply of a boot, a status request at this interval */
#define PAD_PROBE_MS 500u
#define PAD_QUEUE 8

struct pad
{
    uint32_t sequence;
    /* The last buttons sent, or -1 before the first message */
    int32_t sent;
    uint64_t sent_ms;
    /* Input starts after the first SERIAL reply of a boot. */
    bool ready;
    /* New boots seen; the sender drops a message it has not finished. */
    unsigned boots;
    uint16_t queue[PAD_QUEUE];
    unsigned queue_head, queue_count;
    unsigned slot;
    /* From the console lines: the game state, -1 when unknown */
    int stopped;
    /* 1 with a speaker at volume_db, 0 without one, -1 when unknown */
    int speaker, volume_db;
    /* The last save or load seen, with its own operation and slot, such as
       "save 3 complete" */
    char result[32];
};

void pad_init(struct pad *pad);
/* Queues a command (pcsx_serial_command) with the current slot for save and
   load. "Pause" is PAD_PAUSE: stop or resume by the last known state. */
#define PAD_PAUSE 0xffu
bool pad_command(struct pad *pad, unsigned command);
/* Fills message with what is due: a queued command, then the buttons on a
   change or every PAD_RESEND_MS. Without focus the buttons are 0. Returns
   false when nothing is due. */
bool pad_tick(struct pad *pad, uint64_t now_ms, uint16_t buttons, bool focused,
        uint8_t message[PCSX_SERIAL_MESSAGE_SIZE]);
/* Follows one console line: replies, save and load results, game state,
   volume. */
void pad_line(struct pad *pad, const char *line);

#endif
