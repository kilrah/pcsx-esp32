/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcsx_serial.h"

static int64_t now_us;
static unsigned timer_reads;
/* A message that the console task holds right after the next timer read. */
static uint16_t hold_after_read;

int64_t esp_timer_get_time(void)
{
    int64_t now = now_us;
    uint16_t buttons = hold_after_read;

    timer_reads++;
    if (buttons)
    {
        hold_after_read = 0;
        now_us++;
        pcsx_serial_hold(buttons);
    }
    return now;
}

#define MAX_EVENTS 4096

/* Events in order: 'L' line, 'I' input, 'R' reject. */
static struct event
{
    char kind;
    char line[PCSX_SERIAL_LINE_BYTES];
    struct pcsx_serial_input input;
    enum pcsx_serial_reject reason;
} events[MAX_EVENTS];
static size_t event_count;

static struct event *add(char kind)
{
    assert(event_count < MAX_EVENTS);
    struct event *event = &events[event_count++];
    memset(event, 0, sizeof(*event));
    event->kind = kind;
    return event;
}

static void on_line(void *context, const char *line)
{
    assert(context == &event_count);
    assert(strlen(line) < PCSX_SERIAL_LINE_BYTES);
    strcpy(add('L')->line, line);
}

static void on_input(void *context, const struct pcsx_serial_input *input)
{
    add('I')->input = *input;
}

static void on_reject(void *context, enum pcsx_serial_reject reason)
{
    add('R')->reason = reason;
}

static const struct pcsx_serial_handler handler = {on_line, on_input, on_reject, &event_count};
static struct pcsx_serial_parser parser;

static void start(void)
{
    pcsx_serial_parser_init(&parser);
    event_count = 0;
}

static void parse(const void *data, size_t size)
{
    pcsx_serial_parse(&parser, data, size, &handler);
}

static void text(const char *s)
{
    parse(s, strlen(s));
}

static void message(uint8_t *m, uint32_t sequence, uint16_t buttons, uint16_t command)
{
    pcsx_serial_write_input(m, sequence, 0x0102030405060708ull, buttons, command);
}

static void expect_line(size_t i, const char *line)
{
    assert(i < event_count && events[i].kind == 'L' && !strcmp(events[i].line, line));
}

static void expect_input(size_t i, uint32_t sequence, uint16_t buttons, uint16_t command)
{
    assert(i < event_count && events[i].kind == 'I');
    assert(events[i].input.sequence == sequence && events[i].input.buttons == buttons
            && events[i].input.command == command);
}

static void expect_reject(size_t i, enum pcsx_serial_reject reason)
{
    assert(i < event_count && events[i].kind == 'R' && events[i].reason == reason);
}

static void test_layout(void)
{
    uint8_t m[PCSX_SERIAL_MESSAGE_SIZE];
    static const uint8_t expected[PCSX_SERIAL_MESSAGE_SIZE] = {
        0x89, 'P', 'S', 'X', 0, 1, 0, 3, 0, 0, 0, 4,
        0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4, 5, 6, 7, 8,
        0x01, 0x08, 0x03, 0x02,
    };

    assert(PCSX_SERIAL_MESSAGE_SIZE == 28);
    message(m, 0xdeadbeef, PCSX_SERIAL_START | PCSX_SERIAL_A,
            PCSX_SERIAL_COMMAND_LOAD_STATE | 3 << 8);
    assert(!memcmp(m, expected, sizeof(m)));
    assert(PCSX_SERIAL_COMMAND_ID(0x0302) == PCSX_SERIAL_COMMAND_LOAD_STATE);
    assert(PCSX_SERIAL_COMMAND_ARG(0x0302) == 3);
}

