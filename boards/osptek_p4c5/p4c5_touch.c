/* ST7123 polling on the shared panel/codec bus.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdkconfig.h"
#include "p4c5_touch.h"
#include "p4_i2c.h"
#include <stdatomic.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TOUCH_ADDRESS 0x55
/* TP_INT (carrier V1.3) */
#define TOUCH_INT_PIN GPIO_NUM_21
/* Without a touch, a read at least this often if the INT line stays quiet */
#define TOUCH_IDLE_MS 100

static const char *TAG = "p4c5_touch";
static i2c_master_dev_handle_t s_device;
static bool s_bus_ready;
static atomic_bool s_running, s_ready;
static atomic_uint s_snapshot, s_pressed;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct p4_virtual_pad s_pad;
static void (*s_changed)(void);
static unsigned s_width, s_height, s_contacts;
/* In PSRAM: internal RAM stays as it was. The handler runs from flash
   (not installed with ESP_INTR_FLAG_IRAM). */
static EXT_RAM_BSS_ATTR TaskHandle_t s_task;
static EXT_RAM_BSS_ATTR bool s_int_ready;
static EXT_RAM_BSS_ATTR atomic_uint s_ints;

/* Statistics every 10 s (CONFIG_PCSX_P4C5_TOUCH_LOG) */
#if CONFIG_PCSX_P4C5_TOUCH_LOG
#define TOUCH_LOG 1
#else
#define TOUCH_LOG 0
#endif

static void touch_int(void *arg)
{
    BaseType_t woken = pdFALSE;

    atomic_fetch_add_explicit(&s_ints, 1, memory_order_relaxed);
    if (s_task)
        vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

/* INT on any edge: a read follows each change; false when the pin is not
   set up (then the task polls). */
static bool touch_int_init(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ull << TOUCH_INT_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    esp_err_t result = gpio_config(&config);
    if (result == ESP_OK)
    {
        result = gpio_install_isr_service(0);
        if (result == ESP_ERR_INVALID_STATE)
            result = ESP_OK;
    }
    if (result == ESP_OK)
        result = gpio_isr_handler_add(TOUCH_INT_PIN, touch_int, NULL);
    if (result != ESP_OK)
        ESP_LOGW(TAG, "INT pin %d not used: %s; polling", TOUCH_INT_PIN, esp_err_to_name(result));
    return result == ESP_OK;
}

static esp_err_t touch_read(unsigned reg, void *data, size_t bytes)
{
    const uint8_t address[2] = {reg >> 8, reg};
    return i2c_master_transmit_receive(s_device, address, 2, data, bytes, 5);
}

static bool touch_publish(void)
{
    unsigned value = (s_pad.enabled ? P4_VIRTUAL_PAD_VISIBLE : 0) | s_pad.buttons;
    unsigned old = atomic_exchange_explicit(&s_snapshot, value, memory_order_relaxed);
    atomic_fetch_or_explicit(&s_pressed, value & ~old & 0x1ffff, memory_order_relaxed);
    return old != value;
}

static void touch_task(void *arg)
{
    unsigned errors = 0, failures = 0, samples = 0, read_max = 0, max_contacts = 0;
    unsigned seen_buttons = 0;
    int64_t log_us = esp_timer_get_time();
    TickType_t wake = xTaskGetTickCount();
    (void)arg;

    s_task = xTaskGetCurrentTaskHandle();
    s_int_ready = touch_int_init();
    ESP_LOGI(TAG, "Poll core=%d priority=6: %s", xPortGetCoreID(), s_int_ready
            ? "on INT, every 8 ms while touched" : "every 8 ms (24 ms while hidden)");
    while (atomic_load(&s_running))
    {
        uint8_t report[4 + P4_TOUCH_CONTACTS * 7];
        struct p4_touch_contact contacts[P4_TOUCH_CONTACTS];
        int64_t start = esp_timer_get_time();
        /* The contacts only while the report says the panel is touched */
        esp_err_t result = touch_read(0x10, report, 4);
        if (result == ESP_OK && !(report[0] & 0x80) && (report[0] & 8))
            result = touch_read(0x14, report + 4, s_contacts * 7);
        bool valid = result == ESP_OK && p4_st7123_decode(report,
                4 + s_contacts * 7, s_contacts, s_width, s_height,
#if CONFIG_PCSX_LCD_ROTATE_180
                true,
#else
                false,
#endif
                contacts);
        unsigned elapsed = esp_timer_get_time() - start;
        unsigned down = 0;
        if (elapsed > read_max)
            read_max = elapsed;
        samples++;
        if (!valid)
        {
            errors++;
            if (!failures++)
                ESP_LOGW(TAG, "Read failed: %s; releasing contacts",
                        result == ESP_OK ? "invalid report" : esp_err_to_name(result));
        }
        else
        {
            failures = 0;
            unsigned count = 0;
            for (unsigned i = 0; i < P4_TOUCH_CONTACTS; i++)
                count += contacts[i].down;
            if (count > max_contacts)
                max_contacts = count;
            down = count;
        }
        portENTER_CRITICAL(&s_lock);
        if (valid)
            p4_virtual_pad_update(&s_pad, contacts, start / 1000);
        else
            p4_virtual_pad_cancel(&s_pad);
        bool changed = touch_publish();
        portEXIT_CRITICAL(&s_lock);
        if (changed && s_changed)
            s_changed();
        seen_buttons |= p4c5_touch_read() & 0x1ffff;
        if (TOUCH_LOG && start - log_us >= 10000000)
        {
            ESP_LOGI(TAG, "samples=%u errors=%u read_max_us=%u contacts_max=%u "
                    "pad=%d seen=0x%05x ints=%u stack=%u", samples, errors,
                    read_max, max_contacts, p4c5_touch_enabled(),
                    seen_buttons, atomic_exchange(&s_ints, 0),
                    (unsigned)uxTaskGetStackHighWaterMark(NULL));
            samples = errors = read_max = max_contacts = 0;
            seen_buttons = 0;
            log_us = start;
        }
        /* While touched, every 8 ms (a release may not change INT). Else the
           next INT edge, or a read after TOUCH_IDLE_MS. Without INT, a hidden
           pad needs only the double tap that shows it. */
        if (s_int_ready && !failures && !down)
        {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TOUCH_IDLE_MS));
            wake = xTaskGetTickCount();
            continue;
        }
        TickType_t period = pdMS_TO_TICKS(failures ? 50 : down || s_pad.enabled ? 8 : 24);
        xTaskDelayUntil(&wake, period ? period : 1);
    }
    if (s_int_ready)
        gpio_isr_handler_remove(TOUCH_INT_PIN);
    s_int_ready = false;
    s_task = NULL;
    atomic_store(&s_ready, false);
    vTaskDelete(NULL);
}

