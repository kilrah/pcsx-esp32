/* The ESP-IDF, ESP-Hosted, PSA and FreeRTOS calls of components/p4_wifi/p4_wifi.c,
   faked for wifi_test.c; test_wifi.py puts it in place of each header. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_TIMEOUT 0x107
static inline const char *esp_err_to_name(esp_err_t e)
{
    (void)e;
    return "";
}

#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))

#define MALLOC_CAP_INTERNAL 4
#define MALLOC_CAP_DMA 8
#define MALLOC_CAP_SPIRAM 16
#define MALLOC_CAP_8BIT 32
void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps);
void heap_caps_free(void *ptr);
void heap_caps_malloc_extmem_enable(size_t limit);
static inline size_t esp_cache_get_line_size_by_addr(const void *addr)
{
    (void)addr;
    return 128;
}
size_t heap_caps_get_free_size(unsigned caps);
size_t heap_caps_get_minimum_free_size(unsigned caps);
size_t heap_caps_get_largest_free_block(unsigned caps);

/* FreeRTOS */
typedef uint32_t TickType_t;
typedef uint32_t EventBits_t;
typedef int BaseType_t;
typedef struct fake_group *EventGroupHandle_t;
typedef struct fake_lock *SemaphoreHandle_t;
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (ms)
#define BIT0 1u
#define BIT1 2u
#define BIT2 4u
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits, BaseType_t clear,
        BaseType_t all, TickType_t ticks);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t lock, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t lock);
TickType_t xTaskGetTickCount(void);

/* Events and network interfaces */
typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *arg, esp_event_base_t base, int32_t id, void *data);
extern esp_event_base_t WIFI_EVENT, IP_EVENT;
#define WIFI_EVENT_STA_DISCONNECTED 5
#define IP_EVENT_STA_GOT_IP 0
esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
        esp_event_handler_t handler, void *arg);
esp_err_t esp_event_handler_unregister(esp_event_base_t base, int32_t id,
        esp_event_handler_t handler);

typedef struct
{
    uint32_t addr;
} esp_ip4_addr_t;
typedef struct
{
    esp_ip4_addr_t ip, netmask, gw;
} esp_netif_ip_info_t;
typedef struct
{
    int if_index;
    esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;
typedef struct fake_netif esp_netif_t;
#define IPSTR "%u.%u.%u.%u"
#define IP2STR(a) (unsigned)((a)->addr & 255), (unsigned)((a)->addr >> 8 & 255), \
        (unsigned)((a)->addr >> 16 & 255), (unsigned)((a)->addr >> 24)
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_sta(void);
esp_netif_t *esp_netif_create_default_wifi_ap(void);
void esp_netif_destroy_default_wifi(void *netif);
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *info);

/* Wi-Fi */
typedef struct
{
    int unused;
} wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() {0}
typedef enum
{
    WIFI_MODE_STA = 1,
    WIFI_MODE_AP = 2
} wifi_mode_t;
typedef enum
{
    WIFI_IF_STA,
    WIFI_IF_AP
} wifi_interface_t;
typedef enum
{
    WIFI_STORAGE_FLASH,
    WIFI_STORAGE_RAM
} wifi_storage_t;
typedef enum
{
    WIFI_AUTH_OPEN,
    WIFI_AUTH_WPA2_PSK = 3,
    WIFI_AUTH_WPA_WPA2_PSK = 4
} wifi_auth_mode_t;
#define WIFI_ALL_CHANNEL_SCAN 1
#define WIFI_CONNECT_AP_BY_SIGNAL 0
#define WIFI_REASON_ASSOC_LEAVE 8
#define WIFI_REASON_AUTH_EXPIRE 2
#define WIFI_REASON_AUTH_FAIL 202
#define WIFI_REASON_NO_AP_FOUND 201
#define WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT 15
#define WIFI_REASON_HANDSHAKE_TIMEOUT 204
typedef struct
{
    uint8_t reason;
} wifi_event_sta_disconnected_t;
typedef union
{
    struct
    {
        uint8_t ssid[32], password[64];
        int scan_method, sort_method;
        struct
        {
            int rssi_5g_adjustment;
        } threshold;
    } sta;
    struct
    {
        uint8_t ssid[32], password[64], ssid_len, channel, max_connection;
        wifi_auth_mode_t authmode;
    } ap;
} wifi_config_t;
typedef struct
{
    uint8_t ssid[33];
    int8_t rssi;
    wifi_auth_mode_t authmode;
} wifi_ap_record_t;
esp_err_t esp_wifi_init(const wifi_init_config_t *config);
esp_err_t esp_wifi_deinit(void);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_set_storage(wifi_storage_t storage);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);
esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *config);
esp_err_t esp_wifi_scan_start(const void *config, bool block);
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *count, wifi_ap_record_t *records);
esp_err_t esp_wifi_clear_ap_list(void);
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *info);

/* ESP-Hosted */
typedef struct
{
    void *(*_h_malloc_align)(size_t size, size_t align);
    int (*_h_sdio_read_block)(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock);
    int (*_h_sdio_write_block)(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock);
} hosted_osi_funcs_t;
extern hosted_osi_funcs_t g_hosted_osi_funcs;
int esp_hosted_init(void);
int esp_hosted_connect_to_slave(void);

/* PSA key derivation */
typedef int psa_status_t;
typedef struct
{
    int unused;
} psa_key_derivation_operation_t;
#define PSA_SUCCESS 0
#define PSA_KEY_DERIVATION_OPERATION_INIT {0}
#define PSA_ALG_SHA_1 1
#define PSA_ALG_PBKDF2_HMAC(hash) (0x100 | (hash))
#define PSA_KEY_DERIVATION_INPUT_COST 1
#define PSA_KEY_DERIVATION_INPUT_SALT 2
#define PSA_KEY_DERIVATION_INPUT_PASSWORD 3
psa_status_t psa_crypto_init(void);
psa_status_t psa_key_derivation_setup(psa_key_derivation_operation_t *operation, int alg);
psa_status_t psa_key_derivation_input_integer(psa_key_derivation_operation_t *operation,
        int step, uint64_t value);
psa_status_t psa_key_derivation_input_bytes(psa_key_derivation_operation_t *operation,
        int step, const uint8_t *data, size_t length);
psa_status_t psa_key_derivation_output_bytes(psa_key_derivation_operation_t *operation,
        uint8_t *output, size_t length);
psa_status_t psa_key_derivation_abort(psa_key_derivation_operation_t *operation);
