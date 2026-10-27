/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_wifi/p4_wifi.c on fakes (wifi_fake.h): ESP-Hosted starts once.
   The boot constructor's call does nothing; a failed start (no link, or a
   driver step) releases the driver and interfaces but keeps ESP-Hosted, and
   the next open reuses it, so its tasks (PSRAM stacks and TCBs that its
   deinit cannot free) are made once. There is no ESP-Hosted deinit call: the
   fake has none, so a call would not link.
   Link as ESP-Hosted 2.12.13: esp_hosted_connect_to_slave() only logs a link
   failure and returns ESP_OK (esp_hosted_api.c:177-191); esp_wifi_init()
   tries the link again and fails while it is down (:226-230). Each try with
   the link down resets the co-processor at least once: on entry
   (transport_drv.c:213, sdio_drv.c:1726-1737) and, during a wait, every 50
   retries (transport_drv.c:222-224). The fake counts tries that reset, not
   resets. Only the first try waits, since the retry count is cleared only by
   a success (transport_drv.c:181-240). A link that comes up later needs no
   reset. */

#include <assert.h>
#include <string.h>

#include "../../components/p4_wifi/p4_wifi.c"

esp_event_base_t WIFI_EVENT = "WIFI_EVENT", IP_EVENT = "IP_EVENT";

/* ESP-Hosted: the link-time wrap sends esp_hosted_init to __wrap_esp_hosted_init. */
static unsigned hosted_starts, connects, link_tries, reset_tries, link_waits;
static bool link_fails, retries_used;

/* transport_drv_reconfigure() with a card that answers: a reset while the
   link is down, and a wait until the retry count is used up. */
static int link_try(void)
{
    link_tries++;
    if (!link_fails)
    {
        retries_used = false;
        return ESP_OK;
    }
    reset_tries++;
    if (!retries_used)
        link_waits++;
    retries_used = true;
    return ESP_FAIL;
}

/* As ESP-Hosted: the tasks are made once; later calls return at once until a
   deinit, which p4_wifi.c must never call (the fake has none). */
int __real_esp_hosted_init(void)
{
    static bool done;

    if (!done)
        hosted_starts++;
    done = true;
    return ESP_OK;
}

int esp_hosted_init(void)
{
    return __wrap_esp_hosted_init();
}

/* The SDIO port of ESP-Hosted: block transfers need line-aligned address
   and length (128 bytes, as PSRAM with the 512 KB L2 cache). */
#define FAKE_LINE 128
static uint8_t fake_card[4096];
static unsigned fake_blocks;

void *hosted_malloc_align(size_t size, size_t align)
{
    (void)size;
    (void)align;
    assert(0);
    return NULL;
}

int hosted_sdio_write_block(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock)
{
    (void)ctx;
    (void)lock;
    if (size > 1 && ((uintptr_t)data | size) % FAKE_LINE)
        return ESP_ERR_INVALID_ARG;
    memcpy(fake_card + reg, data, size);
    fake_blocks++;
    return ESP_OK;
}

int hosted_sdio_read_block(void *ctx, uint32_t reg, uint8_t *data, uint16_t size, bool lock)
{
    (void)ctx;
    (void)lock;
    if (size > 1 && ((uintptr_t)data | size) % FAKE_LINE)
        return ESP_ERR_INVALID_ARG;
    memcpy(data, fake_card + reg, size);
    fake_blocks++;
    return ESP_OK;
}

hosted_osi_funcs_t g_hosted_osi_funcs = {
    ._h_malloc_align = hosted_malloc_align,
    ._h_sdio_read_block = hosted_sdio_read_block,
    ._h_sdio_write_block = hosted_sdio_write_block,
};

/* aligned_fail: the allocation that fails (1 = the next), 0 = none */
static unsigned aligned_fail, aligned_live;

void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    void *p = NULL;

    (void)caps;
    assert(alignment >= sizeof(void *) && !(alignment & (alignment - 1)));
    if (aligned_fail && !--aligned_fail)
        return NULL;
    if (posix_memalign(&p, alignment, size))
        return NULL;
    aligned_live++;
    return p;
}

/* The malloc() limit for internal RAM: 0 while Wi-Fi is open */
static size_t extmem_limit = 16384;
static unsigned extmem_sets;
void heap_caps_malloc_extmem_enable(size_t limit)
{
    extmem_limit = limit;
    extmem_sets++;
}

