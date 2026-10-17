/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_SERIAL_H
#define PCSX_SERIAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pcsx_serial_protocol.h"

/* Bytes kept per text line, including the terminator; game folder names
   can be long. */
#define PCSX_SERIAL_LINE_BYTES 192
/* Held buttons are released this long after the last message. */
#define PCSX_SERIAL_HOLD_US 500000

struct pcsx_serial_input
{
    uint32_t sequence;
    uint16_t buttons, command;
};

enum pcsx_serial_reject
{
    PCSX_SERIAL_REJECT_VERSION = 1,
    PCSX_SERIAL_REJECT_TYPE,
    PCSX_SERIAL_REJECT_SIZE,
};

struct pcsx_serial_handler
{
    /* A text line without its end; empty lines are reported too. */
    void (*line)(void *context, const char *line);
    void (*input)(void *context, const struct pcsx_serial_input *input);
    /* A header with the magic but an unsupported field. */
    void (*reject)(void *context, enum pcsx_serial_reject reason);
    void *context;
};

struct pcsx_serial_parser
{
    uint8_t message[PCSX_SERIAL_MESSAGE_SIZE];
    size_t message_length;
    char line[PCSX_SERIAL_LINE_BYTES];
    size_t line_length;
};

void pcsx_serial_parser_init(struct pcsx_serial_parser *parser);
/* Splits bytes into text lines and INPUT messages; rescans rejected prefixes. */
void pcsx_serial_parse(struct pcsx_serial_parser *parser, const uint8_t *data, size_t size,
        const struct pcsx_serial_handler *handler);

/* Replaces the held buttons. */
void pcsx_serial_hold(uint16_t buttons);
/* Held buttons, or zero once PCSX_SERIAL_HOLD_US passed since the last message. */
int pcsx_serial_buttons(void);
/* Clears buttons after the timeout; returns true while buttons are held. */
bool pcsx_serial_release_expired(void);

#endif
