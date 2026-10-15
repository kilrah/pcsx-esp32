# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
HEADERS = {
    "sdkconfig.h": "#define CONFIG_PCSX_GPU_THREAD 1\n#define CONFIG_PCSX_GPU_THREAD_VOUT 1\n#define CONFIG_PCSX_VIDEO_RGB565 1\n"
        "#define CONFIG_PCSX_VIDEO_OUTPUT 1\n",
    "esp_err.h": "typedef int esp_err_t;\n#define ESP_OK 0\n",
    "esp_cpu.h": "",
    "esp_log.h": "#define ESP_LOGI(...) ((void)0)\n",
    "freertos/FreeRTOS.h": "",
    "freertos/task.h": "",
    "esp_timer.h": "#include <stdint.h>\nstatic inline int64_t esp_timer_get_time(void) "
        "{ return 0; }\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class VoutTest(unittest.TestCase):
    def build_and_run(self, source, *sources, defines=()):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                "-I" + str(root), "-I" + str(REPO / "main"),
                "-I" + str(REPO / "boards/p4_nano"),
                "-I" + str(REPO / "boards/p4_nano/include"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                "-I" + str(REPO / "components/pcsx/core/frontend"),
                "-I" + str(REPO / "components/pcsx/core/plugins/gpulib"),
                "-I" + str(REPO / "components/pcsx/core/include"),
                "-DUSE_ASYNC_GPU", "-DHAVE_bgr555_to_rgb565", *defines,
                str(REPO / "tools/tests" / source),
                *(str(REPO / path) for path in sources), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_conversion_layout(self):
        self.build_and_run("vout_test.c", "components/pcsx/core/frontend/cspace.c",
            "components/pcsx/cspace/cspace_rgb565.c")

    def test_bgr555_to_rgb565(self):
        self.build_and_run("cspace_test.c", "components/pcsx/cspace/cspace_rgb565.c")

    def test_bgr555_to_rgb565_esp_pie_path(self):
        self.build_and_run("cspace_test.c", "components/pcsx/cspace/cspace_rgb565.c",
            defines=("-DPCSX_CSPACE_ESP_PIE",))

    def test_source_buffer_states(self):
        self.build_and_run("frames_test.c")


if __name__ == "__main__":
    unittest.main()
