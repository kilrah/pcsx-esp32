/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The partition table read and the fault mark of
   components/p4_usb_pad/p4_usb_bt.c, taken from the source by
   test_usb_pad.py. A flash mapping on a PSRAM stack counts as the
   cache_utils.c assert. NVS init and writes run on the PSRAM stack task. */

#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef int BaseType_t;
typedef enum
{
    ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC,
    ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_DEEPSLEEP,
} esp_reset_reason_t;
typedef struct { int unused; } esp_partition_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xffffffffu
#define eSetValueWithOverwrite 0
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_INTERNAL (1 << 11)
#define MALLOC_CAP_8BIT (1 << 2)
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_DATA_NVS 2
#define RTC_NOINIT_ATTR
#define BT_PRIORITY 7
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) (logs++)

enum p4_usb_bt_state
{
    P4_USB_BT_ABSENT, P4_USB_BT_STARTING, P4_USB_BT_READY, P4_USB_BT_ERROR,
};
struct bt_adapter { uint8_t address; };

static const char *TAG = "test";
static int logs, published_state = -1, published_error, bt_tasks, flash_tasks;
static esp_reset_reason_t reset_reason;
static bool psram_stack = true, table_loaded, have_nvs = true, create_fails;
static int cache_asserts;
static uint32_t notified;
static bool has_notice;
static atomic_bool s_active, s_stop, s_stuck;
static atomic_uint s_pending, s_received;
static TaskHandle_t s_task;
static atomic_bool s_task_done;

static const char *esp_err_to_name(esp_err_t error) { (void)error; return "error"; }
static esp_reset_reason_t esp_reset_reason(void) { return reset_reason; }
static int xPortGetCoreID(void) { return 0; }
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &notified; }
static void xTaskNotifyStateClear(TaskHandle_t task) { (void)task; has_notice = false; }
static void xTaskNotify(TaskHandle_t task, uint32_t value, int action)
{
    (void)action;
    assert(task == &notified);
    notified = value;
    has_notice = true;
}
static void xTaskNotifyWait(uint32_t clear_in, uint32_t clear_out, uint32_t *value,
        uint32_t wait)
{
    (void)clear_in;
    (void)clear_out;
    (void)wait;
    assert(has_notice);
    has_notice = false;
    *value = notified;
}
/* After the start, task memory may run out: a WithCaps self-delete then
   aborts (idf_additions.c:204). vTaskDelete allocates nothing. */
static bool out_of_memory;
static int aborts, deletes;
static void vTaskDeleteWithCaps(TaskHandle_t task)
{
    if (!task && out_of_memory)
        aborts++;
}
static void vTaskDelete(TaskHandle_t task)
{
    assert(!task);
    deletes++;
}

/* esp_mmu_map turns the cache off: an assert on a PSRAM stack. */
static void flash_map(void)
{
    if (psram_stack)
        cache_asserts++;
}

static const esp_partition_t *esp_partition_find_first(int type, int subtype,
        const char *label)
{
    static const esp_partition_t nvs;

    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_NVS);
    assert(!label);
    if (!table_loaded)
    {
        flash_map();
        table_loaded = true;
    }
    return have_nvs ? &nvs : NULL;
}

/* nvs_flash_init and a write: no mapping remains, so the cache stays on. */
static void nvs_use(void)
{
    esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
}

static void bt_task(void *arg)
{
    (void)arg;
}

static BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t task, const char *name,
        uint32_t stack, void *arg, int priority, TaskHandle_t *handle, int core,
        uint32_t caps)
{
    (void)name;
    (void)stack;
    (void)arg;
    (void)priority;
    (void)handle;
    (void)core;
    /* Only the adapter task is created WithCaps. */
    assert(task == bt_task && (caps & MALLOC_CAP_SPIRAM));
    if (create_fails)
        return pdFAIL;
    bt_tasks++;
    return pdPASS;
}

/* FreeRTOS allocates the stack and TCB in internal RAM. */
static BaseType_t xTaskCreatePinnedToCore(TaskFunction_t task, const char *name,
        uint32_t stack, void *arg, int priority, TaskHandle_t *handle, int core)
{
    (void)name;
    (void)stack;
    (void)priority;
    (void)handle;
    (void)core;
    if (create_fails)
        return pdFAIL;
    flash_tasks++;
    psram_stack = false;
    task(arg);
    psram_stack = true;
    return pdPASS;
}