static void test_messages_and_text(void)
{
    uint8_t m[PCSX_SERIAL_MESSAGE_SIZE];

    /* Lines around a message; CR LF gives an empty line, as before. */
    start();
    text("status\n");
    message(m, 1, PCSX_SERIAL_START, 0);
    parse(m, sizeof(m));
    text("stop\r\n");
    assert(event_count == 4);
    expect_line(0, "status");
    expect_input(1, 1, PCSX_SERIAL_START, 0);
    expect_line(2, "stop");
    expect_line(3, "");

    /* A message inside a partial line leaves the line intact. */
    start();
    text("sta");
    message(m, 2, 0, PCSX_SERIAL_COMMAND_STATUS);
    parse(m, sizeof(m));
    text("tus\n");
    assert(event_count == 2);
    expect_input(0, 2, 0, PCSX_SERIAL_COMMAND_STATUS);
    expect_line(1, "status");

    /* Byte by byte, then two messages in one read. */
    start();
    message(m, 3, 0xffff, 0x0901);
    for (size_t i = 0; i < sizeof(m); i++)
    {
        assert(!event_count);
        parse(m + i, 1);
    }
    assert(event_count == 1);
    expect_input(0, 3, 0xffff, 0x0901);
    uint8_t two[2 * PCSX_SERIAL_MESSAGE_SIZE];
    message(two, 4, 1, 0);
    message(two + PCSX_SERIAL_MESSAGE_SIZE, 5, 2, 0);
    parse(two, sizeof(two));
    assert(event_count == 3);
    expect_input(1, 4, 1, 0);
    expect_input(2, 5, 2, 0);

    /* The magic inside the payload fields is data. */
    start();
    message(m, 0x89505358, 0x8950, 0x5358);
    parse(m, sizeof(m));
    assert(event_count == 1);
    expect_input(0, 0x89505358, 0x8950, 0x5358);

    /* Long lines keep their first PCSX_SERIAL_LINE_BYTES - 1 bytes. */
    char long_line[PCSX_SERIAL_LINE_BYTES + 10];
    memset(long_line, 'x', sizeof(long_line) - 2);
    long_line[sizeof(long_line) - 2] = '\n';
    long_line[sizeof(long_line) - 1] = '\0';
    start();
    text(long_line);
    assert(event_count == 1);
    long_line[PCSX_SERIAL_LINE_BYTES - 1] = '\0';
    expect_line(0, long_line);
}

static void test_resync(void)
{
    uint8_t m[PCSX_SERIAL_MESSAGE_SIZE], buffer[4 * PCSX_SERIAL_MESSAGE_SIZE];

    /* Partial magics before a message: the bytes after the first become
       text again. */
    static const char *const prefixes[] = {"\x89", "\x89P", "\x89PS", "\x89\x89", "\x89Pq"};
    for (size_t p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++)
    {
        size_t n = strlen(prefixes[p]);
        start();
        memcpy(buffer, prefixes[p], n);
        message(buffer + n, 7, 0x10, 0);
        parse(buffer, n + PCSX_SERIAL_MESSAGE_SIZE);
        text("\n");
        assert(event_count == 2);
        expect_input(0, 7, 0x10, 0);
        assert(events[1].kind == 'L');
    }
    start();
    text("\x89" "stop\n");
    assert(event_count == 1);
    expect_line(0, "stop");

    /* Rejected headers; the next message still arrives. */
    static const struct
    {
        size_t offset;
        uint8_t value;
        enum pcsx_serial_reject reason;
    } bad[] = {
        {5, 2, PCSX_SERIAL_REJECT_VERSION},
        {4, 1, PCSX_SERIAL_REJECT_VERSION},
        {7, 4, PCSX_SERIAL_REJECT_TYPE},
        {6, 1, PCSX_SERIAL_REJECT_TYPE},
        {11, 5, PCSX_SERIAL_REJECT_SIZE},
        {8, 1, PCSX_SERIAL_REJECT_SIZE},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        start();
        message(buffer, 8, 0x20, 0);
        buffer[bad[i].offset] = bad[i].value;
        message(buffer + PCSX_SERIAL_MESSAGE_SIZE, 9, 0x40, 0);
        parse(buffer, 2 * PCSX_SERIAL_MESSAGE_SIZE);
        assert(event_count >= 2);
        expect_reject(0, bad[i].reason);
        size_t inputs = 0;
        for (size_t e = 1; e < event_count; e++)
            if (events[e].kind == 'I')
            {
                inputs++;
                expect_input(e, 9, 0x40, 0);
            }
            else
                assert(events[e].kind == 'L');
        assert(inputs == 1);
    }

    /* A message cut short by a new one: the second is kept. */
    start();
    message(buffer, 10, 1, 0);
    message(buffer + 10, 11, 2, 0);
    parse(buffer, 10 + PCSX_SERIAL_MESSAGE_SIZE);
    for (size_t e = 0; e < event_count; e++)
        assert(events[e].kind != 'I' || events[e].input.sequence == 11);
    message(m, 12, 3, 0);
    parse(m, sizeof(m));
    assert(events[event_count - 1].kind == 'I' && events[event_count - 1].input.sequence == 12);
}

