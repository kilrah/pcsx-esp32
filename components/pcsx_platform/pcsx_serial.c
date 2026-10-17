/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_serial.h"

#include <string.h>

#include "esp_timer.h"

/* Written by the console task only; read once per frame. The time is stored
   before the buttons (release); the reader loads it after them (acquire) and
   before the timer, so held buttons are not released early. */
static uint32_t held_buttons, held_us;

void pcsx_serial_parser_init(struct pcsx_serial_parser *parser)
{
    parser->message_length = 0;
    parser->line_length = 0;
}

static void text(struct pcsx_serial_parser *parser, uint8_t c,
        const struct pcsx_serial_handler *handler)
{
    if (c != '\r' && c != '\n')
    {
        if (parser->line_length < sizeof(parser->line) - 1)
            parser->line[parser->line_length++] = c;
        return;
    }
    parser->line[parser->line_length] = '\0';
    parser->line_length = 0;
    handler->line(handler->context, parser->line);
}

static enum pcsx_serial_reject check_header(const uint8_t *header)
{
    if (pcsx_serial_read_u16(header + 4) != PCSX_SERIAL_VERSION)
        return PCSX_SERIAL_REJECT_VERSION;
    if (pcsx_serial_read_u16(header + 6) != PCSX_SERIAL_TYPE_INPUT)
        return PCSX_SERIAL_REJECT_TYPE;
    if (pcsx_serial_read_u32(header + 8) != PCSX_SERIAL_INPUT_SIZE)
        return PCSX_SERIAL_REJECT_SIZE;
    return 0;
}

/* Bytes taken from a dropped message are parsed again, in order, before
   the next received byte. Buffered and pending bytes never exceed one
   message. */
static void feed(struct pcsx_serial_parser *parser, uint8_t byte,
        const struct pcsx_serial_handler *handler)
{
    uint8_t pending[PCSX_SERIAL_MESSAGE_SIZE];
    size_t count = 1, next = 0;

    pending[0] = byte;
    while (next < count)
    {
        uint8_t c = pending[next++];
        size_t n = parser->message_length;
        enum pcsx_serial_reject reason = 0;

        if (!n && c != PCSX_SERIAL_MAGIC >> 24)
        {
            text(parser, c, handler);
            continue;
        }
        parser->message[n++] = c;
        parser->message_length = n;
        if (n <= 4)
        {
            if (c == (uint8_t)(PCSX_SERIAL_MAGIC >> (32 - 8 * n)))
                continue;
        }
        else if (n == PCSX_SERIAL_HEADER_SIZE)
        {
            reason = check_header(parser->message);
            if (!reason)
                continue;
            handler->reject(handler->context, reason);
        }
        else if (n == PCSX_SERIAL_MESSAGE_SIZE)
        {
            const uint8_t *m = parser->message;
            struct pcsx_serial_input input = {
                .sequence = pcsx_serial_read_u32(m + 12),
                .buttons = pcsx_serial_read_u16(m + PCSX_SERIAL_HEADER_SIZE),
                .command = pcsx_serial_read_u16(m + PCSX_SERIAL_HEADER_SIZE + 2),
            };
            parser->message_length = 0;
            handler->input(handler->context, &input);
            continue;
        }
        else
            continue;

        /* Search again from the second buffered byte. */
        size_t keep = n - 1, rest = count - next;
        memmove(pending + keep, pending + next, rest);
        memcpy(pending, parser->message + 1, keep);
        count = keep + rest;
        next = 0;
        parser->message_length = 0;
    }
}

void pcsx_serial_parse(struct pcsx_serial_parser *parser, const uint8_t *data, size_t size,
        const struct pcsx_serial_handler *handler)
{
    for (size_t i = 0; i < size; i++)
        feed(parser, data[i], handler);
}

void pcsx_serial_hold(uint16_t buttons)
{
    __atomic_store_n(&held_us, (uint32_t)esp_timer_get_time(), __ATOMIC_RELAXED);
    __atomic_store_n(&held_buttons, buttons, __ATOMIC_RELEASE);
}

int pcsx_serial_buttons(void)
{
    uint32_t buttons = __atomic_load_n(&held_buttons, __ATOMIC_ACQUIRE);

    /* No timer read while nothing is held. */
    if (!buttons)
        return 0;
    uint32_t since = __atomic_load_n(&held_us, __ATOMIC_ACQUIRE);
    return (uint32_t)esp_timer_get_time() - since > PCSX_SERIAL_HOLD_US ? 0 : buttons;
}

bool pcsx_serial_release_expired(void)
{
    if (!__atomic_load_n(&held_buttons, __ATOMIC_RELAXED))
        return false;
    if ((uint32_t)esp_timer_get_time() - held_us <= PCSX_SERIAL_HOLD_US)
        return true;
    __atomic_store_n(&held_buttons, 0, __ATOMIC_RELAXED);
    return false;
}
