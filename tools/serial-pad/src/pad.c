/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Serial pad state: what to send and when, and what the console says. */

#include "pad.h"

#include <stdio.h>
#include <string.h>

void pad_init(struct pad *pad)
{
    memset(pad, 0, sizeof(*pad));
    pad->sent = -1;
    pad->stopped = -1;
    pad->speaker = -1;
}

bool pad_command(struct pad *pad, unsigned command)
{
    if (command == PAD_PAUSE)
        command = pad->stopped == 1 ? PCSX_SERIAL_COMMAND_RESUME : PCSX_SERIAL_COMMAND_STOP;
    if (command == PCSX_SERIAL_COMMAND_SAVE_STATE || command == PCSX_SERIAL_COMMAND_LOAD_STATE)
        command |= pad->slot << 8;
    if (pad->queue_count == PAD_QUEUE)
        return false;
    pad->queue[(pad->queue_head + pad->queue_count++) % PAD_QUEUE] = (uint16_t)command;
    return true;
}

static bool send(struct pad *pad, uint64_t now_ms, uint16_t buttons, uint16_t command,
        uint8_t *message)
{
    pcsx_serial_write_input(message, ++pad->sequence, now_ms * 1000, buttons, command);
    pad->sent = buttons;
    pad->sent_ms = now_ms;
    return true;
}

bool pad_tick(struct pad *pad, uint64_t now_ms, uint16_t buttons, bool focused,
        uint8_t message[PCSX_SERIAL_MESSAGE_SIZE])
{
    if (!focused)
        buttons = 0;
    /* Before the first reply, only a status request every PAD_PROBE_MS */
    if (!pad->ready)
        return (pad->sent < 0 || now_ms - pad->sent_ms >= PAD_PROBE_MS)
                && send(pad, now_ms, 0, PCSX_SERIAL_COMMAND_STATUS, message);
    if (pad->queue_count)
    {
        uint16_t command = pad->queue[pad->queue_head];
        unsigned id = command & 0xff;

        pad->queue_head = (pad->queue_head + 1) % PAD_QUEUE;
        pad->queue_count--;
        if (id == PCSX_SERIAL_COMMAND_SAVE_STATE || id == PCSX_SERIAL_COMMAND_LOAD_STATE)
            snprintf(pad->result, sizeof(pad->result), "%s %u ...",
                    id == PCSX_SERIAL_COMMAND_SAVE_STATE ? "save" : "load", command >> 8);
        return send(pad, now_ms, buttons, command, message);
    }
    if ((int32_t)buttons != pad->sent || now_ms - pad->sent_ms >= PAD_RESEND_MS)
        return send(pad, now_ms, buttons, 0, message);
    return false;
}

/* The slot of a state path: NAME.state is slot 0, NAME.stateN slot N, also
   with .bak after it. */
static unsigned path_slot(const char *path)
{
    const char *suffix = NULL;

    for (const char *at = path; (at = strstr(at, ".state")); at++)
        suffix = at;
    return suffix && suffix[6] >= '1' && suffix[6] <= '9' ? (unsigned)(suffix[6] - '0') : 0;
}

void pad_line(struct pad *pad, const char *line)
{
    const char *at;
    char command[16], result[16];
    unsigned sequence, slot;

    /* A new boot (earlier lines come at the boot loader's rate) */
    if (strstr(line, "cpu_start: Pro cpu start user code"))
    {
        pad->boots++;
        pad->sent = -1;
        pad->ready = false;
        pad->stopped = -1;
        pad->speaker = -1;
        pad->queue_count = 0;
    }
    /* Each result names its own operation and slot, so a late line of an
       earlier request does not complete a later one. */
    if ((at = strstr(line, "SERIAL seq=")) && sscanf(at, "SERIAL seq=%u command=%15s slot=%u "
            "result=%15s", &sequence, command, &slot, result) == 4)
    {
        pad->ready = true;
        if ((!strcmp(command, "save") || !strcmp(command, "load")) && strcmp(result, "queued"))
            snprintf(pad->result, sizeof(pad->result), "%s %u %s", command, slot, result);
        else if (!strcmp(command, "stop") && !strcmp(result, "done"))
            pad->stopped = 1;
        else if (!strcmp(command, "resume") && !strcmp(result, "done"))
            pad->stopped = 0;
    }
    if ((at = strstr(line, "State saved: ")) || (at = strstr(line, "State loaded: ")))
        snprintf(pad->result, sizeof(pad->result), "%s %u complete",
                at[6] == 's' ? "save" : "load", path_slot(at));
    else if ((at = strstr(line, "State ")) && sscanf(at, "State %4[a-z] slot %u failed",
            command, &slot) == 2 && (!strcmp(command, "save") || !strcmp(command, "load")))
        snprintf(pad->result, sizeof(pad->result), "%s %u failed", command, slot);
    if ((at = strstr(line, "Volume: ")))
    {
        if (sscanf(at, "Volume: %d dB", &pad->volume_db) == 1)
            pad->speaker = 1;
        else if (!strncmp(at + 8, "no speaker", 10))
            pad->speaker = 0;
    }
    if ((at = strstr(line, "Game state: ")))
        pad->stopped = strncmp(at + 12, "running", 7) != 0;
    else if (strstr(line, "Game stopped at frame"))
        pad->stopped = 1;
    else if (strstr(line, "Game resumed at frame"))
        pad->stopped = 0;
}
