# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
IMAGES = (
    "pcsx_esp32.bin",
    "bootloader/bootloader.bin",
    "partition_table/partition-table.bin",
)


class RunEspemuTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        root = Path(self.directory.name)
        self.build = root / "build with spaces"
        self.build.mkdir()
        self.firmware = self.build / "merged-binary.bin"
        for name in (*IMAGES, "merged-binary.bin"):
            image = self.build / name
            image.parent.mkdir(exist_ok=True)
            image.write_bytes(b"firmware")
            os.utime(image, (100, 100))
        emulator = root / "esp-emu"
        emulator.write_text("#!/bin/sh\nprintf '%s\\n' \"$@\"\n")
        emulator.chmod(0o755)
        self.env = dict(os.environ, PCSX_BUILD_DIR=str(self.build),
                        PATH=str(root) + os.pathsep + os.environ.get("PATH", ""))

    def run_script(self):
        return subprocess.run(
            ["sh", str(REPO / "tools/run-espemu.sh"), "--trace", "trace with spaces.json"],
            env=self.env, capture_output=True, text=True,
        )

    def assert_rejected(self, result):
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertIn('idf.py -B "%s" build merge-bin' % self.build, result.stderr)

    def test_current_firmware_preserves_arguments(self):
        for timestamp in (100, 101):
            with self.subTest(timestamp=timestamp):
                os.utime(self.firmware, (timestamp, timestamp))
                result = self.run_script()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.splitlines(), [
                    "--chip", "esp32p4", "--firmware", str(self.firmware),
                    "--psram-size", "32M", "--net", "user",
                    "--trace", "trace with spaces.json",
                ])

    def test_newer_input_requires_merge(self):
        for name in IMAGES:
            with self.subTest(image=name):
                image = self.build / name
                os.utime(image, (101, 101))
                self.assert_rejected(self.run_script())
                os.utime(image, (100, 100))

    def test_missing_image_requires_build(self):
        for name in (*IMAGES, "merged-binary.bin"):
            with self.subTest(image=name):
                image = self.build / name
                image.unlink()
                self.assert_rejected(self.run_script())
                image.write_bytes(b"firmware")
                os.utime(image, (100, 100))


if __name__ == "__main__":
    unittest.main()
