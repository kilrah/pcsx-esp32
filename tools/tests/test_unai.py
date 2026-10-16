# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class UnaiTest(unittest.TestCase):
    def test_sprite_spans_match_renderer(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "unai_sprite_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-I" + str(REPO / "components/pcsx/unai"),
                str(REPO / "tools/tests/unai_sprite_test.c"),
                str(REPO / "components/pcsx/unai/unai_sprite.c"),
                # The function as of 6b448837, renamed, for direct comparison
                str(REPO / "tools/tests/unai_sprite_old_build.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_polygon_spans_match_renderer(self):
        # gcol_t adds as one 64-bit value on 64-bit hosts and as 32-bit halves
        # on the P4; the port and the reference follow UNAI_GCOL_64.
        for gcol64 in ("1", "0"):
            with self.subTest(gcol64=gcol64), tempfile.TemporaryDirectory() as directory:
                binary = Path(directory) / "unai_poly_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                    "-DUNAI_GCOL_64=" + gcol64,
                    "-I" + str(REPO / "components/pcsx/unai"),
                    str(REPO / "tools/tests/unai_poly_test.c"),
                    str(REPO / "components/pcsx/unai/unai_poly.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
