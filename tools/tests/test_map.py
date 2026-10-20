# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HEADERS = {
    "esp_heap_caps.h": "#include <stddef.h>\n#include <stdint.h>\n"
        "#define MALLOC_CAP_8BIT (1 << 2)\n#define MALLOC_CAP_SPIRAM (1 << 10)\n"
        "#define MALLOC_CAP_DEFAULT (1 << 12)\n"
        "void *heap_caps_aligned_calloc(size_t align, size_t n, size_t size, uint32_t caps);\n"
        "void heap_caps_free(void *ptr);\n",
    "esp_log.h": "#include <stdio.h>\n"
        "#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__), putchar('\\n'))\n",
    "sdkconfig.h": "#define CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL 16384\n",
}


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class MapTest(unittest.TestCase):
    def test_aligned_map(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in HEADERS.items():
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "map_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-I" + str(root), "-I" + str(REPO / "main"),
                "-I" + str(REPO / "components/pcsx/core/frontend"),
                str(REPO / "tools/tests/map_test.c"), str(REPO / "main/pcsx_map.c"),
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    def test_vram_through_hook(self):
        # gpulib maps video RAM with gpu.mmap, which the libretro frontend
        # passes to psxMap, only with GPULIB_USE_MMAP set; else it uses calloc.
        cmake = (REPO / "components/pcsx/CMakeLists.txt").read_text()
        self.assertIn("    GPULIB_USE_MMAP=1\n", cmake)
        libretro = (REPO / "components/pcsx/core/frontend/libretro.c").read_text()
        self.assertIn("return psxMap(0, size, 0, MAP_TAG_VRAM);", libretro)

    def test_hook_before_core(self):
        # The core maps its memory in retro_init (psxMemInit).
        frontend = (REPO / "main/pcsx_frontend.c").read_text()
        self.assertLess(frontend.index("pcsx_map_init();"), frontend.index("retro_init();"))


if __name__ == "__main__":
    unittest.main()
