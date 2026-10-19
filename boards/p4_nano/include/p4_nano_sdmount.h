/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_SDMOUNT_H
#define P4_NANO_SDMOUNT_H

#include <stdbool.h>

#include "esp_err.h"

#define P4_NANO_SD_ATTEMPTS 3
/* The card's supply is off this long in a power cycle, then settles. */
#define P4_NANO_SD_OFF_MS 500
#define P4_NANO_SD_ON_MS 20

struct p4_nano_sd_ops
{
    /* One mount attempt */
    esp_err_t (*mount)(void);
    /* The SD pins driven to 0 (true) or released (false) */
    void (*pins_low)(bool low);
    /* The card's supply switch */
    void (*power)(bool on);
    void (*delay_ms)(unsigned ms);
};

/* Card init failures, which a power cycle may clear */
bool p4_nano_sd_retryable(esp_err_t error);
/* Failures after which IDF leaves nothing registered, so the card can be
   mounted again without a restart: card init failures and a failed FAT
   mount (ESP_FAIL). After others, such as ESP_ERR_NO_MEM from saving the
   mount context, the FAT drive and VFS path may stay registered. */
bool p4_nano_sd_can_remount(esp_err_t error);
/* Mounts the card, with a power cycle before each retry. */
esp_err_t p4_nano_sd_mount(const struct p4_nano_sd_ops *ops);

#endif
