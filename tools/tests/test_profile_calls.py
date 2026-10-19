# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_PROFILE_CALLS 1\n"
        "#define CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ 400\n",
    "esp_attr.h": "#define DRAM_ATTR\n#define IRAM_ATTR\n",
    "esp_cpu.h": "#include <stdint.h>\n"
        "extern _Thread_local unsigned mock_core;\n"
        "extern _Thread_local uint32_t mock_cycles, mock_step;\n"
        "static inline unsigned esp_cpu_get_core_id(void) { return mock_core; }\n"
        "static inline uint32_t esp_cpu_get_cycle_count(void) "
        "{ return mock_cycles += mock_step; }\n",
    "esp_err.h": "typedef int esp_err_t;\n",
    "esp_log.h": "void mock_log(const char *format, ...);\n"
        "#define ESP_LOGI(tag, ...) mock_log(__VA_ARGS__)\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\ntypedef int BaseType_t;\n"
        "typedef uint32_t TickType_t;\n",
    "freertos/queue.h": "typedef struct queue *QueueHandle_t;\n",
    "riscv/csr.h": "#define MSTATUS_MIE 8u\n"
        "#define RV_CLEAR_CSR(reg, bit) MSTATUS_MIE\n"
        "#define RV_SET_CSR(reg, bit) ((void)(bit))\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class ProfileCallsTest(unittest.TestCase):
    def test_calls(self):
        self.run_calls("address,undefined", ("0", "1"))

    def test_calls_threads(self):
        self.run_calls("thread", ("1",))

    def run_calls(self, sanitizer, cases):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "profile_calls_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=" + sanitizer, "-g", "-pthread",
                "-I" + str(root), "-I" + str(REPO / "components/pcsx_platform"),
                str(REPO / "tools/tests/profile_calls_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case], capture_output=True,
                                            text=True, timeout=120)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
