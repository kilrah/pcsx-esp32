# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_attr.h": "#define IRAM_ATTR\n#define DRAM_ATTR\n",
    "esp_cpu.h": "extern int mock_core;\n"
        "static inline int esp_cpu_get_core_id(void) { return mock_core; }\n",
    "esp_log.h": "extern int mock_errors;\n"
        "#define ESP_EARLY_LOGE(tag, ...) ((void)(tag), mock_errors++)\n",
    "esp_private/panic_internal.h": "extern void *g_exc_frames[2];\n",
    "esp_private/startup_internal.h": "typedef int esp_err_t;\n#define ESP_OK 0\n"
        "#define ESP_ERR_TIMEOUT 0x107\n#define BIT(n) (1u << (n))\n"
        "struct mock_init { esp_err_t (*fn)(void); const char *stage; unsigned cores; "
        "int priority; };\n"
        "#define ESP_SYSTEM_INIT_FN(f, stage, c, prio) static esp_err_t f(void); "
        "const struct mock_init mock_init_##f = {f, #stage, c, prio}; "
        "static esp_err_t f(void)\n",
    "esp_rom_sys.h": "",
    "freertos/FreeRTOS.h": "#include <stdint.h>\ntypedef uint32_t UBaseType_t;\n"
        "#define portNUM_PROCESSORS 2\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class BootTest(unittest.TestCase):
    def test_cpu1_wait(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "boot_wait_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-g", "-I" + str(root),
                "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                str(REPO / "tools/tests/boot_wait_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
