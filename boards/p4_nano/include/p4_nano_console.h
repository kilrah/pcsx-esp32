/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_CONSOLE_H
#define P4_NANO_CONSOLE_H

#include <stddef.h>
#include <stdint.h>

/* Starts UART console commands and log output. */
void p4_nano_console_start(void);
/* Waits until earlier output is sent. */
void p4_nano_console_drain(void);
/* Prints console data unfiltered, without splitting log lines. */
int p4_nano_console_printf(const char *format, ...)
        __attribute__((format(printf, 1, 2)));
/* Prints "TAG <base64>" lines with up to 57 input bytes each. */
void p4_nano_console_base64(const char *tag, const uint8_t *data, size_t size);

#endif
