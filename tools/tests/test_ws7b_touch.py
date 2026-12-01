# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "sdkconfig.h": "",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n"
        "#define ESP_ERR_INVALID_RESPONSE 0x108\n",
    "esp_log.h": "#include <stdio.h>\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__), printf(\"\\n\"))\n",
    "driver/i2c_master.h": "#include <stddef.h>\n#include <stdint.h>\n#include \"esp_err.h\"\n"
        "typedef struct i2c_dev *i2c_master_dev_handle_t;\n"
        "esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, "
        "const uint8_t *write, size_t write_size, uint8_t *read, size_t read_size, int timeout);\n"
        "esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t *write, "
        "size_t write_size, int timeout);\n",
    "driver/gpio.h": "#include <stdint.h>\n#define GPIO_MODE_OUTPUT 2\n"
        "typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;\n"
        "int gpio_config(const gpio_config_t *config);\nint gpio_set_level(int pin, int level);\n",
    "freertos/FreeRTOS.h": "#define pdMS_TO_TICKS(ms) (ms)\n",
    "freertos/task.h": "void vTaskDelay(unsigned ticks);\n",
}


class Ws7bTouchTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_gt911(self):
        for rotate in ("0", "1"):
            with self.subTest(rotate_180=rotate), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "ws7b_touch_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                    "-DCONFIG_PCSX_LCD_ROTATE_180=" + rotate, "-I" + str(root),
                    "-I" + str(REPO / "boards/waveshare_p4_7b"),
                    "-I" + str(REPO / "components/p4_dsi/include"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    str(REPO / "tools/tests/ws7b_touch_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
