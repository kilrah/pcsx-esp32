/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* tools/serial-pad: the key table, and the pad state: no input before the
   first reply, buttons on a change and every 100 ms, none without focus,
   commands with the slot, save and load results by their own operation and
   slot, the game state for stop or resume, a new boot. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <SDL_scancode.h>

#include "keys.h"
#include "pad.h"
#include "pcsx_serial_protocol.h"

struct sent
{
    uint64_t ms;
    uint16_t buttons, command;
};

static struct sent sent_log[4096];
static unsigned logged, total;
static uint64_t now;

/* One tick at now; logs the message when one is due. */
static void tick(struct pad *pad, uint16_t buttons, bool focused)
{
    uint8_t m[PCSX_SERIAL_MESSAGE_SIZE];

    memset(m, 0xee, sizeof(m));
    if (!pad_tick(pad, now, buttons, focused, m))
    {
        for (size_t i = 0; i < sizeof(m); i++)
            assert(m[i] == 0xee);
        return;
    }
    assert(logged < 4096);
    assert(pcsx_serial_read_u32(m) == PCSX_SERIAL_MAGIC);
    assert(pcsx_serial_read_u16(m + 4) == PCSX_SERIAL_VERSION);
    assert(pcsx_serial_read_u16(m + 6) == PCSX_SERIAL_TYPE_INPUT);
    assert(pcsx_serial_read_u32(m + 8) == PCSX_SERIAL_INPUT_SIZE);
    assert(pcsx_serial_read_u32(m + 12) == ++total);
    sent_log[logged++] = (struct sent){now, pcsx_serial_read_u16(m + 24),
        pcsx_serial_read_u16(m + 26)};
}

/* Ticks every 10 ms for ms with the given buttons and focus. */
static void run(struct pad *pad, unsigned ms, uint16_t buttons, bool focused)
{
    for (unsigned t = 0; t < ms; t += 10)
    {
        now += 10;
        tick(pad, buttons, focused);
    }
}

static void result(struct pad *pad, const char *line, const char *want)
{
    pad_line(pad, line);
    if (strcmp(pad->result, want))
    {
        fprintf(stderr, "after \"%s\": \"%s\", want \"%s\"\n", line, pad->result, want);
        assert(0);
    }
}

static void test_keys(void)
{
    static const struct
    {
        int scancode;
        uint16_t button;
    } want[] = {
        {SDL_SCANCODE_UP, PCSX_SERIAL_UP}, {SDL_SCANCODE_DOWN, PCSX_SERIAL_DOWN},
        {SDL_SCANCODE_LEFT, PCSX_SERIAL_LEFT}, {SDL_SCANCODE_RIGHT, PCSX_SERIAL_RIGHT},
        {SDL_SCANCODE_RETURN, PCSX_SERIAL_START}, {SDL_SCANCODE_BACKSPACE, PCSX_SERIAL_SELECT},
        {SDL_SCANCODE_X, PCSX_SERIAL_A}, {SDL_SCANCODE_Z, PCSX_SERIAL_B},
        {SDL_SCANCODE_V, PCSX_SERIAL_X}, {SDL_SCANCODE_C, PCSX_SERIAL_Y},
        {SDL_SCANCODE_A, PCSX_SERIAL_L}, {SDL_SCANCODE_S, PCSX_SERIAL_R},
        {SDL_SCANCODE_D, PCSX_SERIAL_L2}, {SDL_SCANCODE_F, PCSX_SERIAL_R2},
    };
    static const int commands[] = {SDL_SCANCODE_F2, SDL_SCANCODE_F5, SDL_SCANCODE_F6,
        SDL_SCANCODE_F7, SDL_SCANCODE_F8, SDL_SCANCODE_F10, SDL_SCANCODE_Q, SDL_SCANCODE_ESCAPE,
        SDL_SCANCODE_MINUS, SDL_SCANCODE_EQUALS};
    uint8_t pressed[SDL_NUM_SCANCODES] = {0};
    uint16_t all = 0;
    unsigned count = 0;

    for (const struct pad_key *key = pad_keys; key->button; key++)
        count++;
    assert(count == sizeof(want) / sizeof(want[0]));
    for (size_t i = 0; i < count; i++)
    {
        pressed[want[i].scancode] = 1;
        assert(pad_keyboard_mask(pressed) == want[i].button);
        pressed[want[i].scancode] = 0;
        assert(!(all & want[i].button));
        all |= want[i].button;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++)
        pressed[commands[i]] = 1;
    assert(pad_keyboard_mask(pressed) == 0);
    memset(pressed, 1, sizeof(pressed));
    assert(pad_keyboard_mask(pressed) == all);
}

