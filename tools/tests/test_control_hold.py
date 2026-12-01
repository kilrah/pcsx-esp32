# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n#define ESP_ERR_NO_MEM 0x101\n"
        "#define ESP_ERR_INVALID_ARG 0x102\n",
    "sdkconfig.h": "#define CONFIG_PCSX_GPU_APPROX 0\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) mock_log(__VA_ARGS__)\n",
    "freertos/FreeRTOS.h": "#define pdFALSE 0\n#define pdTRUE 1\n"
        "#define portMAX_DELAY 0xffffffffu\n#define pdMS_TO_TICKS(ms) (ms)\n",
    "freertos/event_groups.h": "#include <stdint.h>\n"
        "typedef uint32_t EventBits_t;\n"
        "typedef struct EventGroup *EventGroupHandle_t;\n"
        "EventGroupHandle_t xEventGroupCreate(void);\n"
        "EventBits_t xEventGroupGetBits(EventGroupHandle_t group);\n"
        "EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t set);\n"
        "EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t clear);\n"
        "EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t wait, "
        "int clear, int all, unsigned ticks);\n",
}


class ControlHoldTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_gpu_approx_flat(self):
        # GPU Approx modes and Flat Max Diff as the renderer reads them
        headers = {**HEADERS,
                   "sdkconfig.h": "#define CONFIG_PCSX_GPU_APPROX 1\n"
                   "#define CONFIG_PCSX_GPU_APPROX_STEP 512\n"
                   "#define CONFIG_PCSX_GPU_APPROX_STEP_PLUS 1024\n"
                   "#define CONFIG_PCSX_GPU_APPROX_FLAT 16\n",
                   "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
                   "freertos/FreeRTOS.h": HEADERS["freertos/FreeRTOS.h"]
                   + "typedef int portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED 0\n"
                   "#define portENTER_CRITICAL(m) ((void)(m))\n"
                   "#define portEXIT_CRITICAL(m) ((void)(m))\n"}
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in headers.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "control_approx_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                "-I" + str(root),
                "-I" + str(REPO / "components/pcsx_platform"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/control_approx_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("control approx OK", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_hold(self):
        for sanitizer in ("address,undefined", "thread"):
            with self.subTest(sanitizer=sanitizer), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "control_hold_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=" + sanitizer, "-g", "-pthread",
                    "-I" + str(root),
                    "-I" + str(REPO / "components/pcsx_platform"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/control_hold_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