/* Messages between random bytes without the whole magic all arrive, in order. */
static void test_noise(void)
{
    static uint8_t stream[200000];
    size_t size = 0;
    uint32_t sent = 0;

    srand(1);
    while (size + 64 + PCSX_SERIAL_MESSAGE_SIZE < sizeof(stream))
    {
        size_t junk = rand() % 40;
        for (size_t i = 0; i < junk; i++)
        {
            /* Often near-magic bytes. */
            static const uint8_t near[] = {0x89, 'P', 'S', 'X', '\n', 0, 1, 3, 4};
            stream[size] = rand() % 2 ? near[rand() % sizeof(near)] : rand();
            if (size >= 3 && pcsx_serial_read_u32(stream + size - 3) == PCSX_SERIAL_MAGIC)
                stream[size] = 0;
            size++;
        }
        /* Junk ending in a partial magic is fine; a full magic is not. */
        sent++;
        pcsx_serial_write_input(stream + size, sent, 0, sent & 0xffff, 0);
        size += PCSX_SERIAL_MESSAGE_SIZE;
    }
    start();
    for (size_t i = 0; i < size;)
    {
        size_t n = 1 + rand() % 50;
        if (n > size - i)
            n = size - i;
        parse(stream + i, n);
        i += n;
        /* Keep the event buffer small. */
        size_t inputs = 0;
        for (size_t e = 0; e < event_count; e++)
            if (events[e].kind == 'I')
                events[inputs++] = events[e];
        event_count = inputs;
        static uint32_t seen;
        for (size_t e = 0; e < event_count; e++)
            assert(events[e].input.sequence == ++seen);
        event_count = 0;
        if (i == size)
            assert(seen == sent);
    }
}

static void test_hold(void)
{
    now_us = 1000;
    timer_reads = 0;
    assert(!pcsx_serial_buttons() && !timer_reads);
    assert(!pcsx_serial_release_expired());

    pcsx_serial_hold(PCSX_SERIAL_START);
    assert(pcsx_serial_buttons() == PCSX_SERIAL_START);
    now_us += PCSX_SERIAL_HOLD_US;
    assert(pcsx_serial_buttons() == PCSX_SERIAL_START);
    assert(pcsx_serial_release_expired());
    now_us++;
    assert(!pcsx_serial_buttons());

    /* Each message replaces the set and restarts the timeout. */
    pcsx_serial_hold(PCSX_SERIAL_A | PCSX_SERIAL_UP);
    now_us += 400000;
    pcsx_serial_hold(PCSX_SERIAL_B);
    now_us += 400000;
    assert(pcsx_serial_buttons() == PCSX_SERIAL_B);
    pcsx_serial_hold(0);
    assert(!pcsx_serial_buttons());
    timer_reads = 0;
    assert(!pcsx_serial_buttons() && !timer_reads);

    /* The console task clears expired buttons, so a timer wrap cannot
       bring them back. */
    pcsx_serial_hold(PCSX_SERIAL_R2);
    now_us += PCSX_SERIAL_HOLD_US + 1;
    assert(!pcsx_serial_release_expired());
    now_us += 1ll << 32;
    assert(!pcsx_serial_buttons() && !pcsx_serial_release_expired());

    /* Across a wrap of the 32-bit time. */
    now_us = (1ll << 32) - 100;
    pcsx_serial_hold(PCSX_SERIAL_X);
    now_us += 300;
    assert(pcsx_serial_buttons() == PCSX_SERIAL_X && pcsx_serial_release_expired());

    /* A message held between the frame's timer read and its time read
       does not release the buttons. */
    pcsx_serial_hold(PCSX_SERIAL_START);
    hold_after_read = PCSX_SERIAL_START;
    assert(pcsx_serial_buttons() == PCSX_SERIAL_START && !hold_after_read);
}

int main(void)
{
    test_layout();
    test_messages_and_text();
    test_resync();
    test_noise();
    test_hold();
    puts("serial OK");
    return 0;
}
