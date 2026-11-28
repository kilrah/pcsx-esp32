/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_USB_BT_H
#define P4_USB_BT_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"
#include "usb/usb_types_stack.h"

/* Adds the buttons pressed since previous to p4_usb_pad_pressed(). */
void p4_usb_pad_press(uint32_t previous, uint32_t buttons);

enum p4_usb_bt_state
{
    P4_USB_BT_ABSENT, P4_USB_BT_STARTING, P4_USB_BT_READY, P4_USB_BT_ERROR,
};

struct p4_usb_bt_info
{
    enum p4_usb_bt_state state;
    esp_err_t error;
    unsigned received;
    bool active;
};

/* Hooks run on CPU1. Poll runs on the USB task after init: ESP_OK keeps the
   host, ESP_ERR_INVALID_STATE restarts it, and other errors stop it. Init,
   stop, and close run on the stack task around enable and disable; deinit
   runs after the host is released. */
struct p4_usb_bt_profile
{
    void (*attached)(void);
    esp_err_t (*init)(void);
    esp_err_t (*poll)(void);
    void (*stop)(bool removed);
    void (*close)(void);
    void (*deinit)(void);
};

#if CONFIG_PCSX_P4_USB_BT
void p4_usb_bt_set_profile(const struct p4_usb_bt_profile *profile);
/* At boot, before an adapter can start: reads the partition table on an
   internal stack, and skips Bluetooth for one boot after a fault in its start. */
void p4_usb_bt_prepare(void);
void p4_usb_bt_get_info(struct p4_usb_bt_info *info);
bool p4_usb_bt_match(const usb_device_desc_t *device,
        const usb_config_desc_t *config);
void p4_usb_bt_attach(uint8_t address);
void p4_usb_bt_poll(void);
void p4_usb_bt_shutdown(void);
#else
static inline void p4_usb_bt_set_profile(const struct p4_usb_bt_profile *profile)
{
    (void)profile;
}
static inline void p4_usb_bt_prepare(void) { }
static inline void p4_usb_bt_get_info(struct p4_usb_bt_info *info)
{
    *info = (struct p4_usb_bt_info){0};
}
static inline bool p4_usb_bt_match(const usb_device_desc_t *device,
        const usb_config_desc_t *config)
{
    (void)device;
    (void)config;
    return false;
}
static inline void p4_usb_bt_attach(uint8_t address) { (void)address; }
static inline void p4_usb_bt_poll(void) { }
static inline void p4_usb_bt_shutdown(void) { }
#endif

#endif
