/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Wi-Fi for the menu through the ESP-Hosted co-processor: started only on
   request, never at boot. */

#ifndef P4_WIFI_H
#define P4_WIFI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

#define P4_WIFI_SCAN_MAX 24

struct p4_wifi_ap
{
    char ssid[33];
    int8_t rssi;
    bool secure;
};

/** Start the Wi-Fi co-processor and the station, without connecting. */
esp_err_t p4_wifi_open(void);

/** Scan for access points, strongest first, one per name. */
size_t p4_wifi_scan(struct p4_wifi_ap *aps, size_t max);

/**
 * Join a network and wait for an address.
 *
 * @param password A passphrase, or a WPA2 key as 64 hex digits.
 * @param address Set to the IPv4 address on success.
 * @param psk Set to the WPA2 key of a passphrase that joined a WPA2
 *        network, as 64 hex digits; empty otherwise. At least 65 bytes.
 * @return ESP_ERR_NOT_FOUND without the network, ESP_ERR_INVALID_ARG when
 *         the password is refused, ESP_ERR_TIMEOUT without an answer.
 */
esp_err_t p4_wifi_connect(const char *ssid, const char *password,
        char *address, size_t size, char *psk, size_t psk_size);

/** End a join in progress from another task; it returns
    ESP_ERR_INVALID_STATE. */
void p4_wifi_cancel(void);

/**
 * Turn the open radio into a WPA2 access point; the next open makes it a
 * station again.
 *
 * @param address Set to the access point's IPv4 address.
 */
esp_err_t p4_wifi_start_ap(const char *ssid, const char *password,
        char *address, size_t size);

/** Stop the radio; the next open starts it again quickly. */
void p4_wifi_close(void);

/** With CONFIG_PCSX_P4_WIFI_MEMORY_LOG, logs internal free, minimum and largest
    block and the largest DMA block; when names the moment. */
#if CONFIG_PCSX_P4_WIFI_MEMORY_LOG
void p4_wifi_log_memory(const char *when);
#else
static inline void p4_wifi_log_memory(const char *when)
{
    (void)when;
}
#endif

#endif /* P4_WIFI_H */