void heap_caps_free(void *ptr)
{
    if (ptr)
        aligned_live--;
    free(ptr);
}

/* Before any change: a table not as expected, or no memory for a bounce
   buffer, fails the start and changes nothing; a later start may try again. */
static void check_hosted_fail(void)
{
    int (*write)(void *, uint32_t, uint8_t *, uint16_t, bool) = g_hosted_osi_funcs._h_sdio_write_block;

    s_hosted_requested = true;
    g_hosted_osi_funcs._h_sdio_write_block = hosted_sdio_read_block;
    assert(esp_hosted_init() == ESP_ERR_INVALID_STATE && !hosted_starts && !s_hosted_write);
    g_hosted_osi_funcs._h_sdio_write_block = write;
    for (unsigned fail = 1; fail <= 2; fail++)
    {
        aligned_fail = fail;
        aligned_live = 0;
        assert(esp_hosted_init() == ESP_ERR_NO_MEM && !hosted_starts && !aligned_live);
        assert(!s_hosted_write && !s_hosted_tx && !s_hosted_rx && !aligned_fail);
        assert(g_hosted_osi_funcs._h_malloc_align == hosted_malloc_align);
        assert(g_hosted_osi_funcs._h_sdio_read_block == hosted_sdio_read_block);
        assert(g_hosted_osi_funcs._h_sdio_write_block == hosted_sdio_write_block);
    }
    s_hosted_requested = false;
}

/* After the start: allocations follow the line; block transfers of buffers
   off the line go through a copy, both ways. */
static void check_hosted_line(void)
{
    static uint8_t buf[2 * 1536 + 64] __attribute__((aligned(FAKE_LINE)));
    uint8_t *off = buf + 64;
    void *p = g_hosted_osi_funcs._h_malloc_align(100, 64);

    assert(p && !((uintptr_t)p % FAKE_LINE));
    heap_caps_free(p);
    for (unsigned i = 0; i < 1536; i++)
        off[i] = (uint8_t)(i * 7);
    fake_blocks = 0;
    assert(g_hosted_osi_funcs._h_sdio_write_block(NULL, 0, off, 1536, true) == ESP_OK);
    assert(fake_blocks == 1 && !memcmp(fake_card, off, 1536));
    memset(off, 0, 1536);
    assert(g_hosted_osi_funcs._h_sdio_read_block(NULL, 0, off, 1536, true) == ESP_OK);
    assert(fake_blocks == 2 && !memcmp(fake_card, off, 1536));
    /* Aligned buffers go straight through. */
    assert(g_hosted_osi_funcs._h_sdio_write_block(NULL, 0, buf, 512, true) == ESP_OK);
}

int esp_hosted_connect_to_slave(void)
{
    connects++;
    link_try();
    return ESP_OK;
}

/* Wi-Fi driver and interfaces */
static unsigned wifi_inits, wifi_deinits, wifi_starts, wifi_stops, netifs, netifs_destroyed;
static unsigned modes;
static wifi_mode_t last_mode;
static bool init_fails, mode_fails, storage_fails, start_fails, stop_fails, deinit_fails;
static int register_fails_at;

/* esp_wifi_remote_init(): the link again, then the RPC. */
esp_err_t esp_wifi_init(const wifi_init_config_t *config)
{
    wifi_inits++;
    if (link_try() != ESP_OK)
        return ESP_FAIL;
    return init_fails ? ESP_ERR_NO_MEM : ESP_OK;
}

