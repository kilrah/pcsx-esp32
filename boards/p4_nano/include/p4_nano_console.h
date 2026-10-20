/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_CONSOLE_H
#define P4_NANO_CONSOLE_H

#include "p4_board.h"

/* Starts UART console commands and log output. */
void p4_nano_console_start(void);
/* Waits until earlier output is sent. */
void p4_nano_console_drain(void);

#endif
