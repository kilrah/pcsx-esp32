# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
MINIZ = REPO / "components/pcsx/core/deps/libchdr/deps/miniz-3.1.2"
# As in the ROM build; the rest leaves out what the test does not use.
DEFINES = ["-DTDEFL_LESS_MEMORY=1", "-DMINIZ_NO_STDIO", "-DMINIZ_NO_ARCHIVE_APIS",
           "-DMINIZ_NO_TIME", "-DMINIZ_NO_ZLIB_COMPATIBLE_NAMES"]
HEADERS = {
    "esp_heap_caps.h": "#include <stddef.h>\n#define MALLOC_CAP_SPIRAM 4\n"
        "void *heap_caps_malloc(size_t size, unsigned caps);\n"
        "void *heap_caps_calloc(size_t count, size_t size, unsigned caps);\n",
    "freertos/FreeRTOS.h": "#include <stdint.h>\ntypedef int BaseType_t;\n"
        "typedef unsigned UBaseType_t;\n#define pdFALSE 0\n#define pdTRUE 1\n#define pdPASS 1\n"
        "#define portMAX_DELAY 0xffffffffu\n#define tskIDLE_PRIORITY 0\n"
        "#define tskNO_AFFINITY 0x7fffffff\n",
    "freertos/task.h": "typedef struct mock_task *TaskHandle_t;\n"
        "typedef void (*TaskFunction_t)(void *);\n"
        "BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t code, const char *name, "
        "uint32_t stack, void *arg, UBaseType_t priority, TaskHandle_t *handle, "
        "BaseType_t core, UBaseType_t caps);\n"
        "void vTaskSuspend(TaskHandle_t task);\nvoid vTaskDeleteWithCaps(TaskHandle_t task);\n",
    "freertos/semphr.h": "typedef struct mock_semaphore *SemaphoreHandle_t;\n"
        "SemaphoreHandle_t xSemaphoreCreateBinary(void);\n"
        "BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t ticks);\n"
        "BaseType_t xSemaphoreGive(SemaphoreHandle_t s);\n"
        "void vSemaphoreDelete(SemaphoreHandle_t s);\n",
}


class DeflateTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    @unittest.skipUnless((MINIZ / "miniz.c").exists(), "libchdr submodule required")
    def test_deflate(self):
        for sanitizer in ("address,undefined", "thread"):
            with self.subTest(sanitizer=sanitizer), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for name, text in HEADERS.items():
                    (root / name).parent.mkdir(exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
                compiler = [shutil.which("cc"), "-std=gnu11", "-g", "-pthread",
                            "-fsanitize=" + sanitizer, "-I" + str(root), "-I" + str(MINIZ),
                            "-I" + str(REPO / "components/p4_shared/include")] + DEFINES
                build = subprocess.run(compiler + ["-c", str(MINIZ / "miniz.c"),
                                                   "-o", str(root / "miniz.o")],
                                       capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                binary = root / "deflate_test"
                build = subprocess.run(compiler + [
                    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    str(REPO / "components/p4_shared/p4_deflate.c"),
                    str(REPO / "tools/tests/deflate_test.c"), str(root / "miniz.o"),
                    "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
