/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Wi-Fi for the menu through the ESP-Hosted co-processor. */

/* ESP-Hosted builds its function table (esp_hosted_os_abstraction.h, also
   through esp_hosted.h) with H_USE_MEMPOOL defined (0 or 1), which adds four
   entries before the SDIO ones. */
#define H_USE_MEMPOOL 1

#include "p4_wifi.h"

#include "sdkconfig.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_hosted.h"
#include "esp_hosted_os_abstraction.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"

/* ESP-Hosted starts its link from a constructor at boot, in every build
   that links it. Here Wi-Fi starts only on request, so that call does
   nothing until p4_wifi_open(). */
static bool s_hosted_requested;

/* ESP-Hosted aligns its SDIO buffers to 64 bytes, and its common pool
   spaces them 1600 bytes apart. DMA buffers in PSRAM must start and end on
   the cache line, 128 bytes with the 512 KB L2 cache: block transfers of
   other buffers fail (ESP_ERR_INVALID_ARG). Its allocations here follow the
   cache line, and block transfers of other buffers go through a line-
   aligned copy. */
#define HOSTED_BOUNCE 2048
/* The PSRAM DMA alignment: the L2 cache line (the L1 line is 64 bytes) */
#if CONFIG_CACHE_L2_CACHE_LINE_SIZE > 64
#define HOSTED_LINE CONFIG_CACHE_L2_CACHE_LINE_SIZE
#else
#define HOSTED_LINE 64
#endif
static const size_t s_hosted_line = HOSTED_LINE;
static uint8_t *s_hosted_tx, *s_hosted_rx;
static int (*s_hosted_write)(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock);
static int (*s_hosted_read)(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock);

static bool hosted_unaligned(const uint8_t *data, uint16_t size)
{
    return size > 1 && (((uintptr_t)data | size) & (s_hosted_line - 1)) && size <= HOSTED_BOUNCE;
}

/* One sender: the SDIO transmit path holds its lock. */
static int hosted_write_line(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock)
{
    uint8_t *from = data;

    if (hosted_unaligned(data, size))
    {
        memcpy(s_hosted_tx, data, size);
        data = s_hosted_tx;
    }
    int result = s_hosted_write(ctx, reg, data, size, lock);
    (void)from;
    /* Diagnostic: the failed block write */
    if (result)
        ESP_LOGE("p4_wifi", "SDIO write %d: reg %08" PRIx32 " data %p (from %p, line %u) size %u bounce %p",
                result, reg, data, from, (unsigned)esp_cache_get_line_size_by_addr(data), (unsigned)size,
                s_hosted_tx);
    return result;
}

/* One reader: the SDIO receive task. */
static int hosted_read_line(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock)
{
    if (!hosted_unaligned(data, size))
        return s_hosted_read(ctx, reg, data, size, lock);
    int result = s_hosted_read(ctx, reg, s_hosted_rx, size, lock);
    if (result == 0)
        memcpy(data, s_hosted_rx, size);
    return result;
}

