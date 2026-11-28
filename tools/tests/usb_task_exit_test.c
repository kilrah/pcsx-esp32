/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Task exits of components/p4_usb_pad: the adapter, stack, USB library and
   client tasks park and their owners delete them by handle. Functions are
   taken from the source by test_usb_pad.py; the adapter and client task
   bodies are stand-ins. Tasks are threads. After the start every
   allocation fails, and a self-delete WithCaps then counts as the abort of
   idf_additions.c:204. */

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int esp_err_t;
typedef int BaseType_t;
typedef void (*TaskFunction_t)(void *);
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xffffffffu
#define eSetValueWithOverwrite 0
#define MALLOC_CAP_SPIRAM (1 << 10)
#define MALLOC_CAP_8BIT (1 << 2)
#define pdMS_TO_TICKS(ms) (ms)
#define BT_PRIORITY 7
#define PAD_TASK_PRIORITY 7
#define PAD_TASK_CORE 1
#define ESP_INTR_FLAG_LOWMED 0
#define USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS 1u
#define USB_HOST_LIB_EVENT_FLAGS_ALL_FREE 2u
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define portENTER_CRITICAL(x) pthread_mutex_lock(x)
#define portEXIT_CRITICAL(x) pthread_mutex_unlock(x)
#define configASSERT(x) assert(x)
typedef pthread_mutex_t portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER

static const char *esp_err_to_name(esp_err_t error) { (void)error; return "error"; }

/* Tasks */
struct task
{
    pthread_t thread;
    TaskFunction_t function;
    void *arg;
    atomic_bool parked, deleted;
    atomic_uint notified;
    atomic_bool has_notice;
};
typedef struct task *TaskHandle_t;

static struct task main_task;
static _Thread_local struct task *current = &main_task;
static atomic_bool no_memory;
static atomic_int aborts, deletes, creates;
static TaskFunction_t fail_create;
static pthread_mutex_t park_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t park_wake = PTHREAD_COND_INITIALIZER;

static void *task_entry(void *arg)
{
    struct task *task = arg;

    current = task;
    task->function(task->arg);
    assert(!"a task returned");
    return NULL;
}

static BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t function, const char *name,
        uint32_t stack, void *arg, int priority, TaskHandle_t *handle, int core, uint32_t caps)
{
    (void)name;
    (void)stack;
    (void)priority;
    (void)core;
    assert(caps & MALLOC_CAP_SPIRAM);
    if (function == fail_create || atomic_load(&no_memory))
        return pdFAIL;
    struct task *task = calloc(1, sizeof(*task));

    task->function = function;
    task->arg = arg;
    if (handle)
        *handle = task;
    atomic_fetch_add(&creates, 1);
    pthread_create(&task->thread, NULL, task_entry, task);
    return pdPASS;
}

static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return current; }

static void vTaskDelay(unsigned ticks)
{
    (void)ticks;
    usleep(200);
}

/* A suspended task never runs again in these tests. */
static void vTaskSuspend(TaskHandle_t task)
{
    assert(!task);
    atomic_store(&current->parked, true);
    pthread_mutex_lock(&park_lock);
    for (;;)
        pthread_cond_wait(&park_wake, &park_lock);
}

/* Checked by the owner right before a delete */
static void (*before_delete)(TaskHandle_t task);

static void vTaskDeleteWithCaps(TaskHandle_t task)
{
    if (!task || task == current)
    {
        /* The clean-up task cannot be created. */
        if (atomic_load(&no_memory))
            atomic_fetch_add(&aborts, 1);
        vTaskSuspend(NULL);
    }
    assert(!atomic_load(&task->deleted));
    if (before_delete)
        before_delete(task);
    /* prvTaskDeleteWithCaps suspends it and waits until it is off the core. */
    while (!atomic_load(&task->parked))
        usleep(100);
    atomic_store(&task->deleted, true);
    atomic_fetch_add(&deletes, 1);
}

static void xTaskNotify(TaskHandle_t task, uint32_t value, int action)
{
    (void)action;
    atomic_store(&task->notified, value);
    atomic_store(&task->has_notice, true);
}

static void xTaskNotifyWait(uint32_t in, uint32_t out, uint32_t *value, uint32_t wait)
{
    (void)in;
    (void)out;
    (void)wait;
    while (!atomic_load(&current->has_notice))
        usleep(100);
    atomic_store(&current->has_notice, false);
    *value = atomic_load(&current->notified);
}

static void *heap_caps_calloc(size_t count, size_t size, uint32_t caps)
{
    (void)caps;
    return atomic_load(&no_memory) ? NULL : calloc(count, size);
}
static void heap_caps_free(void *p) { free(p); }