int main(void)
{
    struct pad pad;

    test_keys();
    pad_init(&pad);

    /* Before the first reply: a status request every 500 ms, no buttons */
    run(&pad, 1200, PCSX_SERIAL_B, true);
    assert(logged == 3);
    for (unsigned i = 0; i < 3; i++)
        assert(sent_log[i].command == PCSX_SERIAL_COMMAND_STATUS && !sent_log[i].buttons
                && sent_log[i].ms == 10 + 500 * i);
    pad_line(&pad, "I (1) p4_nano_console: SERIAL seq=3 command=status slot=0 result=done");
    pad_line(&pad, "I (1) pcsx: Game state: running, frames=10");
    assert(pad.ready && pad.stopped == 0);

    /* Held: sent at once and every 100 ms; a change goes out at once */
    logged = 0;
    run(&pad, 300, PCSX_SERIAL_B, true);
    run(&pad, 50, PCSX_SERIAL_B | PCSX_SERIAL_UP, true);
    run(&pad, 200, 0, true);
    assert(logged == 6);
    uint64_t start = sent_log[0].ms;
    const struct sent want[] = {{start, PCSX_SERIAL_B, 0}, {start + 100, PCSX_SERIAL_B, 0},
        {start + 200, PCSX_SERIAL_B, 0}, {start + 300, PCSX_SERIAL_B | PCSX_SERIAL_UP, 0},
        {start + 350, 0, 0}, {start + 450, 0, 0}};
    for (unsigned i = 0; i < logged; i++)
        assert(sent_log[i].ms == want[i].ms && sent_log[i].buttons == want[i].buttons
                && !sent_log[i].command);

    /* Without focus the buttons are released at once */
    logged = 0;
    run(&pad, 100, PCSX_SERIAL_START, true);
    run(&pad, 10, PCSX_SERIAL_START, false);
    assert(logged == 2 && sent_log[0].buttons == PCSX_SERIAL_START && sent_log[1].buttons == 0
            && sent_log[1].ms == sent_log[0].ms + 100);

    /* Commands carry the held buttons and the slot */
    logged = 0;
    pad.slot = 3;
    assert(pad_command(&pad, PCSX_SERIAL_COMMAND_SAVE_STATE));
    pad.slot = 7;
    assert(pad_command(&pad, PCSX_SERIAL_COMMAND_LOAD_STATE));
    assert(pad_command(&pad, PCSX_SERIAL_COMMAND_HOME));
    run(&pad, 30, PCSX_SERIAL_L, true);
    assert(logged == 3);
    assert(sent_log[0].command == (PCSX_SERIAL_COMMAND_SAVE_STATE | 3 << 8)
            && sent_log[1].command == (PCSX_SERIAL_COMMAND_LOAD_STATE | 7 << 8)
            && sent_log[2].command == PCSX_SERIAL_COMMAND_HOME);
    assert(sent_log[0].buttons == PCSX_SERIAL_L && sent_log[2].buttons == PCSX_SERIAL_L);
    for (unsigned i = 0; i < PAD_QUEUE; i++)
        assert(pad_command(&pad, PCSX_SERIAL_COMMAND_STATUS));
    assert(!pad_command(&pad, PCSX_SERIAL_COMMAND_STATUS));
    run(&pad, 10 * PAD_QUEUE, 0, true);
    assert(!pad.queue_count);

    /* Save and load results */
    pad.slot = 3;
    pad_command(&pad, PCSX_SERIAL_COMMAND_SAVE_STATE);
    run(&pad, 10, 0, true);
    assert(!strcmp(pad.result, "save 3 ..."));
    result(&pad, "I (2) p4_nano_console: SERIAL seq=40 command=save slot=3 result=queued",
            "save 3 ...");
    result(&pad, "I (2) pcsx_state: State saved: /sdcard/states/ps1/x/x.state3",
            "save 3 complete");
    pad_command(&pad, PCSX_SERIAL_COMMAND_LOAD_STATE);
    run(&pad, 10, 0, true);
    result(&pad, "W (3) pcsx: State load slot 3 failed: ESP_ERR_NOT_FOUND", "load 3 failed");
    pad_command(&pad, PCSX_SERIAL_COMMAND_LOAD_STATE);
    run(&pad, 10, 0, true);
    result(&pad, "I (3) p4_nano_console: SERIAL seq=42 command=load slot=3 result=busy",
            "load 3 busy");
    result(&pad, "I (3) pcsx_state: State loaded: /sdcard/states/ps1/x/x.state", "load 0 complete");
    result(&pad, "I (3) pcsx_state: State loaded: /sdcard/states/ps1/x/x.state7.bak",
            "load 7 complete");
    result(&pad, "W (3) p4_nano_console: State request busy", "load 7 complete");

    /* A late result of an earlier request does not complete a later one:
       save 3 queued, load 7 sent, save 3 done, load 7 rejected */
    pad_command(&pad, PCSX_SERIAL_COMMAND_SAVE_STATE);
    run(&pad, 10, 0, true);
    result(&pad, "I (4) p4_nano_console: SERIAL seq=50 command=save slot=3 result=queued",
            "save 3 ...");
    pad.slot = 7;
    pad_command(&pad, PCSX_SERIAL_COMMAND_LOAD_STATE);
    run(&pad, 10, 0, true);
    assert(!strcmp(pad.result, "load 7 ..."));
    pad.slot = 8;
    result(&pad, "I (4) pcsx_state: State saved: /sdcard/states/ps1/x/x.state3",
            "save 3 complete");
    result(&pad, "I (4) p4_nano_console: SERIAL seq=51 command=load slot=7 result=busy",
            "load 7 busy");

    /* The result before the queued reply */
    pad.slot = 2;
    pad_command(&pad, PCSX_SERIAL_COMMAND_SAVE_STATE);
    run(&pad, 10, 0, true);
    result(&pad, "I (5) pcsx_state: State saved: /sdcard/states/ps1/x/x.state2",
            "save 2 complete");
    result(&pad, "I (5) p4_nano_console: SERIAL seq=52 command=save slot=2 result=queued",
            "save 2 complete");
    result(&pad, "W (5) pcsx: State save slot 2 failed: ESP_FAIL", "save 2 failed");

    /* Stop or resume by the game state in the console */
    logged = 0;
    pad_command(&pad, PAD_PAUSE);
    pad_line(&pad, "I (4) pcsx: Game stopped at frame 99; send resume to continue");
    pad_command(&pad, PAD_PAUSE);
    pad_line(&pad, "I (4) pcsx: Game resumed at frame 99");
    pad_command(&pad, PAD_PAUSE);
    pad_line(&pad, "I (4) pcsx: Game state: stopped, frames=99");
    pad_command(&pad, PAD_PAUSE);
    run(&pad, 40, 0, true);
    assert(logged == 4 && sent_log[0].command == PCSX_SERIAL_COMMAND_STOP
            && sent_log[1].command == PCSX_SERIAL_COMMAND_RESUME
            && sent_log[2].command == PCSX_SERIAL_COMMAND_STOP
            && sent_log[3].command == PCSX_SERIAL_COMMAND_RESUME);

    /* The volume from the console */
    assert(pad.speaker == -1);
    pad_line(&pad, "I (5) p4_nano: Volume: -9 dB");
    assert(pad.speaker == 1 && pad.volume_db == -9);
    pad_line(&pad, "I (5) p4_nano: Volume: 0 dB");
    assert(pad.speaker == 1 && pad.volume_db == 0);
    pad_line(&pad, "W (5) p4_nano: Volume: no speaker");
    assert(!pad.speaker);
    pad_line(&pad, "I (5) p4_nano: Volume: -60 dB");
    assert(pad.speaker == 1 && pad.volume_db == -60);

    /* A new boot: back to status requests; queued commands are dropped */
    pad_command(&pad, PCSX_SERIAL_COMMAND_HOME);
    unsigned boots = pad.boots;
    pad_line(&pad, "I (1279) cpu_start: Pro cpu start user code");
    assert(!pad.ready && !pad.queue_count && pad.stopped == -1 && pad.speaker == -1
            && pad.boots == boots + 1);
    logged = 0;
    run(&pad, 10, PCSX_SERIAL_B, true);
    assert(logged == 1 && sent_log[0].command == PCSX_SERIAL_COMMAND_STATUS
            && !sent_log[0].buttons);
    printf("PASS\n");
    return 0;
}