static void *hosted_malloc_line(size_t size, size_t align)
{
    size_t line = s_hosted_line < align ? align : s_hosted_line;
    void *ptr = NULL;

    size = (size + line - 1) & ~(line - 1);
#if CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM
    ptr = heap_caps_aligned_alloc(line, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
#endif
    if (!ptr)
        ptr = heap_caps_aligned_alloc(line, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    return ptr;
}

int __real_esp_hosted_init(void);
/* The table's own entries, to check the layout before changing it */
void *hosted_malloc_align(size_t size, size_t align);
int hosted_sdio_read_block(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock);
int hosted_sdio_write_block(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock);

int __wrap_esp_hosted_init(void)
{
    if (!s_hosted_requested)
        return ESP_OK;
    /* Before the link allocates its first buffer */
    if (!s_hosted_write)
    {
        if (g_hosted_osi_funcs._h_malloc_align != hosted_malloc_align
                || g_hosted_osi_funcs._h_sdio_read_block != hosted_sdio_read_block
                || g_hosted_osi_funcs._h_sdio_write_block != hosted_sdio_write_block)
        {
            ESP_LOGE("p4_wifi", "ESP-Hosted function table not as expected");
            return ESP_ERR_INVALID_STATE;
        }
        uint8_t *tx = heap_caps_aligned_alloc(s_hosted_line, HOSTED_BOUNCE,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        uint8_t *rx = heap_caps_aligned_alloc(s_hosted_line, HOSTED_BOUNCE,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (!tx || !rx)
        {
            heap_caps_free(tx);
            heap_caps_free(rx);
            return ESP_ERR_NO_MEM;
        }
        s_hosted_tx = tx;
        s_hosted_rx = rx;
        g_hosted_osi_funcs._h_malloc_align = hosted_malloc_line;
        s_hosted_write = g_hosted_osi_funcs._h_sdio_write_block;
        s_hosted_read = g_hosted_osi_funcs._h_sdio_read_block;
        g_hosted_osi_funcs._h_sdio_write_block = hosted_write_line;
        g_hosted_osi_funcs._h_sdio_read_block = hosted_read_line;
        ESP_LOGI("p4_wifi", "SDIO copies on a %u-byte line: tx %p rx %p (cache line %u)", (unsigned)s_hosted_line,
                s_hosted_tx, s_hosted_rx, (unsigned)esp_cache_get_line_size_by_addr(s_hosted_tx));
    }
    return __real_esp_hosted_init();
}

#if CONFIG_PCSX_P4_WIFI

static const char *TAG = "p4_nano";
static esp_netif_t *s_wifi_netif;
/* The access point, made on first use and kept like the driver. */
static esp_netif_t *s_ap_netif;
static bool s_wifi_started;
static bool s_wifi_initialized;
static bool s_hosted_started;

#define JOIN_CONNECTED_BIT BIT0
#define JOIN_FAILED_BIT BIT1
#define JOIN_RETRY_BIT BIT2
#define JOIN_TRIES 3
#define JOIN_TIMEOUT_MS 15000

enum wifi_join
{
    JOIN_IDLE,
    JOIN_PREPARING,
    JOIN_JOINING,
    JOIN_CANCELLED,
};

static EventGroupHandle_t s_menu_events;
/* Published before event handlers start; cancel also runs during open. */
static _Atomic(SemaphoreHandle_t) s_menu_lock;
static bool s_menu_wifi;
static enum wifi_join s_menu_join;
static uint8_t s_menu_reason;
static esp_ip4_addr_t s_menu_address;

static void wifi_event(
        void *arg, esp_event_base_t base, int32_t id, void *data)
{
    SemaphoreHandle_t lock = atomic_load(&s_menu_lock);

    (void)arg;

    xSemaphoreTake(lock, portMAX_DELAY);
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP &&
            s_menu_join == JOIN_JOINING)
    {
        s_menu_address = ((const ip_event_got_ip_t *)data)->ip_info.ip;
        xEventGroupClearBits(s_menu_events, JOIN_RETRY_BIT);
        xEventGroupSetBits(s_menu_events, JOIN_CONNECTED_BIT);
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED &&
            s_menu_join == JOIN_JOINING)
    {
        const wifi_event_sta_disconnected_t *event = data;

        /* The disconnect before a new join can arrive late. */
        if (event->reason != WIFI_REASON_ASSOC_LEAVE)
        {
            s_menu_reason = event->reason;
            xEventGroupClearBits(s_menu_events, JOIN_CONNECTED_BIT);
            xEventGroupSetBits(s_menu_events, JOIN_RETRY_BIT);
        }
    }
    xSemaphoreGive(lock);
}

/* Releases the menu's Wi-Fi driver and interfaces after a failed start.
   ESP-Hosted stays once started: its deinit frees neither the PSRAM task
   stacks nor the TCBs (xTaskCreateStatic), and its tasks share the SDMMC
   controller with the SD card. The next open reuses it: esp_hosted_init()
   returns at once and the link is tried again.
   A driver that does not stop keeps its interfaces, and Wi-Fi stays off
   until a restart (the next open fails). */
static void p4_wifi_teardown(void)
{
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
            wifi_event);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
            wifi_event);
    s_menu_wifi = false;
    if (s_wifi_started && esp_wifi_stop() == ESP_OK)
        s_wifi_started = false;
    if (s_wifi_initialized && !s_wifi_started && esp_wifi_deinit() == ESP_OK)
        s_wifi_initialized = false;
    if (s_wifi_initialized)
    {
        ESP_LOGE(TAG, "Wi-Fi driver did not stop; Wi-Fi is off until restart");
        return;
    }
    if (s_wifi_netif)
    {
        esp_netif_destroy_default_wifi(s_wifi_netif);
        s_wifi_netif = NULL;
    }
    if (s_ap_netif)
    {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
}

#if CONFIG_PCSX_P4_WIFI_MEMORY_LOG
void p4_wifi_log_memory(const char *when)
{
    ESP_LOGI(TAG, "Wi-Fi memory %s: internal free %u min %u largest %u, DMA largest %u", when,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}
#endif

#ifndef CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
#define CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL 16384
#endif
/* While Wi-Fi is open the game is held: malloc() takes PSRAM first, so the
   network stack, ESP-Hosted and the file server leave internal (DMA) RAM to
   the drivers. FreeRTOS objects and allocations that ask for internal or DMA
   memory stay internal. What is made then stays in PSRAM. */
static void wifi_malloc_psram(bool on)
{
    heap_caps_malloc_extmem_enable(on ? 0 : CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
}

static void wifi_radio_stop(void);

static esp_err_t wifi_open(void)
{
    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t result;

    p4_wifi_log_memory("before open");

    /* After the first use only the radio stops and starts again, as a
       station even if it was an access point last time. */
    if (s_menu_wifi)
    {
        if (s_wifi_started)
            return ESP_OK;
        result = esp_wifi_set_mode(WIFI_MODE_STA);
        if (result == ESP_OK)
            result = esp_wifi_start();
        s_wifi_started = result == ESP_OK;
        p4_wifi_log_memory(result == ESP_OK ? "radio on" : "radio failed");
        return result;
    }
    if (s_wifi_initialized)
        return ESP_ERR_INVALID_STATE;

    if (!atomic_load(&s_menu_lock))
    {
        SemaphoreHandle_t lock = xSemaphoreCreateMutex();

        if (!lock)
            return ESP_ERR_NO_MEM;
        atomic_store(&s_menu_lock, lock);
    }
    if (!s_menu_events)
        s_menu_events = xEventGroupCreate();
    if (!s_menu_events)
        return ESP_ERR_NO_MEM;
    result = esp_netif_init();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
        return result;
    /* No NVS: the co-processor keeps the Wi-Fi state; the host stores in RAM. */
    result = esp_event_loop_create_default();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
        return result;

    s_menu_wifi = true;
    s_hosted_requested = true;
    result = s_hosted_started ? ESP_OK : esp_hosted_init();
    if (result == ESP_OK)
    {
        s_hosted_started = true;
        result = esp_hosted_connect_to_slave();
    }
    if (result == ESP_OK)
    {
        s_wifi_netif = esp_netif_create_default_wifi_sta();
        if (!s_wifi_netif)
            result = ESP_ERR_NO_MEM;
    }
    if (result == ESP_OK)
        result = esp_wifi_init(&init_config);
    if (result == ESP_OK)
    {
        s_wifi_initialized = true;
        result = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (result == ESP_OK)
        result = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (result == ESP_OK)
        result = esp_event_handler_register(WIFI_EVENT,
                WIFI_EVENT_STA_DISCONNECTED, wifi_event, NULL);
    if (result == ESP_OK)
        result = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                wifi_event, NULL);
    if (result == ESP_OK)
        result = esp_wifi_start();
    if (result == ESP_OK)
        s_wifi_started = true;

    if (result != ESP_OK)
    {
        ESP_LOGW(TAG, "Wi-Fi start failed: %s", esp_err_to_name(result));
        p4_wifi_teardown();
    }
    p4_wifi_log_memory(result == ESP_OK ? "opened" : "open failed");
    return result;
}

size_t p4_wifi_scan(struct p4_wifi_ap *aps, size_t max)
{
    wifi_ap_record_t *records;
    uint16_t count = (uint16_t)max;
    size_t found = 0;

    if (!s_wifi_started || !max ||
            esp_wifi_scan_start(NULL, true) != ESP_OK)
        return 0;
    records = calloc(count, sizeof(*records));
    if (!records)
    {
        esp_wifi_clear_ap_list();
        return 0;
    }
    if (esp_wifi_scan_get_ap_records(&count, records) == ESP_OK)
        for (uint16_t i = 0; i < count; i++)
        {
            const char *ssid = (const char *)records[i].ssid;
            bool seen = !ssid[0];

            /* One entry per name: the strongest comes first. */
            for (size_t j = 0; j < found && !seen; j++)
                seen = !strcmp(aps[j].ssid, ssid);
            if (seen)
                continue;
            snprintf(aps[found].ssid, sizeof(aps[found].ssid), "%s", ssid);
            aps[found].rssi = records[i].rssi;
            aps[found].secure = records[i].authmode != WIFI_AUTH_OPEN;
            found++;
        }
    free(records);
    return found;
}

/* The WPA2 key of a passphrase: PBKDF2-HMAC-SHA1 over 4096 rounds with
   the SSID as salt, as 64 hex digits. */
static bool p4_wifi_psk(const char *ssid, const char *password,
        char *hex, size_t size)
{
    psa_key_derivation_operation_t operation =
            PSA_KEY_DERIVATION_OPERATION_INIT;
    uint8_t key[32];
    bool ok = size > 2 * sizeof(key) &&
            psa_crypto_init() == PSA_SUCCESS &&
            psa_key_derivation_setup(&operation,
                    PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_1)) == PSA_SUCCESS &&
            psa_key_derivation_input_integer(&operation,
                    PSA_KEY_DERIVATION_INPUT_COST, 4096) == PSA_SUCCESS &&
            psa_key_derivation_input_bytes(&operation,
                    PSA_KEY_DERIVATION_INPUT_SALT, (const uint8_t *)ssid,
                    strlen(ssid)) == PSA_SUCCESS &&
            psa_key_derivation_input_bytes(&operation,
                    PSA_KEY_DERIVATION_INPUT_PASSWORD, (const uint8_t *)password,
                    strlen(password)) == PSA_SUCCESS &&
            psa_key_derivation_output_bytes(&operation, key, sizeof(key)) ==
                    PSA_SUCCESS;

    psa_key_derivation_abort(&operation);
    if (ok)
        for (size_t i = 0; i < sizeof(key); i++)
            snprintf(hex + 2 * i, 3, "%02x", key[i]);
    memset(key, 0, sizeof(key));
    return ok;
}

esp_err_t p4_wifi_connect(const char *ssid, const char *password,
        char *address, size_t size, char *psk, size_t psk_size)
{
    size_t password_length = strlen(password);
    SemaphoreHandle_t lock = atomic_load(&s_menu_lock);
    wifi_config_t wifi_config = {0};
    esp_ip4_addr_t ip;
    EventBits_t bits;
    TickType_t started;
    const TickType_t timeout = pdMS_TO_TICKS(JOIN_TIMEOUT_MS);
    esp_err_t result;
    uint8_t reason;
    bool cancelled;

    if (!s_wifi_started || !lock)
        return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock, portMAX_DELAY);
    s_menu_join = JOIN_PREPARING;
    s_menu_reason = 0;
    xEventGroupClearBits(s_menu_events, JOIN_CONNECTED_BIT |
            JOIN_FAILED_BIT | JOIN_RETRY_BIT);
    xSemaphoreGive(lock);
    esp_wifi_disconnect();

    /* The SDK name field needs no terminating zero: 32 characters fit. */
    memcpy(wifi_config.sta.ssid, ssid,
            strnlen(ssid, sizeof(wifi_config.sta.ssid)));
    memcpy(wifi_config.sta.password, password,
            strnlen(password, sizeof(wifi_config.sta.password)));
#if CONFIG_PCSX_P4_WIFI_PREFER_5GHZ
    wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wifi_config.sta.threshold.rssi_5g_adjustment =
            CONFIG_PCSX_P4_WIFI_5GHZ_RSSI_BONUS;
#endif
    result = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    xSemaphoreTake(lock, portMAX_DELAY);
    if (s_menu_join == JOIN_CANCELLED)
        result = ESP_ERR_INVALID_STATE;
    else if (result == ESP_OK)
        s_menu_join = JOIN_JOINING;
    xSemaphoreGive(lock);
    started = xTaskGetTickCount();
    /* This task owns every join RPC; callbacks only wake it. */
    for (unsigned tries = 0; result == ESP_OK; tries++)
    {
        TickType_t elapsed = xTaskGetTickCount() - started;

        xSemaphoreTake(lock, portMAX_DELAY);
        cancelled = s_menu_join == JOIN_CANCELLED;
        xSemaphoreGive(lock);
        if (cancelled)
        {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        if (elapsed >= timeout)
        {
            result = ESP_ERR_TIMEOUT;
            break;
        }
        result = esp_wifi_connect();
        if (result != ESP_OK)
            break;
        elapsed = xTaskGetTickCount() - started;
        if (elapsed >= timeout)
        {
            result = ESP_ERR_TIMEOUT;
            break;
        }
        bits = xEventGroupWaitBits(s_menu_events,
                JOIN_CONNECTED_BIT | JOIN_FAILED_BIT |
                JOIN_RETRY_BIT, pdTRUE, pdFALSE, timeout - elapsed);
        if (bits & JOIN_FAILED_BIT)
            result = ESP_ERR_INVALID_STATE;
        else if (bits & JOIN_CONNECTED_BIT)
            break;
        else if (bits & JOIN_RETRY_BIT)
        {
            if (tries + 1 == JOIN_TRIES)
                result = ESP_FAIL;
        }
        else
            result = ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    cancelled = s_menu_join == JOIN_CANCELLED;
    s_menu_join = JOIN_IDLE;
    reason = s_menu_reason;
    ip = s_menu_address;
    xSemaphoreGive(lock);
    /* The last refusal tells a missing network from a wrong password. */
    if (result != ESP_OK && reason == WIFI_REASON_NO_AP_FOUND)
        result = ESP_ERR_NOT_FOUND;
    else if (result != ESP_OK && (reason == WIFI_REASON_AUTH_FAIL ||
            reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
            reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
            reason == WIFI_REASON_AUTH_EXPIRE))
        result = ESP_ERR_INVALID_ARG;
    psk[0] = '\0';
    if (cancelled)
        result = ESP_ERR_INVALID_STATE;
    if (result != ESP_OK)
    {
        esp_wifi_disconnect();
        return result;
    }
    snprintf(address, size, IPSTR, IP2STR(&ip));

    /* A WPA2 passphrase can be kept as its key instead. WPA3 needs the
       passphrase itself, and 64 hex digits already are a key. */
    wifi_ap_record_t ap;

    if (password_length >= 8 && password_length <= 63 &&
            esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
            (ap.authmode == WIFI_AUTH_WPA2_PSK ||
                    ap.authmode == WIFI_AUTH_WPA_WPA2_PSK) &&
            !p4_wifi_psk(ssid, password, psk, psk_size))
        psk[0] = '\0';
    return ESP_OK;
}

void p4_wifi_cancel(void)
{
    SemaphoreHandle_t lock = atomic_load(&s_menu_lock);

    if (!lock)
        return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (s_menu_join != JOIN_IDLE)
    {
        /* The worker finishes any RPC in flight, then disconnects. */
        s_menu_join = JOIN_CANCELLED;
        xEventGroupSetBits(s_menu_events, JOIN_FAILED_BIT);
    }
    xSemaphoreGive(lock);
}

esp_err_t p4_wifi_start_ap(const char *ssid, const char *password,
        char *address, size_t size)
{
    wifi_config_t config = {0};
    esp_netif_ip_info_t ip;
    esp_err_t result;

    if (!s_menu_wifi)
        return ESP_ERR_INVALID_STATE;
    if (!s_ap_netif)
        s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif)
        return ESP_ERR_NO_MEM;

    memcpy(config.ap.ssid, ssid, strnlen(ssid, sizeof(config.ap.ssid)));
    config.ap.ssid_len = (uint8_t)strnlen(ssid, sizeof(config.ap.ssid));
    memcpy(config.ap.password, password,
            strnlen(password, sizeof(config.ap.password)));
    config.ap.channel = 6;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    config.ap.max_connection = 4;

    /* The mode changes only while the radio is off; a radio that does not
       stop stays as it is. The session and its allocation choice go on. */
    wifi_radio_stop();
    if (s_wifi_started)
        return ESP_FAIL;
    result = esp_wifi_set_mode(WIFI_MODE_AP);
    if (result == ESP_OK)
        result = esp_wifi_set_config(WIFI_IF_AP, &config);
    if (result == ESP_OK)
        result = esp_wifi_start();
    s_wifi_started = result == ESP_OK;
    if (result == ESP_OK)
        result = esp_netif_get_ip_info(s_ap_netif, &ip);
    if (result == ESP_OK)
        snprintf(address, size, IPSTR, IP2STR(&ip.ip));
    return result;
}

esp_err_t p4_wifi_open(void)
{
    wifi_malloc_psram(true);
    esp_err_t result = wifi_open();
    if (result != ESP_OK)
        wifi_malloc_psram(false);
    return result;
}

/* Stops the radio. The co-processor link and the driver stay: making
   them again takes a large block of internal memory each time, and the
   heap soon has none left. */
static void wifi_radio_stop(void)
{
    if (!s_wifi_started)
        return;
    p4_wifi_cancel();
    esp_wifi_disconnect();
    if (esp_wifi_stop() != ESP_OK)
    {
        /* Still running: the next open uses it as it is. */
        p4_wifi_log_memory("close failed");
        return;
    }
    s_wifi_started = false;
    p4_wifi_log_memory("closed");
}

/* Ends the session: the radio stops and malloc() takes internal RAM first again. */
void p4_wifi_close(void)
{
    wifi_radio_stop();
    wifi_malloc_psram(false);
}

#endif
