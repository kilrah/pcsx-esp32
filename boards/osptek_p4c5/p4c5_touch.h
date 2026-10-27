/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4C5_TOUCH_H
#define P4C5_TOUCH_H

#include "esp_err.h"
#include "p4_virtual_pad.h"

esp_err_t p4c5_touch_init(void (*changed)(void));
void p4c5_touch_shutdown(void);
bool p4c5_touch_available(void);
bool p4c5_touch_enabled(void);
void p4c5_touch_set_enabled(bool enabled);
void p4c5_touch_cancel(void);
/* One atomic snapshot: visibility in bit 31, logical buttons in bits 0..16. */
uint32_t p4c5_touch_read(void);
/* Bits 0..16 pressed since the last call */
uint32_t p4c5_touch_pressed(void);

#endif
