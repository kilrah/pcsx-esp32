# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
# ESP-IDF headers for the host builds of the vector pass model
PIE_HEADERS = {
    "esp_cpu.h": "#include <stdint.h>\nstatic inline uint32_t "
        "esp_cpu_get_cycle_count(void) { static uint32_t c; return c += 7; }\n",
    "esp_attr.h": "#define EXT_RAM_BSS_ATTR\n",
    "esp_timer.h": "#include <stdint.h>\n"
        "static inline int64_t esp_timer_get_time(void) { return 0; }\n",
    "esp_log.h": "#include <stdio.h>\n"
        "#define ESP_LOGI(tag, fmt, ...) printf(fmt \"\\n\", ##__VA_ARGS__)\n"
        "#define ESP_LOGE ESP_LOGI\n",
}


def write_headers(root, sdkconfig=""):
    for name, text in dict(PIE_HEADERS, **{"sdkconfig.h": sdkconfig}).items():
        (root / name).write_text("#pragma once\n" + text)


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

    def test_polygon_spans_match_renderer_with_vector_pass(self):
        # The renderer comparison with the C model of unai_poly_esp_pie.S in
        # use: spans over their CLUT or texels, texture windows, transparent
        # texels, both gcol widths, arithmetic and logical right shifts.
        for gcol64 in ("1", "0"):
            for logical in ("0", "1"):
                with self.subTest(gcol64=gcol64, logical=logical), \
                        tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    write_headers(root)
                    flags = [shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                             "-O1", "-fsanitize=address,undefined",
                             "-fno-sanitize-recover=all", "-g", "-DPCSX_UNAI_PIE",
                             "-DUNAI_GCOL_64=" + gcol64, "-DLOGICAL=" + logical,
                             "-I" + str(root), "-I" + str(REPO / "components/pcsx/unai")]
                    model = root / "model.o"
                    build = subprocess.run(flags + [
                        "-Dmain=model_main", "-c", str(REPO / "tools/tests/unai_pie_model.c"),
                        "-o", str(model)], capture_output=True, text=True)
                    self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                    binary = root / "unai_poly_test"
                    build = subprocess.run(flags + [
                        str(REPO / "tools/tests/unai_poly_test.c"), str(model),
                        "-o", str(binary)], capture_output=True, text=True)
                    self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                    result = subprocess.run([str(binary)], capture_output=True, text=True,
                                            timeout=300)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("vector", result.stdout)
                    self.assertNotIn("failed", result.stdout)

    def test_vector_pass_over_its_sources(self):
        # Spans whose destination is their CLUT or texels stay in C.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_headers(root)
            binary = root / "unai_pie_overlap_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-DPCSX_UNAI_PIE", "-DUNAI_GCOL_64=0", "-I" + str(root),
                "-I" + str(REPO / "components/pcsx/unai"), "-I" + str(REPO / "tools/tests"),
                str(REPO / "tools/tests/unai_pie_overlap_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_vector_gouraud_pass_model(self):
        # unai_poly_check() on host with a C model of unai_poly_esp_pie.S, with
        # arithmetic and logical right shifts, the boot and the long checks.
        for logical in ("0", "1"):
            for long_check in ("", "#define CONFIG_PCSX_UNAI_PIE_LONG_CHECK 1\n"):
                with self.subTest(logical=logical, long=bool(long_check)), \
                        tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    write_headers(root, long_check)
                    binary = root / "unai_pie_model"
                    build = subprocess.run([
                        shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-g", "-DPCSX_UNAI_PIE", "-DUNAI_GCOL_64=0", "-DLOGICAL=" + logical,
                        "-I" + str(root), "-I" + str(REPO / "components/pcsx/unai"),
                        str(REPO / "tools/tests/unai_pie_model.c"), "-o", str(binary),
                    ], capture_output=True, text=True)
                    self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                    result = subprocess.run([str(binary)], capture_output=True, text=True,
                                            timeout=300)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("vector", result.stdout)
                    self.assertIn("(passed)", result.stdout)
                    self.assertNotIn("failed", result.stdout)


if __name__ == "__main__":
    unittest.main()