esp_err_t p4c5_touch_init(void (*changed)(void))
{
    i2c_master_bus_handle_t bus;
    if (s_device)
        return ESP_ERR_INVALID_STATE;
    esp_err_t result = p4_i2c_acquire(&bus);
    if (result != ESP_OK)
        return result;
    s_bus_ready = true;
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TOUCH_ADDRESS,
        .scl_speed_hz = 400000,
    };
    result = i2c_master_bus_add_device(bus, &config, &s_device);
    if (result != ESP_OK)
        goto fail;
    uint8_t info[5], version;
    result = touch_read(0x05, info, sizeof(info));
    if (result != ESP_OK)
        goto fail;
    s_width = ((info[0] & 63) << 8) | info[1];
    s_height = ((info[2] & 63) << 8) | info[3];
    s_contacts = info[4];
    if (!s_width || !s_height || !s_contacts || s_contacts > P4_TOUCH_CONTACTS)
    {
        result = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }
    result = touch_read(0, &version, 1);
    if (result != ESP_OK)
        goto fail;
    ESP_LOGI(TAG, "ST7123 address=0x%02x firmware=%u size=%ux%u contacts=%u",
            config.device_address, version, s_width, s_height, s_contacts);
    p4_virtual_pad_enable(&s_pad, false);
    s_changed = changed;
    atomic_store(&s_running, true);
    atomic_store(&s_ready, true);
    /* CPU0 beside the emulator when CPU1 runs the GPU thread */
    if (xTaskCreatePinnedToCore(touch_task, "p4c5_touch", 3072, NULL, 6, NULL,
#if CONFIG_FREERTOS_UNICORE
            tskNO_AFFINITY
#elif CONFIG_PCSX_GPU_THREAD
            0
#else
            1
#endif
            ) != pdPASS)
    {
        atomic_store(&s_running, false);
        atomic_store(&s_ready, false);
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    return ESP_OK;
fail:
    ESP_LOGW(TAG, "Initialization failed: %s", esp_err_to_name(result));
    p4c5_touch_shutdown();
    return result;
}

bool p4c5_touch_available(void) { return atomic_load(&s_ready); }
uint32_t p4c5_touch_read(void) { return atomic_load_explicit(&s_snapshot, memory_order_relaxed); }
bool p4c5_touch_enabled(void) { return (p4c5_touch_read() & P4_VIRTUAL_PAD_VISIBLE) != 0; }

uint32_t p4c5_touch_pressed(void)
{
    return atomic_exchange_explicit(&s_pressed, 0, memory_order_relaxed);
}

void p4c5_touch_set_enabled(bool enabled)
{
    portENTER_CRITICAL(&s_lock);
    p4_virtual_pad_enable(&s_pad, enabled && p4c5_touch_available());
    atomic_store_explicit(&s_pressed, 0, memory_order_relaxed);
    bool changed = touch_publish();
    portEXIT_CRITICAL(&s_lock);
    if (changed && s_changed)
        s_changed();
}

void p4c5_touch_cancel(void)
{
    portENTER_CRITICAL(&s_lock);
    p4_virtual_pad_cancel(&s_pad);
    atomic_store_explicit(&s_pressed, 0, memory_order_relaxed);
    bool changed = touch_publish();
    portEXIT_CRITICAL(&s_lock);
    if (changed && s_changed)
        s_changed();
}

void p4c5_touch_shutdown(void)
{
    atomic_store(&s_running, false);
    while (atomic_load(&s_ready))
        vTaskDelay(1);
    s_changed = NULL;
    p4c5_touch_set_enabled(false);
    if (s_device)
        i2c_master_bus_rm_device(s_device);
    s_device = NULL;
    if (s_bus_ready)
        p4_i2c_release();
    s_bus_ready = false;
}
