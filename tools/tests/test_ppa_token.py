# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "freertos/FreeRTOS.h": "#include <pthread.h>\n#include <stdint.h>\n"
        "typedef int BaseType_t;\ntypedef uint32_t TickType_t;\n"
        "typedef pthread_mutex_t portMUX_TYPE;\n#define pdTRUE 1\n#define pdFALSE 0\n"
        "#define portMAX_DELAY UINT32_MAX\n"
        "#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER\n"
        "#define portENTER_CRITICAL(l) pthread_mutex_lock(l)\n"
        "#define portEXIT_CRITICAL(l) pthread_mutex_unlock(l)\n"
        "#define portENTER_CRITICAL_ISR(l) pthread_mutex_lock(l)\n"
        "#define portEXIT_CRITICAL_ISR(l) pthread_mutex_unlock(l)\n",
    "freertos/semphr.h": "#include \"freertos/FreeRTOS.h\"\n"
        "typedef struct sem *SemaphoreHandle_t;\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);\n"
        "BaseType_t xSemaphoreGive(SemaphoreHandle_t s);\n"
        "BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken);\n",
}


class PpaTokenTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_token(self):
        for sanitizer in ("address,undefined", "thread"):
            with self.subTest(sanitizer=sanitizer), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                binary = root / "ppa_token_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=" + sanitizer, "-g", "-pthread", "-I" + str(root),
                    "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                    "-I" + str(REPO / "components/p4_shared/include"),
                    str(REPO / "tools/tests/ppa_token_test.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
