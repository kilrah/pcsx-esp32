# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n"
        "static inline const char *esp_err_to_name(esp_err_t e) { return \"\"; }\n",
    "driver/uart.h": "#include <stddef.h>\n"
        "int uart_write_bytes(int port, const void *data, size_t size);\n"
        "static inline int uart_read_bytes(int port, void *data, size_t size, int wait) "
        "{ return 0; }\n"
        "static inline int uart_driver_install(int port, int rx, int tx, int queue, "
        "void *handle, int flags) { return 0; }\n"
        "static inline int uart_is_driver_installed(int port) { return 1; }\n"
        "static inline int uart_wait_tx_done(int port, unsigned wait) { return 0; }\n",
    "driver/uart_vfs.h": "static inline void uart_vfs_dev_use_driver(int port) {}\n",
    "esp_log.h": "#include <stdarg.h>\n"
        "typedef int (*vprintf_like_t)(const char *, va_list);\n"
        "extern vprintf_like_t mock_vprintf;\n"
        "static inline vprintf_like_t esp_log_set_vprintf(vprintf_like_t f) "
        "{ mock_vprintf = f; return 0; }\n"
        "#define ESP_LOGW(tag, ...) ((void)0)\n",
    "freertos/FreeRTOS.h": "#define portMAX_DELAY 0xffffffffu\n#define pdPASS 1\n"
        "#define tskIDLE_PRIORITY 0\n#define tskNO_AFFINITY 0x7fffffff\n",
    "freertos/semphr.h": "typedef int *SemaphoreHandle_t;\nextern int mock_mutex;\n"
        "void mock_before_take(void);\n"
        "static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) "
        "{ return &mock_mutex; }\n"
        "static inline int xSemaphoreTake(SemaphoreHandle_t s, unsigned wait) "
        "{ mock_before_take(); return !(*s)++; }\n"
        "static inline int xSemaphoreGive(SemaphoreHandle_t s) { return !--(*s); }\n",
    "freertos/task.h": "static inline int xTaskCreatePinnedToCore(void (*f)(void *), "
        "const char *name, unsigned stack, void *arg, unsigned prio, void *handle, "
        "int core) { return pdPASS; }\n",
}


class ConsoleTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_output(self):
        for direct in (True, False):
            with self.subTest(direct=direct), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                (root / "sdkconfig.h").write_text(
                    "#define CONFIG_ESP_CONSOLE_UART_NUM 0\n"
                    + ("#define CONFIG_ESP_CONSOLE_SECONDARY_NONE 1\n" if direct else ""))
                (root / "mutex.c").write_text("int mock_mutex;\n")
                binary = root / "console_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-Wno-unused-function",
                    "-fsanitize=address,undefined", "-g", "-I" + str(root),
                    "-I" + str(REPO / "boards/p4_nano"),
                    "-I" + str(REPO / "boards/p4_nano/include"),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/console_test.c"), str(root / "mutex.c"),
                    "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
