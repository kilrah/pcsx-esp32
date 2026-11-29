/* USB gamepad input on the P4C5 USB-A port (high-speed OTG).
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_USB_PAD_H
#define P4_USB_PAD_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

/* Bits 0..15 are RetroPad buttons (the PCSX_SERIAL_* masks), bit 16 Home. */
#define P4_USB_PAD_HOME (1u << 16)

#if CONFIG_PCSX_P4_USB_PAD
/* Supports XInput (Xbox 360 class), Xbox One, Switch Pro Controller,
   DualShock 4 and DualSense devices. With CONFIG_PCSX_P4_USB_BT, USB HCI
   adapters provide Bluetooth Classic HID pads. The USB tasks run on CPU0
   with the GPU thread (else CPU1), the Bluetooth tasks on CPU1. */
esp_err_t p4_usb_pad_init(void);
/* Held buttons of the wired and Bluetooth pads, or 0 without a pad. */
uint32_t p4_usb_pad_read(void);
/* Buttons pressed since the last call. */
uint32_t p4_usb_pad_pressed(void);
/* True while a wired pad is open or a Bluetooth pad is connected. */
bool p4_usb_pad_active(void);
void p4_usb_pad_shutdown(void);
#else
static inline esp_err_t p4_usb_pad_init(void) { return ESP_OK; }
static inline uint32_t p4_usb_pad_read(void) { return 0; }
static inline uint32_t p4_usb_pad_pressed(void) { return 0; }
static inline bool p4_usb_pad_active(void) { return false; }
static inline void p4_usb_pad_shutdown(void) { }
#endif

#endif /* P4_USB_PAD_H */