/* Bluetooth */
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
struct bt_adapter
{
    uint8_t address;
    TaskHandle_t stack_task;
    atomic_bool stack_done, stack_failed;
};
static const char *TAG = "test";
static atomic_bool s_active, s_stop, s_stuck, s_flash_ready = true;
static esp_err_t s_flash_error;
static atomic_uint s_pending, s_received;
static portMUX_TYPE s_info_lock = portMUX_INITIALIZER_UNLOCKED;
static struct p4_usb_bt_info s_info;
static TaskHandle_t s_task;
static atomic_bool s_task_done;

static void bt_task(void *arg);

#include "bt_exit.inc"

/* bt_task stand-in: its end as in the source; bt_restart restarts once. */
static atomic_bool bt_restart, bt_release;
static atomic_int bt_runs;
static void bt_task(void *arg)
{
    struct bt_adapter *bt = arg;
    uint8_t address = bt->address;

    atomic_fetch_add(&bt_runs, 1);
    while (!atomic_load(&s_stop) && !atomic_load(&bt_release))
        usleep(100);
    atomic_store(&bt_release, false);
    /* After the start, memory is gone. */
    atomic_store(&no_memory, true);
    bool restart = atomic_exchange(&bt_restart, false) && !atomic_load(&s_stop);

    heap_caps_free(bt);
    if (restart)
        atomic_store(&s_pending, address);
    bt_publish(restart ? P4_USB_BT_STARTING : P4_USB_BT_ABSENT, ESP_OK);
    bt_park(&s_task_done);
}

static void check_adapter_delete(TaskHandle_t task)
{
    /* Not published as inactive or replaced before the delete */
    assert(task == s_task && atomic_load(&s_active) && atomic_load(&s_task_done));
}

/* bt_stack_task stand-in */
static void stack_task(void *arg)
{
    struct bt_adapter *bt = arg;

    bt_park(&bt->stack_done);
}
static void stack_task_failed(void *arg)
{
    struct bt_adapter *bt = arg;

    bt_park(&bt->stack_failed);
}
static atomic_bool stack_hold;
static void stack_task_stuck(void *arg)
{
    (void)arg;
    while (atomic_load(&stack_hold))
        usleep(100);
    for (;;)
        usleep(1000);
}

/* USB host library */
static atomic_bool s_running, s_client_active;
static atomic_uint s_buttons;
static TaskHandle_t s_lib_task, s_client_task;
static atomic_bool s_lib_done, s_client_done;
typedef struct usb_client { int unused; } *usb_host_client_handle_t;
static struct usb_client client_memory;
static usb_host_client_handle_t s_client;
typedef struct
{
    int intr_flags;
    int peripheral_map;
} usb_host_config_t;
typedef struct
{
    bool is_synchronous;
    int max_num_event_msg;
    struct { void (*client_event_callback)(const void *, void *); } async;
} usb_host_client_config_t;
static void pad_client_event(const void *event, void *arg)
{
    (void)event;
    (void)arg;
}
static esp_err_t install_result, register_result;
static bool oom_install, oom_register;
static atomic_bool installed, lib_wake;
static atomic_uint lib_flags;
static esp_err_t usb_host_install(const usb_host_config_t *config)
{
    (void)config;
    if (oom_install)
        atomic_store(&no_memory, true);
    if (install_result == ESP_OK)
        atomic_store(&installed, true);
    return install_result;
}
static void usb_host_uninstall(void)
{
    assert(atomic_load(&installed));
    atomic_store(&installed, false);
}
static void usb_host_lib_handle_events(uint32_t wait, uint32_t *flags)
{
    (void)wait;
    while (!atomic_load(&lib_wake))
        usleep(100);
    atomic_store(&lib_wake, false);
    *flags = atomic_exchange(&lib_flags, 0);
}
static void usb_host_lib_unblock(void) { atomic_store(&lib_wake, true); }
static esp_err_t usb_host_device_free_all(void) { return ESP_OK; }
static esp_err_t usb_host_client_register(const usb_host_client_config_t *config,
        usb_host_client_handle_t *client)
{
    (void)config;
    if (oom_register)
        atomic_store(&no_memory, true);
    *client = &client_memory;
    return register_result;
}
static void usb_host_client_deregister(usb_host_client_handle_t client)
{
    (void)client;
    atomic_fetch_or(&lib_flags, USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS);
    atomic_store(&lib_wake, true);
}
static void p4_bt_init(void) { }
static void p4_usb_bt_prepare(void) { }
static uint32_t p4_bt_read(void) { return 0; }
static bool p4_bt_connected(void) { return false; }

static void pad_park(atomic_bool *done);

/* pad_client_task stand-in: its end as in the source */
static void pad_client_task(void *arg)
{
    (void)arg;
    while (atomic_load(&s_running))
        p4_usb_bt_poll();
    p4_usb_bt_shutdown();
    usb_host_client_deregister(s_client);
    s_client = NULL;
    atomic_store(&s_client_active, false);
    pad_park(&s_client_done);
}

