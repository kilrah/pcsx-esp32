/* Shared codec and touch control bus.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_I2C_H
#define P4_I2C_H

#include "driver/i2c_master.h"

/* Called serially during board initialization and shutdown. */
esp_err_t p4_i2c_acquire(i2c_master_bus_handle_t *bus);
void p4_i2c_release(void);

#endif
