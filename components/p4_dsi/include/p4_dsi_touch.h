/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_DSI_TOUCH_H
#define P4_DSI_TOUCH_H

#include <stdbool.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "p4_virtual_pad.h"

/* A touch controller on the shared I2C bus, from the board */
struct p4_dsi_touch_chip
{
    const char *name;
    /* I2C address, and another one it may answer at (0: none) */
    uint16_t address, alt_address;
    uint32_t scl_hz;
    /* Interrupt pin (any edge: a report changed), or -1 to poll */
    int int_pin;
    /* Before the first probe, or NULL */
    esp_err_t (*reset)(void);
    /* After the device is added: checks it and logs what it reports */
    esp_err_t (*probe)(i2c_master_dev_handle_t device);
    /* One report: contacts in shown panel pixels. False when the read or
       the report failed; result then holds the I2C error, if any. */
    bool (*read)(i2c_master_dev_handle_t device, struct p4_touch_contact *contacts,
            esp_err_t *result);
};
extern const struct p4_dsi_touch_chip p4_dsi_touch_chip;

esp_err_t p4_dsi_touch_init(void (*changed)(void));
void p4_dsi_touch_shutdown(void);
bool p4_dsi_touch_available(void);
bool p4_dsi_touch_enabled(void);
void p4_dsi_touch_set_enabled(bool enabled);
void p4_dsi_touch_cancel(void);
/* One atomic snapshot: visibility in bit 31, logical buttons in bits 0..16. */
uint32_t p4_dsi_touch_read(void);
/* Bits 0..16 pressed since the last call */
uint32_t p4_dsi_touch_pressed(void);

#endif
