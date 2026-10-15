/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_CONSOLE_H
#define P4_NANO_CONSOLE_H

/* Starts UART console commands and log output. */
void p4_nano_console_start(void);
/* Waits until earlier output is sent. */
void p4_nano_console_drain(void);
/* Prints screenshot data like printf, unfiltered, without splitting log lines. */
int p4_nano_console_printf(const char *format, ...)
        __attribute__((format(printf, 1, 2)));

#endif
