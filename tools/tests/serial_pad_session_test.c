/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* tools/serial-pad main.c on a scripted port. "full" and "part": a load
   command waits unsent or half sent when the board boots again; it is
   dropped and the next bytes are a whole status request. "release" and
   "release-error": the last release on quitting works, or fails and the
   app exits with status 1. */

#define main serial_pad_main
#include "main.c"
#undef main

#include <assert.h>

enum mode
{
    MODE_FULL,
    MODE_PART,
    MODE_RELEASE,
    MODE_RELEASE_ERROR,
};

static enum mode mode;
static struct app *session;
static SDL_threadID main_thread;
static unsigned reads, writes, release_writes;
static bool booted;
/* Bytes written after the boot line */
static uint8_t wire[PCSX_SERIAL_MESSAGE_SIZE * 4];
static size_t wire_size;

int serial_open(const char *path, unsigned baud)
{
    (void)path;
    (void)baud;
    return 3;
}

void serial_reset(int port)
{
    (void)port;
}

void serial_close(int port)
{
    (void)port;
}

static int line(void *data, size_t size, const char *text)
{
    size_t length = strlen(text);

    assert(length <= size);
    memcpy(data, text, length);
    return (int)length;
}

int serial_read(int port, void *data, size_t size)
{
    (void)port;
    reads++;
    if (mode <= MODE_PART && reads == 2)
    {
        booted = true;
        return line(data, size, "I (1279) cpu_start: Pro cpu start user code\n");
    }
    if (mode >= MODE_RELEASE && reads == 1)
        return line(data, size, "I (2) p4_nano_console: SERIAL seq=1 command=status slot=0 "
                "result=done\n");
    return 0;
}

int serial_write(int port, const void *data, size_t size)
{
    (void)port;
    writes++;
    if (mode >= MODE_RELEASE)
    {
        if (SDL_ThreadID() != main_thread)
        {
            SDL_Event event = {.type = SDL_QUIT};
            SDL_PushEvent(&event);
            return (int)size;
        }
        release_writes++;
        return mode == MODE_RELEASE_ERROR ? -1 : (int)size;
    }
    /* Before the boot: the port is full, or takes 5 bytes once. */
    if (!booted)
        return mode == MODE_PART && writes == 1 ? 5 : 0;
    assert(wire_size + size <= sizeof(wire));
    memcpy(wire + wire_size, data, size);
    wire_size += size;
    if (wire_size >= PCSX_SERIAL_MESSAGE_SIZE)
        SDL_AtomicSet(&session->running, 0);
    return (int)size;
}

/* The port is full or half written when the board boots again. */
static void test_boot(enum mode which)
{
    struct app app = {.path = "scripted", .port = 3, .out_offset = PCSX_SERIAL_MESSAGE_SIZE};

    mode = which;
    reads = writes = 0;
    booted = false;
    wire_size = 0;
    app.lock = SDL_CreateMutex();
    pad_init(&app.pad);
    app.pad.ready = true;
    app.pad.slot = 7;
    assert(pad_command(&app.pad, PCSX_SERIAL_COMMAND_LOAD_STATE));
    SDL_AtomicSet(&app.running, 1);
    session = &app;
    uint64_t start = SDL_GetTicks64();
    serial_main(&app);
    /* The status request goes out at once, from its first byte. */
    assert(SDL_GetTicks64() - start < PAD_PROBE_MS);
    assert(wire_size == PCSX_SERIAL_MESSAGE_SIZE);
    assert(pcsx_serial_read_u32(wire) == PCSX_SERIAL_MAGIC);
    assert(pcsx_serial_read_u16(wire + 26) == PCSX_SERIAL_COMMAND_STATUS);
    assert(!pcsx_serial_read_u16(wire + 24) && !app.pad.ready);
    SDL_DestroyMutex(app.lock);
}

static int run_app(enum mode which)
{
    char *args[] = {"serial-pad", "scripted", NULL};

    mode = which;
    reads = writes = release_writes = 0;
    return serial_pad_main(2, args);
}

int main(void)
{
    assert(SDL_Init(0) == 0);
    test_boot(MODE_FULL);
    test_boot(MODE_PART);
    SDL_Quit();
    main_thread = SDL_ThreadID();
    assert(run_app(MODE_RELEASE) == 0 && release_writes == 1);
    assert(run_app(MODE_RELEASE_ERROR) == 1 && release_writes == 1);
    printf("PASS\n");
    return 0;
}
