/* USB Bluetooth pairing controls.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_BT_H
#define P4_BT_H

#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"

#define P4_BT_DEVICES 8

enum p4_bt_state
{
    P4_BT_DISABLED, P4_BT_ABSENT, P4_BT_STARTING, P4_BT_IDLE,
    P4_BT_SEARCHING, P4_BT_CONNECTING, P4_BT_CONNECTED,
    P4_BT_DISCONNECTING, P4_BT_ERROR,
};

enum p4_bt_error
{
    P4_BT_OK, P4_BT_INIT_FAILED, P4_BT_INIT_TIMEOUT,
    P4_BT_NO_CLASSIC, P4_BT_CONNECT_FAILED, P4_BT_CONNECT_TIMEOUT,
    P4_BT_STORAGE_FAILED, P4_BT_LAYOUT_FAILED, P4_BT_UNSUPPORTED,
};

/* Known from the Device ID or the connected pad's HID descriptor. */
enum p4_bt_pad
{
    P4_BT_PAD_UNKNOWN, P4_BT_PAD_DS4, P4_BT_PAD_DS5, P4_BT_PAD_HID,
};

#define P4_BT_NAME_SIZE 16

struct p4_bt_device
{
    uint8_t address[6];
    enum p4_bt_pad pad;
    bool paired, found;
    char name[P4_BT_NAME_SIZE];
};

struct p4_bt_info
{
    enum p4_bt_state state;
    enum p4_bt_error error;
    uint8_t adapter[6], active[6];
    bool auto_connect, persistent;
    unsigned count, completed;
    struct p4_bt_device devices[P4_BT_DEVICES];
};

enum p4_bt_action
{
    P4_BT_SEARCH, P4_BT_STOP_SEARCH, P4_BT_CONNECT,
    P4_BT_DISCONNECT, P4_BT_FORGET, P4_BT_FORGET_ALL,
    P4_BT_AUTO_ON, P4_BT_AUTO_OFF,
};

#if CONFIG_PCSX_P4_USB_BT
void p4_bt_init(void);
uint32_t p4_bt_read(void);
bool p4_bt_connected(void);
void p4_bt_get_info(struct p4_bt_info *info);
/* Queues work on CPU1. Connect/forget identify the selected pad by address. */
bool p4_bt_request(enum p4_bt_action action, const uint8_t address[6]);
/* Always taken, also while a request waits: drops a queued search and ends
   a running one. A connection waiting for that search, queued or taken, is
   not made; requests after the stop are kept. */
void p4_bt_stop_search(void);
#else
static inline void p4_bt_init(void) { }
static inline uint32_t p4_bt_read(void) { return 0; }
static inline bool p4_bt_connected(void) { return false; }
static inline void p4_bt_stop_search(void) { }
static inline void p4_bt_get_info(struct p4_bt_info *info)
{
    *info = (struct p4_bt_info){.state = P4_BT_DISABLED};
}
static inline bool p4_bt_request(enum p4_bt_action action,
        const uint8_t address[6])
{
    (void)action;
    (void)address;
    return false;
}
#endif

#endif