esp_err_t esp_wifi_deinit(void)
{
    wifi_deinits++;
    return deinit_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_wifi_set_mode(wifi_mode_t mode)
{
    modes++;
    last_mode = mode;
    return mode_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_wifi_set_storage(wifi_storage_t storage)
{
    assert(storage == WIFI_STORAGE_RAM);
    return storage_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_wifi_start(void)
{
    wifi_starts++;
    return start_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_wifi_stop(void)
{
    wifi_stops++;
    return stop_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_wifi_connect(void)
{
    return ESP_OK;
}

esp_err_t esp_wifi_disconnect(void)
{
    return ESP_OK;
}

esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *config)
{
    return ESP_OK;
}

esp_err_t esp_wifi_scan_start(const void *config, bool block)
{
    return ESP_OK;
}

esp_err_t esp_wifi_scan_get_ap_records(uint16_t *count, wifi_ap_record_t *records)
{
    *count = 0;
    return ESP_OK;
}

esp_err_t esp_wifi_clear_ap_list(void)
{
    return ESP_OK;
}

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *info)
{
    return ESP_FAIL;
}

static struct fake_netif
{
    int unused;
} netif_storage[12];

esp_netif_t *esp_netif_create_default_wifi_sta(void)
{
    assert(netifs < 12);
    return &netif_storage[netifs++];
}

esp_netif_t *esp_netif_create_default_wifi_ap(void)
{
    return esp_netif_create_default_wifi_sta();
}

void esp_netif_destroy_default_wifi(void *netif)
{
    netifs_destroyed++;
}

esp_err_t esp_netif_init(void)
{
    return ESP_OK;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *info)
{
    memset(info, 0, sizeof(*info));
    return ESP_OK;
}

esp_err_t esp_event_loop_create_default(void)
{
    return ESP_OK;
}

static int handlers, registers;
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
        esp_event_handler_t handler, void *arg)
{
    if (++registers == register_fails_at)
        return ESP_ERR_NO_MEM;
    handlers++;
    return ESP_OK;
}

esp_err_t esp_event_handler_unregister(esp_event_base_t base, int32_t id,
        esp_event_handler_t handler)
{
    /* As IDF: a handler that is not registered changes nothing. */
    if (handlers > 0)
        handlers--;
    return ESP_OK;
}

/* FreeRTOS */
static struct fake_group
{
    EventBits_t bits;
} group;
static struct fake_lock
{
    int unused;
} lock;

EventGroupHandle_t xEventGroupCreate(void)
{
    return &group;
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits)
{
    return g->bits |= bits;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits)
{
    EventBits_t before = g->bits;

    g->bits &= ~bits;
    return before;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits, BaseType_t clear,
        BaseType_t all, TickType_t ticks)
{
    return g->bits & bits;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return &lock;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t l, TickType_t ticks)
{
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t l)
{
    return pdTRUE;
}

TickType_t xTaskGetTickCount(void)
{
    return 0;
}

size_t heap_caps_get_free_size(unsigned caps)
{
    return 0;
}

size_t heap_caps_get_minimum_free_size(unsigned caps)
{
    return 0;
}

size_t heap_caps_get_largest_free_block(unsigned caps)
{
    return 0;
}

psa_status_t psa_crypto_init(void)
{
    return PSA_SUCCESS;
}

psa_status_t psa_key_derivation_setup(psa_key_derivation_operation_t *operation, int alg)
{
    return PSA_SUCCESS;
}

psa_status_t psa_key_derivation_input_integer(psa_key_derivation_operation_t *operation,
        int step, uint64_t value)
{
    return PSA_SUCCESS;
}

psa_status_t psa_key_derivation_input_bytes(psa_key_derivation_operation_t *operation,
        int step, const uint8_t *data, size_t length)
{
    return PSA_SUCCESS;
}

psa_status_t psa_key_derivation_output_bytes(psa_key_derivation_operation_t *operation,
        uint8_t *output, size_t length)
{
    memset(output, 0, length);
    return PSA_SUCCESS;
}

psa_status_t psa_key_derivation_abort(psa_key_derivation_operation_t *operation)
{
    return PSA_SUCCESS;
}

/* A failed open leaves no driver, interface or handler, and ESP-Hosted. */
static void assert_released(void)
{
    assert(!s_menu_wifi && !s_wifi_initialized && !s_wifi_started && s_hosted_started);
    assert(netifs == netifs_destroyed && !handlers);
}

int main(void)
{
    /* The boot constructor's call starts nothing. */
    assert(esp_hosted_init() == ESP_OK && !hosted_starts);
    check_hosted_fail();

    /* No link: the connect step passes, the driver start fails at the link;
       the interface goes, ESP-Hosted stays. Two link tries that reset, one
       wait. */
    link_fails = true;
    assert(p4_wifi_open() == ESP_FAIL);
    assert(hosted_starts == 1 && connects == 1 && wifi_inits == 1 && !wifi_deinits);
    check_hosted_line();
    assert(link_tries == 2 && reset_tries == 2 && link_waits == 1);
    assert(netifs == 1);
    assert_released();
    /* Again on the same ESP-Hosted: resets but no new wait. */
    assert(p4_wifi_open() == ESP_FAIL && hosted_starts == 1 && connects == 2);
    assert(wifi_inits == 2 && reset_tries == 4 && link_waits == 1 && netifs == 2);
    assert_released();
    /* The link comes up later by itself: the next open needs no reset. */
    link_fails = false;
    init_fails = true;
    /* A failed driver init: nothing to deinit. */
    assert(p4_wifi_open() == ESP_ERR_NO_MEM);
    assert(connects == 3 && wifi_inits == 3 && !wifi_deinits && reset_tries == 4);
    assert(netifs == 3);
    assert_released();
    init_fails = false;

    /* Each step after a good init fails once: driver and interface go, then
       the open is tried again. */
    mode_fails = true;
    assert(p4_wifi_open() == ESP_FAIL && wifi_deinits == 1 && !wifi_stops);
    assert_released();
    mode_fails = false;
    storage_fails = true;
    assert(p4_wifi_open() == ESP_FAIL && wifi_deinits == 2 && !wifi_stops);
    assert_released();
    storage_fails = false;
    register_fails_at = registers + 2;
    assert(p4_wifi_open() == ESP_ERR_NO_MEM && wifi_deinits == 3 && !wifi_stops);
    assert_released();
    register_fails_at = 0;
    start_fails = true;
    assert(p4_wifi_open() == ESP_FAIL && wifi_deinits == 4 && !wifi_stops);
    assert_released();
    start_fails = false;
    assert(hosted_starts == 1 && wifi_inits == 7 && netifs == 7);

    /* A failed open gives malloc() its internal limit back */
    assert(extmem_limit == 16384 && extmem_sets);
    assert(p4_wifi_open() == ESP_OK);
    assert(hosted_starts == 1 && wifi_inits == 8 && wifi_starts == 2 && netifs == 8);
    assert(handlers == 2 && s_menu_wifi && s_wifi_started);
    /* While open, malloc() takes PSRAM first */
    assert(extmem_limit == 0);

    /* Close stops the radio only; the next open starts it again. */
    p4_wifi_close();
    assert(wifi_stops == 1 && !s_wifi_started && s_menu_wifi);
    assert(extmem_limit == 16384);
    assert(p4_wifi_open() == ESP_OK && wifi_starts == 3 && wifi_inits == 8);
    /* A radio that does not stop stays on and is used as it is. */
    stop_fails = true;
    p4_wifi_close();
    assert(wifi_stops == 2 && s_wifi_started && extmem_limit == 16384);
    assert(p4_wifi_open() == ESP_OK && wifi_starts == 3);
    stop_fails = false;
    /* Repeated sessions make nothing new. */
    for (int i = 0; i < 5; i++)
    {
        p4_wifi_close();
        assert(p4_wifi_open() == ESP_OK);
    }
    assert(hosted_starts == 1 && wifi_inits == 8 && netifs == 8 && handlers == 2);
    assert(wifi_starts == 8 && wifi_stops == 7);

    /* An access point: the radio stops, then starts in AP mode. */
    char address[16];
    unsigned mode_changes = modes;
    assert(p4_wifi_start_ap("PCSX", "password", address, sizeof(address)) == ESP_OK);
    assert(modes == mode_changes + 1 && last_mode == WIFI_MODE_AP && s_wifi_started);
    /* The access point keeps the session's PSRAM-first malloc() */
    assert(extmem_limit == 0);
    /* A radio that does not stop is not changed and stays running. */
    stop_fails = true;
    assert(p4_wifi_start_ap("PCSX", "password", address, sizeof(address)) == ESP_FAIL);
    assert(modes == mode_changes + 1 && s_wifi_started && extmem_limit == 0);
    stop_fails = false;

    /* A driver that does not deinit after a failed start keeps its
       interface; later opens fail until a restart. State as at boot. */
    p4_wifi_close();
    assert(extmem_limit == 16384);
    s_menu_wifi = false;
    s_wifi_initialized = false;
    netifs_destroyed = netifs = 0;
    handlers = 0;
    start_fails = deinit_fails = true;
    assert(p4_wifi_open() == ESP_FAIL);
    assert(s_wifi_initialized && !s_menu_wifi && !handlers);
    assert(netifs == 1 && !netifs_destroyed && s_wifi_netif);
    start_fails = deinit_fails = false;
    assert(p4_wifi_open() == ESP_ERR_INVALID_STATE && netifs == 1);
    assert(hosted_starts == 1);
    printf("PASS\n");
    return 0;
}
