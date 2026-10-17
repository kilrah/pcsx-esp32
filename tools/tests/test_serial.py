# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class SerialTest(unittest.TestCase):
    def test_parser_and_buttons(self):
        for flags in (["-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                      ["-O2"]):
            with self.subTest(flags=flags), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "esp_timer.h").write_text(
                    "#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n")
                binary = root / "serial_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-g", *flags, "-I" + str(root),
                    "-I" + str(REPO / "components/pcsx_platform/include"),
                    str(REPO / "tools/tests/serial_test.c"),
                    str(REPO / "components/pcsx_platform/pcsx_serial.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
