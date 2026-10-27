# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_cpu.h": "#include <stdint.h>\n"
        "static inline uint32_t esp_cpu_get_cycle_count(void) { return 0; }\n"
        "int mock_cpu(void);\n"
        "static inline int esp_cpu_get_core_id(void) { return mock_cpu(); }\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) mock_log(__VA_ARGS__)\n"
        "#define ESP_LOGW(tag, ...) mock_log(__VA_ARGS__)\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\n#include <stdlib.h>\n"
        "typedef int BaseType_t;\ntypedef unsigned UBaseType_t;\n"
        "#define pdPASS 1\n#define pdTRUE 1\n#define portMAX_DELAY 0xffffffffu\n"
        "#define tskIDLE_PRIORITY 0\n",
    "freertos/semphr.h": "typedef struct sem *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateBinary(void);\n"
        "SemaphoreHandle_t xSemaphoreCreateMutex(void);\n"
        "void vSemaphoreDelete(SemaphoreHandle_t s);\n"
        "BaseType_t xSemaphoreGive(SemaphoreHandle_t s);\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t wait);\n",
    "freertos/task.h": "typedef void *TaskHandle_t;\n"
        "typedef void (*TaskFunction_t)(void *);\n"
        "BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, "
        "uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core);\n"
        "TaskHandle_t xTaskGetCurrentTaskHandle(void);\n"
        "UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task);\n",
    "freertos/idf_additions.h": "#define MALLOC_CAP_SPIRAM (1 << 10)\n"
        "BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, "
        "uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *handle, BaseType_t core, "
        "UBaseType_t caps);\n",
}

# (worker core or -1, split): sdkconfig.h
POLICIES = {
    (-1, 0): "#define CONFIG_PCSX_MDEC_RUN_CALLER 1\n",
    (0, 0): "#define CONFIG_PCSX_MDEC_RUN_CPU0 1\n",
    (1, 0): "#define CONFIG_PCSX_MDEC_RUN_CPU1 1\n",
    (0, 1): "#define CONFIG_PCSX_MDEC_RUN_SPLIT 1\n#define CONFIG_PCSX_MDEC_SPLIT_CORE 0\n",
    (1, 1): "#define CONFIG_PCSX_MDEC_RUN_SPLIT 1\n#define CONFIG_PCSX_MDEC_SPLIT_CORE 1\n",
}


class MdecRunTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_policies(self):
        for (core, split), config in POLICIES.items():
            for sanitizer in ("address,undefined", "thread"):
                with self.subTest(core=core, split=split, sanitizer=sanitizer):
                    self.run_policy(core, split, config, sanitizer)

    def run_policy(self, core, split, config, sanitizer):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in {**HEADERS, "sdkconfig.h": config}.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "mdec_run_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra",
                "-Werror", "-Wno-unused-parameter", "-g", "-pthread",
                "-fsanitize=" + sanitizer, "-fno-sanitize-recover=all",
                "-DMOCK_CORE=%d" % core,
                "-DMOCK_SPLIT=%d" % split,
                "-I" + str(root), "-I" + str(REPO / "components/pcsx/mdec"),
                str(REPO / "tools/tests/mdec_run_test.c"),
                str(REPO / "tools/tests/mdec_freertos_mock.c"),
                str(REPO / "components/pcsx/mdec/mdec_run.c"),
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
