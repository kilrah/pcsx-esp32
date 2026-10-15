# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]


class CoreTimeTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_timing_boundaries(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "esp_err.h").write_text("typedef int esp_err_t;\n")
            (root / "sdkconfig.h").write_text("#define CONFIG_PCSX_PROFILE_SPLIT 1\n")
            (root / "esp_cpu.h").write_text(
                "extern unsigned mock_cycle;\n"
                "static inline unsigned esp_cpu_get_cycle_count(void) "
                "{ return mock_cycle; }\n")
            (root / "esp_clk_tree.h").write_text(
                "#include <stdint.h>\n"
                "#define SOC_MOD_CLK_CPU 0\n"
                "#define ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED 0\n"
                "static inline int esp_clk_tree_src_get_freq_hz(int a, int b, "
                "uint32_t *hz) { *hz = 400000000; return 0; }\n")
            binary = root / "core_time_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-g",
                "-I" + str(root), "-I" + str(REPO / "main"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                "-I" + str(REPO / "components/pcsx/core/frontend"),
                "-isystem", str(REPO / "components/pcsx/core/libpcsxcore"),
                "-isystem", str(REPO / "components/pcsx/core/include"),
                str(REPO / "tools/tests/core_time_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
