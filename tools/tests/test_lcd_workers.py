# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
FLAGS = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g"]

# FreeRTOS and ESP-IDF stubs for components/p4_shared/p4_lcd_workers.c
STUBS = {
    "esp_err.h": """#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
""",
    "freertos/FreeRTOS.h": """#pragma once
#include <stdint.h>
#include <stddef.h>
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
typedef void *TaskHandle_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define tskIDLE_PRIORITY 0
#define tskNO_AFFINITY 0x7fffffff
#define pdMS_TO_TICKS(ms) (ms)
""",
    "freertos/task.h": """#pragma once
#include "freertos/FreeRTOS.h"
typedef struct { uint32_t ulRunTimeCounter; } TaskStatus_t;
enum { eReady };
static int stub_created, stub_fail_at, stub_core[4], stub_info_calls, stub_warnings;
static TaskHandle_t stub_notified, stub_current1;
static uint32_t stub_runtime;
static char stub_tasks[4];
static void stub_reset(void)
{
    stub_created = stub_fail_at = stub_info_calls = stub_warnings = 0;
    stub_notified = stub_current1 = NULL;
    stub_runtime = 0;
}
static BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name,
        uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out, BaseType_t core,
        uint32_t caps)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)caps;
    if (++stub_created == stub_fail_at)
        return 0;
    stub_core[stub_created - 1] = core;
    *out = &stub_tasks[stub_created - 1];
    return pdPASS;
}
static void xTaskNotifyGive(TaskHandle_t t) { stub_notified = t; }
static void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { stub_notified = t; *w = 1; }
static uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks) { (void)clear; (void)ticks; return 1; }
static TaskHandle_t xTaskGetCurrentTaskHandleForCore(BaseType_t core) { return core == 1 ? stub_current1 : NULL; }
static void vTaskGetInfo(TaskHandle_t t, TaskStatus_t *s, BaseType_t a, int b)
{
    (void)t; (void)a; (void)b;
    stub_info_calls++;
    s->ulRunTimeCounter = stub_runtime;
}
""",
    "esp_heap_caps.h": "#pragma once\n#define MALLOC_CAP_SPIRAM 0\n",
    "esp_log.h": "#pragma once\n#define ESP_LOGW(tag, ...) (stub_warnings++)\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class LcdWorkersTest(unittest.TestCase):
    def run_test(self, unicore):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in STUBS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text)
            (root / "sdkconfig.h").write_text(
                "#pragma once\n#define CONFIG_FREERTOS_UNICORE %d\n" % unicore)
            binary = root / "test"
            build = subprocess.run([
                shutil.which("cc"), *FLAGS, "-Wno-unused-function", "-I" + str(root),
                "-I" + str(REPO / "components/p4_shared"),
                "-I" + str(REPO / "components/p4_shared/include"),
                str(REPO / "tools/tests/lcd_workers_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_two_cores(self):
        self.run_test(0)

    def test_one_core(self):
        self.run_test(1)


if __name__ == "__main__":
    unittest.main()
