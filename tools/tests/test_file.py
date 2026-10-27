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
    "esp_heap_caps.h": "#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 0\n"
        "void *heap_caps_malloc(size_t size, unsigned caps);\n",
    "esp_rom_crc.h": "#include <stdint.h>\n"
        "uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t size);\n",
}


class FileTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_file_commands(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sd = root / "sd card"
            sd.mkdir()
            for name, text in HEADERS.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "file_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                f'-DP4_FILE_ROOT="{sd}"', "-I" + str(root),
                "-I" + str(REPO / "boards/p4_nano"), "-I" + str(REPO / "components/p4_shared"),
                "-I" + str(REPO / "components/p4_shared/include"),
                "-I" + str(REPO / "components/p4_shared/include"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/file_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
