# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
MDEC = REPO / "components/pcsx/core/libpcsxcore/mdec.c"


def core_functions():
    """Return the RGB conversion of mdec.c with the defines it uses."""
    text = MDEC.read_text()
    defines = [line for line in text.splitlines()
               if re.match(r"#define\s+(DSIZE2?|SCALER?|MDEC0_STP)\b", line)]
    start = text.index("// full scale (JPEG)")
    end = text.index("void mdecInit(void)")
    return "\n".join(defines) + "\n" + text[start:end]


class MdecRgb24Test(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_rgb24(self):
        # CFG_BROKEN: kernels that keep the caller's rounding mode or do not
        # write CFG back; the check fails.
        for sanitizer, broken, log in (("address,undefined", 0, "PIE check passed"),
                                       (None, 0, "PIE check passed"),
                                       ("address,undefined", 1, "expected"),
                                       ("address,undefined", 2, "block 1: CFG changed"),
                                       ("address,undefined", 3, "at 128: CFG changed")):
            with self.subTest(sanitizer=sanitizer, broken=broken), \
                    tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "mdec_core.inc").write_text(core_functions())
                binary = root / "mdec_rgb24_test"
                flags = (["-fsanitize=" + sanitizer, "-fno-sanitize-recover=all"]
                         if sanitizer else ["-O2"])
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-fwrapv", "-DPCSX_MDEC_RGB24", "-g", *flags,
                    "-DCFG_BROKEN=%d" % broken,
                    "-I" + str(root), "-I" + str(REPO / "components/pcsx/mdec"),
                    "-I" + str(REPO / "components/pcsx/pie"),
                    str(REPO / "tools/tests/mdec_rgb24_test.c"),
                    str(REPO / "components/pcsx/mdec/mdec_rgb24.c"),
                    "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(log, result.stdout)


if __name__ == "__main__":
    unittest.main()
