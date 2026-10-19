/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* tools/serial-pad with its port writes replaced (serial.c built with
   -Dwrite=probe_write, main.c with -Dmain=app_main). PROBE_WRITE: normal,
   full (every write would block), stall (full from the first whole button
   message on), error (EIO), slow (at most 5 bytes per 40 ms, so a message
   takes longer than the 100 ms resend). SDL_QUIT comes PROBE_QUIT_MS after
   the first write (for stall, after the stall begins), or once
   PROBE_QUIT_BUTTONS whole button messages are written. */

#include <SDL.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pcsx_serial_protocol.h"

int app_main(int argc, char **argv);
ssize_t probe_write(int fd, const void *data, size_t size);

/* The message being written and the whole button messages so far */
static uint8_t message[PCSX_SERIAL_MESSAGE_SIZE];
static size_t message_bytes;
static unsigned button_messages;

static int quit_main(void *argument)
{
    (void)argument;
    SDL_Delay((Uint32)strtoul(getenv("PROBE_QUIT_MS") ? getenv("PROBE_QUIT_MS") : "500",
            NULL, 10));
    SDL_Event event = {.type = SDL_QUIT};
    SDL_PushEvent(&event);
    fprintf(stderr, "probe: quit\n");
    return 0;
}

static void quit_later(void)
{
    SDL_DetachThread(SDL_CreateThread(quit_main, "quit", NULL));
}

/* Counts whole messages with command 0, whatever the write sizes. */
static void count_messages(const uint8_t *data, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        message[message_bytes++] = data[i];
        if (message_bytes < sizeof(message))
            continue;
        message_bytes = 0;
        if (!pcsx_serial_read_u16(message + PCSX_SERIAL_HEADER_SIZE + 2))
            button_messages++;
    }
}

ssize_t probe_write(int fd, const void *data, size_t size)
{
    static Uint64 start, last;
    static bool stalled, quit_sent;
    const char *mode = getenv("PROBE_WRITE");
    const char *quit_buttons = getenv("PROBE_QUIT_BUTTONS");
    bool stall = mode && !strcmp(mode, "stall");

    if (!start)
    {
        start = SDL_GetTicks64() + 1;
        if (!quit_buttons && !stall)
            quit_later();
    }
    if (mode && !strcmp(mode, "full"))
    {
        errno = EAGAIN;
        return -1;
    }
    if (stall && button_messages)
    {
        if (!stalled)
            quit_later();
        stalled = true;
        errno = EAGAIN;
        return -1;
    }
    if (mode && !strcmp(mode, "error"))
    {
        errno = EIO;
        return -1;
    }
    if (mode && !strcmp(mode, "slow"))
    {
        if (SDL_GetTicks64() - last < 40)
        {
            errno = EAGAIN;
            return -1;
        }
        last = SDL_GetTicks64();
        if (size > 5)
            size = 5;
    }
    ssize_t result = write(fd, data, size);
    if (result > 0)
        count_messages(data, (size_t)result);
    if (quit_buttons && !quit_sent && button_messages >= strtoul(quit_buttons, NULL, 10))
    {
        SDL_Event event = {.type = SDL_QUIT};
        SDL_PushEvent(&event);
        fprintf(stderr, "probe: quit\n");
        quit_sent = true;
    }
    return result;
}

int main(int argc, char **argv)
{
    return app_main(argc, argv);
}