static struct bt_adapter adapter_memory;
static void *heap_caps_calloc(size_t count, size_t size, uint32_t caps)
{
    (void)count;
    (void)size;
    (void)caps;
    return &adapter_memory;
}
static void heap_caps_free(void *p) { (void)p; }

static void bt_publish(enum p4_usb_bt_state state, esp_err_t error)
{
    published_state = state;
    published_error = error;
}

#include "bt_flash.inc"

/* A new boot: RAM state cleared, the RTC mark kept. */
static void boot(esp_reset_reason_t reason)
{
    reset_reason = reason;
    table_loaded = false;
    atomic_store(&s_flash_ready, false);
    s_flash_error = ESP_ERR_INVALID_STATE;
    atomic_store(&s_active, false);
    psram_stack = true;
    logs = bt_tasks = flash_tasks = cache_asserts = aborts = deletes = 0;
    out_of_memory = false;
    published_state = -1;
    create_fails = false;
    have_nvs = true;
}

static void attach(void)
{
    atomic_store(&s_active, false);
    atomic_store(&s_pending, 1);
    p4_usb_bt_poll();
}

int main(void)
{
    /* Without the read first, NVS on the stack task hits the assert. */
    boot(ESP_RST_POWERON);
    nvs_use();
    assert(cache_asserts == 1);

    /* The read on the internal stack; NVS later keeps the cache on. */
    s_mark[0] = 0x1234;
    boot(ESP_RST_POWERON);
    p4_usb_bt_prepare();
    assert(flash_tasks == 1 && cache_asserts == 0 && atomic_load(&s_flash_ready));
    nvs_use();
    nvs_use();
    assert(cache_asserts == 0);
    attach();
    assert(bt_tasks == 1 && logs == 0 && deletes == 1);

    /* Memory runs out once the read task runs: its exit allocates nothing. */
    boot(ESP_RST_POWERON);
    out_of_memory = true;
    p4_usb_bt_prepare();
    assert(atomic_load(&s_flash_ready) && deletes == 1 && aborts == 0);

    /* No task memory: Bluetooth stays off and the adapter only reports. */
    boot(ESP_RST_POWERON);
    create_fails = true;
    p4_usb_bt_prepare();
    assert(!atomic_load(&s_flash_ready) && s_flash_error == ESP_ERR_NO_MEM && logs == 1);
    create_fails = false;
    attach();
    assert(bt_tasks == 0 && published_state == P4_USB_BT_ERROR &&
            published_error == ESP_ERR_NO_MEM && logs == 2);

    /* No NVS partition */
    boot(ESP_RST_POWERON);
    have_nvs = false;
    p4_usb_bt_prepare();
    assert(!atomic_load(&s_flash_ready) && s_flash_error == ESP_ERR_NOT_FOUND);
    attach();
    assert(bt_tasks == 0 && published_state == P4_USB_BT_ERROR);

    /* A fault during the start: one boot without Bluetooth, then a retry. */
    const esp_reset_reason_t faults[] = {
        ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT,
    };
    for (unsigned i = 0; i < sizeof(faults) / sizeof(faults[0]); i++)
    {
        bt_mark(true);
        boot(faults[i]);
        p4_usb_bt_prepare();
        assert(flash_tasks == 0 && !atomic_load(&s_flash_ready) && logs == 1);
        assert(s_mark[0] == 0 && s_mark[1] == ~0u);
        attach();
        assert(bt_tasks == 0 && published_state == P4_USB_BT_ERROR &&
                published_error == ESP_ERR_INVALID_STATE);
        boot(faults[i]);
        p4_usb_bt_prepare();
        assert(atomic_load(&s_flash_ready) && cache_asserts == 0);
        attach();
        assert(bt_tasks == 1);
    }

    /* The mark alone, or a fault without a valid mark, keeps Bluetooth. */
    const esp_reset_reason_t others[] = { ESP_RST_POWERON, ESP_RST_SW, ESP_RST_EXT };
    for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++)
    {
        bt_mark(true);
        boot(others[i]);
        p4_usb_bt_prepare();
        assert(atomic_load(&s_flash_ready) && s_mark[0] == 0);
    }
    s_mark[0] = BT_MARK_MAGIC;
    s_mark[1] = 0;
    boot(ESP_RST_PANIC);
    p4_usb_bt_prepare();
    assert(atomic_load(&s_flash_ready));
    bt_mark(false);
    boot(ESP_RST_PANIC);
    p4_usb_bt_prepare();
    assert(atomic_load(&s_flash_ready));

    puts("BT_FLASH PASS");
    return 0;
}
