/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SERIAL_PAD_SERIAL_H
#define SERIAL_PAD_SERIAL_H

#include <stddef.h>

/* Opens a serial port, 8N1 without flow control, with non-blocking reads.
   DTR and RTS are released together, so opening does not reset the board.
   Returns a port handle, or -1 on failure. */
int serial_open(const char *path, unsigned baud);

/* Resets the board by pulsing RTS, which drives EN; DTR stays released so
   the board boots the app. */
void serial_reset(int port);

/* Returns the byte count, zero when no data is ready, or -1 on error. */
int serial_read(int port, void *data, size_t size);

/* Writes what the port takes now without waiting. Returns the byte count,
   zero when the port is full, or -1 on error. */
int serial_write(int port, const void *data, size_t size);

void serial_close(int port);

#endif
