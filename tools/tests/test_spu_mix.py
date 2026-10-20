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
        "static inline uint32_t esp_cpu_get_cycle_count(void)\n"
        "{ static uint32_t c; return c += 7; }\n",
    "esp_heap_caps.h": "#include <stddef.h>\n#define MALLOC_CAP_SPIRAM 1\n"
        "void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps);\n"
        "void heap_caps_free(void *p);\n",
    "esp_log.h": "void test_log(const char *fmt, ...);\n"
        "#define ESP_LOGE(tag, fmt, ...) test_log(fmt, ##__VA_ARGS__)\n"
        "#define ESP_LOGI(tag, fmt, ...) test_log(fmt, ##__VA_ARGS__)\n",
    "esp_timer.h": "#include <stdint.h>\nstatic inline int64_t esp_timer_get_time(void) { return 0; }\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class SpuMixTest(unittest.TestCase):
    def test_gate_and_check(self):
        for long_check in ("", "#define CONFIG_PCSX_SPU_MIX_LONG_CHECK 1\n"):
            with self.subTest(long_check=bool(long_check)), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).write_text("#pragma once\n" + text)
                (root / "sdkconfig.h").write_text("#pragma once\n" + long_check)
                binary = root / "spu_mix_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                    "-I" + str(root), "-I" + str(REPO / "components/pcsx/spu"),
                    "-I" + str(REPO / "components/pcsx/pie"),
                    str(REPO / "tools/tests/spu_mix_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
