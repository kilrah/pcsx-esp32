# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) mock_log(__VA_ARGS__)\n",
    "freertos/FreeRTOS.h": "typedef int portMUX_TYPE;\n"
        "#define portMUX_INITIALIZER_UNLOCKED 0\n"
        "#define portENTER_CRITICAL(m) "
        "while (__atomic_exchange_n(m, 1, __ATOMIC_ACQUIRE)) {}\n"
        "#define portEXIT_CRITICAL(m) __atomic_store_n(m, 0, __ATOMIC_RELEASE)\n",
}

# For menu_control_test.c: the real request queue and console parser.
CONTROL_HEADERS = {
    **HEADERS,
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_NO_MEM 0x101\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "freertos/FreeRTOS.h": HEADERS["freertos/FreeRTOS.h"]
        + "#define pdFALSE 0\n#define pdTRUE 1\n#define portMAX_DELAY 0xffffffffu\n"
        "#define pdMS_TO_TICKS(ms) (ms)\n",
    "freertos/event_groups.h": "#include <stdint.h>\n"
        "typedef uint32_t EventBits_t;\n"
        "typedef EventBits_t *EventGroupHandle_t;\n"
        "EventGroupHandle_t xEventGroupCreate(void);\n"
        "EventBits_t xEventGroupGetBits(EventGroupHandle_t group);\n"
        "EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t set);\n"
        "EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t clear);\n"
        "EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t wait, "
        "int clear, int all, unsigned ticks);\n",
}


class MenuTest(unittest.TestCase):
    def build(self, root, headers, source, extra=()):
        for name, text in headers.items():
            (root / name).parent.mkdir(exist_ok=True)
            (root / name).write_text("#pragma once\n" + text)
        binary = root / Path(source).stem
        build = subprocess.run([
            shutil.which("cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
            "-I" + str(root), *extra,
            "-I" + str(REPO / "boards/p4_nano"),
            "-I" + str(REPO / "boards/p4_nano/include"),
            "-I" + str(REPO / "components/pcsx_platform/include"),
            str(REPO / "tools/tests" / source), "-o", str(binary),
        ], capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
        return binary

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), HEADERS, "menu_test.c")
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_menu_with_control(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = self.build(Path(directory), CONTROL_HEADERS, "menu_control_test.c",
                                ["-I" + str(REPO / "components/pcsx_platform")])
            for order in ("1", "2", "3"):
                with self.subTest(order=order):
                    result = subprocess.run([str(binary), order], capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