static void check_pad_delete(TaskHandle_t task)
{
    if (task == s_task)
    {
        check_adapter_delete(task);
        return;
    }
    assert(task == s_lib_task || task == s_client_task);
    if (task == s_lib_task)
        assert(atomic_load(&s_lib_done) && !atomic_load(&installed));
    else
        assert(atomic_load(&s_client_done));
}

#include "pad_exit.inc"

static void reset(void)
{
    atomic_store(&no_memory, false);
    atomic_store(&aborts, 0);
    atomic_store(&deletes, 0);
    atomic_store(&creates, 0);
    fail_create = NULL;
    oom_install = oom_register = false;
    before_delete = NULL;
}

static void wait_for(atomic_bool *flag)
{
    while (!atomic_load(flag))
        usleep(100);
}

int main(void)
{
    /* Stack task: done is deleted; failed and stuck are kept. */
    struct bt_adapter adapter = {0};

    reset();
    xTaskCreatePinnedToCoreWithCaps(stack_task, "s", 1, &adapter, 1, &adapter.stack_task,
            1, MALLOC_CAP_SPIRAM);
    atomic_store(&no_memory, true);
    wait_for(&adapter.stack_done);
    bt_stack_reap(&adapter);
    assert(!adapter.stack_task && deletes == 1 && aborts == 0);

    reset();
    adapter = (struct bt_adapter){0};
    xTaskCreatePinnedToCoreWithCaps(stack_task_failed, "s", 1, &adapter, 1,
            &adapter.stack_task, 1, MALLOC_CAP_SPIRAM);
    wait_for(&adapter.stack_failed);
    bt_stack_reap(&adapter);
    assert(adapter.stack_task && deletes == 0);

    reset();
    adapter = (struct bt_adapter){0};
    atomic_store(&stack_hold, true);
    xTaskCreatePinnedToCoreWithCaps(stack_task_stuck, "s", 1, &adapter, 1,
            &adapter.stack_task, 1, MALLOC_CAP_SPIRAM);
    bt_stack_reap(&adapter);
    assert(adapter.stack_task && deletes == 0);

    /* Adapter task: removal, then a restart, then stop. */
    reset();
    before_delete = check_adapter_delete;
    atomic_store(&s_pending, 1);
    p4_usb_bt_poll();
    assert(atomic_load(&s_active) && s_task);
    while (atomic_load(&bt_runs) != 1)
        usleep(100);
    p4_usb_bt_poll();
    assert(atomic_load(&s_active) && creates == 1);
    atomic_store(&bt_release, true);
    wait_for(&s_task_done);
    struct p4_usb_bt_info info;
    p4_usb_bt_get_info(&info);
    assert(info.active);
    p4_usb_bt_poll();
    assert(!atomic_load(&s_active) && !s_task && deletes == 1 && aborts == 0);

    reset();
    before_delete = check_adapter_delete;
    atomic_store(&s_pending, 2);
    p4_usb_bt_poll();
    atomic_store(&bt_restart, true);
    atomic_store(&no_memory, false);
    atomic_store(&bt_release, true);
    wait_for(&s_task_done);
    /* The restart waits for the delete, then starts a new task. */
    atomic_store(&no_memory, false);
    p4_usb_bt_poll();
    assert(deletes == 1 && atomic_load(&s_active) && s_task && creates == 2);
    p4_usb_bt_shutdown();
    assert(!atomic_load(&s_active) && !s_task && deletes == 2 && aborts == 0);
    atomic_store(&s_stop, false);

    /* USB install fails */
    reset();
    before_delete = check_pad_delete;
    install_result = ESP_FAIL;
    oom_install = true;
    assert(p4_usb_pad_init() == ESP_FAIL);
    assert(!s_lib_task && deletes == 1 && aborts == 0);

    /* Client registration fails */
    reset();
    before_delete = check_pad_delete;
    install_result = ESP_OK;
    register_result = ESP_FAIL;
    oom_register = true;
    assert(p4_usb_pad_init() == ESP_FAIL);
    assert(!s_lib_task && !atomic_load(&installed) && deletes == 1 && aborts == 0);

    /* Client task cannot be created */
    reset();
    before_delete = check_pad_delete;
    register_result = ESP_OK;
    fail_create = pad_client_task;
    oom_register = true;
    assert(p4_usb_pad_init() == ESP_ERR_NO_MEM);
    assert(!s_lib_task && !s_client_task && deletes == 1 && aborts == 0);

    /* Running with an adapter, then stop */
    reset();
    install_result = ESP_OK;
    assert(p4_usb_pad_init() == ESP_OK);
    before_delete = NULL;
    atomic_store(&s_pending, 3);
    while (!atomic_load(&s_active))
        usleep(100);
    atomic_store(&no_memory, true);
    before_delete = check_pad_delete;
    p4_usb_pad_shutdown();
    assert(!s_lib_task && !s_client_task && !atomic_load(&s_active) && !s_task);
    assert(deletes == 3 && aborts == 0 && !atomic_load(&installed));

    puts("TASK_EXIT PASS");
    return 0;
}
