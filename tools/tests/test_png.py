# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
MINIZ = REPO / "components/pcsx/core/deps/libchdr/deps/miniz-3.1.2"
PLATFORM = REPO / "components/pcsx_platform"
# As in the ROM build; the rest leaves out what the test does not use.
DEFINES = ["-DTDEFL_LESS_MEMORY=1", "-DMINIZ_NO_STDIO", "-DMINIZ_NO_ARCHIVE_APIS",
           "-DMINIZ_NO_TIME"]


class PngTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    @unittest.skipUnless((MINIZ / "miniz.c").exists(), "libchdr submodule required")
    def test_png(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            compiler = [shutil.which("cc"), "-std=gnu11", "-g", "-fsanitize=address,undefined",
                        "-I" + str(MINIZ), "-I" + str(PLATFORM / "include")]
            compiler += DEFINES
            build = subprocess.run(compiler + ["-c", str(MINIZ / "miniz.c"),
                                               "-o", str(root / "miniz.o")],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            binary = root / "png_test"
            build = subprocess.run(compiler + [
                "-Wall", "-Wextra", "-Werror", str(PLATFORM / "pcsx_png.c"),
                str(REPO / "tools/tests/png_test.c"), str(root / "miniz.o"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_preview(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "esp_err.h").write_text("#pragma once\ntypedef int esp_err_t;\n")
            binary = root / "preview_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-g", "-fsanitize=address,undefined",
                "-Wall", "-Wextra", "-Werror", "-I" + str(root), "-I" + str(PLATFORM / "include"),
                str(PLATFORM / "pcsx_preview.c"), str(REPO / "tools/tests/preview_test.c"),
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
