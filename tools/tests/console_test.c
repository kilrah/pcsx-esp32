/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

static char uart[4096];
static size_t uart_size;
static unsigned uart_calls;
vprintf_like_t mock_vprintf;

int uart_write_bytes(int port, const void *data, size_t size)
{
    assert(uart_size + size <= sizeof(uart));
    memcpy(uart + uart_size, data, size);
    uart_size += size;
    uart_calls++;
    return size;
}

#include "p4_nano_console.c"

void pcsx_control_set_running(bool running) {}
void pcsx_control_status(void) {}
static unsigned events;
static unsigned writers[2];
void pcsx_profile_disturb(enum pcsx_profile_disturbance event)
{
    events |= event;
}
void pcsx_profile_output_begin(bool screenshot)
{
    writers[screenshot]++;
    events |= screenshot ? PCSX_PROFILE_SCREENSHOT : PCSX_PROFILE_LOG;
}
void pcsx_profile_output_end(bool screenshot)
{
    assert(writers[screenshot]);
    writers[screenshot]--;
}
void mock_before_take(void)
{
    /* A writer is tracked before it can wait for the console mutex. */
    assert(writers[0] + writers[1] == 1);
}
esp_err_t p4_nano_lcd_screenshot(void) { return ESP_OK; }

static void reset(void)
{
    assert(!writers[0] && !writers[1]);
    uart_size = uart_calls = events = 0;
}

static int log_line(const char *format, ...)
{
    va_list args;
    int length;

    va_start(args, format);
    length = mock_vprintf(format, args);
    va_end(args);
    return length;
}

int main(void)
{
    /* Before start, output goes through stdio. */
    assert(p4_nano_console_printf("early\n") == 6);
    assert(!uart_calls);

    p4_nano_console_start();
    assert(mock_vprintf == console_vprintf);

    /* Log lines and screenshot data mark a profiling range. */
    reset();
    log_line("log\n");
    assert(events == PCSX_PROFILE_LOG);
    reset();
    p4_nano_console_printf("SS\n");
    assert(events == PCSX_PROFILE_SCREENSHOT);
    reset();
#if CONFIG_ESP_CONSOLE_SECONDARY_NONE
    char text[LINE_BYTES + 1];

    assert(p4_nano_console_printf("first\nsecond\n") == 13);
    assert(uart_calls == 1 && uart_size == 15);
    assert(!memcmp(uart, "first\r\nsecond\r\n", 15));

    reset();
    assert(log_line("%s %d", "no newline", 7) == 12);
    assert(uart_calls == 1 && uart_size == 12 && !memcmp(uart, "no newline 7", 12));

    /* Longest message written directly, all newlines. */
    reset();
    memset(text, '\n', LINE_BYTES - 1);
    text[LINE_BYTES - 1] = '\0';
    assert(p4_nano_console_printf("%s", text) == LINE_BYTES - 1);
    assert(uart_calls == 1 && uart_size == 2 * (LINE_BYTES - 1));
    assert(!memcmp(uart, "\r\n\r\n", 4) && !memcmp(uart + uart_size - 2, "\r\n", 2));

    /* Longer messages go through stdio. */
    reset();
    memset(text, 'x', LINE_BYTES);
    text[LINE_BYTES] = '\0';
    assert(log_line("%s", text) == LINE_BYTES);
    assert(!uart_calls);
#else
    reset();
    assert(p4_nano_console_printf("first\nsecond\n") == 13);
    assert(log_line("%s\n", "line") == 5);
    assert(!uart_calls);
#endif
    puts("console OK");
    return 0;
}
