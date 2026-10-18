# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
DFSOUND = REPO / "components/pcsx/core/plugins/dfsound"


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class SpuReverbTest(unittest.TestCase):
    def test_tap_windows(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "spu_reverb_test"
            # The existing mixer left-shifts negative samples.
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-Werror", "-Wno-unused-function",
                "-Wno-unused-variable", "-Wno-unused-but-set-variable",
                "-fsanitize=address,undefined", "-fno-sanitize=shift-base",
                "-fno-sanitize-recover=all", "-g", "-I" + str(DFSOUND),
                "-I" + str(REPO / "components/pcsx/core/include"),
                str(REPO / "tools/tests/spu_reverb_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
