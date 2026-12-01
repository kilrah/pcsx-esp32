# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import itertools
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
        # on the P4; the port and the reference follow UNAI_GCOL_64. VRAM rows
        # of 1024 and 1056 halfwords.
        for gcol64, stride in itertools.product(("1", "0"), ([], ["-DPCSX_VRAM_STRIDE=1056"])):
            with self.subTest(gcol64=gcol64, stride=stride), \
                    tempfile.TemporaryDirectory() as directory:
                binary = Path(directory) / "unai_poly_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                    "-DUNAI_GCOL_64=" + gcol64, *stride,
                    "-I" + str(REPO / "components/pcsx/unai"),
                    str(REPO / "tools/tests/unai_poly_test.c"),
                    str(REPO / "components/pcsx/unai/unai_poly.c"), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_flat_blend_mutants(self):
        # The word blend of flat untextured spans: a carry or mask slip fails
        # the span comparison
        source = (REPO / "components/pcsx/unai/unai_poly.c").read_text()
        mutants = {
            "mode 0 lane mask": ("((d & 0x7bde7bde) + k) >> 1", "((d & 0x7bdf7bdf) + k) >> 1"),
            "mode 2 without clamp": ("\t\treturn (x - b) & (b - (b >> 5));\n",
                                     "\t\treturn x - b;\n"),
            "modes 1 and 3 without low bits": ("(x - ((d ^ k) & 0x04210421))", "(x - 0)"),
        }
        for name, (old, new) in mutants.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                self.assertEqual(source.count(old), 1, name)
                mutated = Path(directory) / "unai_poly.c"
                mutated.write_text(source.replace(old, new))
                binary = Path(directory) / "unai_poly_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-O1", "-DUNAI_GCOL_64=1",
                    "-I" + str(REPO / "components/pcsx/unai"),
                    str(REPO / "tools/tests/unai_poly_test.c"), str(mutated), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertNotEqual(result.returncode, 0, result.stdout)

    def test_gouraud_blend_mutants(self):
        # The blended 4 bpp Gouraud spans: a wrong pixel choice or mode fails
        # the span comparison
        source = (REPO / "components/pcsx/unai/unai_poly.c").read_text()
        mutants = {
            "every lit texel blended": ("\t\tif (bm >= 0 && (s & 0x8000)) \\\n",
                                        "\t\tif (bm >= 0) \\\n"),
            "mode 1 blend": ("o = blend(BLEND0, o, *dst);", "o = blend(1, o, *dst);"),
            "no upper clamp": ("uint32_t o = bm >= 0 ? clamp31(max0(r) >> 7) |",
                               "uint32_t o = bm >= 0 ? (max0(r) >> 7) |"),
        }
        for name, (old, new) in mutants.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                self.assertEqual(source.count(old), 1, name)
                mutated = Path(directory) / "unai_poly.c"
                mutated.write_text(source.replace(old, new))
                binary = Path(directory) / "unai_poly_test"
                build = subprocess.run([
                    shutil.which("cc"), "-std=gnu11", "-O1", "-DUNAI_GCOL_64=1",
                    "-I" + str(REPO / "components/pcsx/unai"),
                    str(REPO / "tools/tests/unai_poly_test.c"), str(mutated), "-o", str(binary),
                ], capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        timeout=120)
                self.assertNotEqual(result.returncode, 0, result.stdout)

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
                             "-I" + str(root), "-I" + str(REPO / "components/pcsx/unai"),
                             "-I" + str(REPO / "components/pcsx/pie")]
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
                "-I" + str(REPO / "components/pcsx/pie"),
                str(REPO / "tools/tests/unai_pie_overlap_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def run_model(self, root, logical, broken=0, defines=()):
        binary = root / "unai_pie_model"
        build = subprocess.run([
            shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
            "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-g", "-DPCSX_UNAI_PIE", "-DUNAI_GCOL_64=0", "-DLOGICAL=" + logical,
            "-DCFG_BROKEN=%d" % broken, *defines,
            "-I" + str(root), "-I" + str(REPO / "components/pcsx/unai"),
            "-I" + str(REPO / "components/pcsx/pie"),
            str(REPO / "tools/tests/unai_pie_model.c"), "-o", str(binary),
        ], capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_vector_gouraud_pass_model(self):
        # unai_poly_check() on host with a C model of unai_poly_esp_pie.S, with
        # arithmetic and logical right shifts, the boot and the long checks.
        for logical in ("0", "1"):
            for long_check in ("", "#define CONFIG_PCSX_UNAI_PIE_LONG_CHECK 1\n"):
                with self.subTest(logical=logical, long=bool(long_check)), \
                        tempfile.TemporaryDirectory() as directory:
                    root = Path(directory)
                    write_headers(root, long_check)
                    stdout = self.run_model(root, logical)
                    self.assertIn("vector", stdout)
                    self.assertIn("(passed)", stdout)
                    self.assertNotIn("failed", stdout)

    def test_vector_pass_check_with_gpu_approx(self):
        # GPU Approx set before the first span: the check draws with the exact
        # pass in every mode and passes; spans after it take the pair pass.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_headers(root)
            stdout = self.run_model(root, "0", defines=("-DPCSX_GPU_APPROX",))
            self.assertIn("PASS unai PIE model with GPU Approx", stdout)

    def test_vector_pass_cfg(self):
        # Passes that keep the caller's rounding mode or do not write CFG back
        # fail the check.
        for broken, log in ((1, "expected"), (2, "CFG changed")):
            with self.subTest(broken=broken), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                write_headers(root)
                stdout = self.run_model(root, "0", broken)
                self.assertIn(log, stdout)
                self.assertIn("(failed)", stdout)

    def run_fill(self, root, stride, mutant=None):
        # The renderer from a copy of gpu_unai/, so that mutants can edit it
        core = REPO / "components/pcsx/core"
        shutil.copytree(core / "plugins/gpu_unai", root / "plugins/gpu_unai")
        for name in ("plugins/gpulib", "frontend", "include"):
            (root / name).symlink_to(core / name)
        if mutant:
            path, old, new = mutant
            text = (root / path).read_text()
            self.assertEqual(text.count(old), 1, old)
            (root / path).write_text(text.replace(old, new))
        defines = ["-DPCSX_UNAI_FAST_FILL", "-DUSE_GPULIB=1", "-DGPU_UNAI", "-DGPU_UNAI_NO_OLD"]
        if stride:
            defines.append("-DPCSX_VRAM_STRIDE=%d" % stride)
        sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
        binary = root / "unai_fill_test"
        steps = [
            # The renderer shifts negative values (E5 offsets): ASan only
            [shutil.which("c++"), "-std=gnu++17", "-O1", "-w", "-fsanitize=address", "-g",
             *defines,
             "-I" + str(core / "include"), "-I" + str(REPO / "components/pcsx/unai"),
             "-I" + str(core / "deps/libretro-common/include"), "-c",
             str(root / "plugins/gpu_unai/gpulib_if.cpp"), "-o", str(root / "renderer.o")],
            [shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-parameter", "-O1", *sanitize, *defines,
             "-I" + str(core / "plugins/gpulib"), "-I" + str(REPO / "components/pcsx/unai"),
             "-c", str(REPO / "tools/tests/unai_fill_test.c"), "-o", str(root / "test.o")],
            [shutil.which("c++"), *sanitize, str(root / "renderer.o"), str(root / "test.o"),
             "-o", str(binary)],
        ]
        for step in steps:
            build = subprocess.run(step, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
        return subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)

    def run_renderer(self, root, test, stride, mutant=None, fast=True, extra=()):
        # The renderer and the port spans from copies, so that mutants can
        # edit them; fast=False draws polygons with the core loops only;
        # extra: more defines for every object
        core = REPO / "components/pcsx/core"
        shutil.copytree(core / "plugins/gpu_unai", root / "plugins/gpu_unai")
        shutil.copytree(REPO / "components/pcsx/unai", root / "unai")
        for name in ("plugins/gpulib", "frontend", "include"):
            (root / name).symlink_to(core / name)
        if mutant:
            path, old, new = mutant
            text = (root / path).read_text()
            self.assertEqual(text.count(old), 1, old)
            (root / path).write_text(text.replace(old, new))
        defines = ["-DUSE_GPULIB=1", "-DGPU_UNAI", "-DGPU_UNAI_NO_OLD",
                   "-DPCSX_UNAI_FAST_SPRITES"]
        if fast:
            defines.append("-DPCSX_UNAI_FAST_POLYS")
        if stride != 1024:
            defines.append("-DPCSX_VRAM_STRIDE=%d" % stride)
        defines += list(extra)
        sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
        unai = root / "unai"
        objects, steps = [], [
            # The renderer shifts negative values (E5 offsets): ASan only
            [shutil.which("c++"), "-std=gnu++17", "-O1", "-w", "-fsanitize=address", "-g",
             *defines, "-I" + str(core / "include"), "-I" + str(unai),
             "-I" + str(core / "deps/libretro-common/include"), "-c",
             str(root / "plugins/gpu_unai/gpulib_if.cpp"), "-o", str(root / "renderer.o")]]
        for name in ("unai_poly.c", "unai_sprite.c"):
            objects.append(root / (name + ".o"))
            steps.append([shutil.which("cc"), "-std=gnu11", "-O1", *sanitize, *defines,
                          "-I" + str(unai), "-c", str(unai / name), "-o", str(objects[-1])])
        steps.append([shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                      "-Wno-unused-parameter", "-O1", *sanitize, *defines,
                      "-I" + str(core / "plugins/gpulib"), "-I" + str(core / "frontend"),
                      "-I" + str(unai), "-c",
                      str(REPO / "tools/tests" / (test + ".c")), "-o", str(root / "test.o")])
        binary = root / test
        steps.append([shutil.which("c++"), *sanitize, str(root / "renderer.o"),
                      *map(str, objects), str(root / "test.o"), "-o", str(binary)])
        for step in steps:
            build = subprocess.run(step, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
        return subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_approx_flat(self):
        # GPU Approx Flat: Gouraud polygons with near vertex colors take the
        # flat path of their own case with the mean color (equal to the mean
        # colors drawn exactly where that is the same path); others, raw
        # textures and the limit off unchanged
        for fast in (True, False):
            with self.subTest(fast=fast), tempfile.TemporaryDirectory() as directory:
                run = self.run_renderer(Path(directory), "unai_flat_test", 1024, fast=fast,
                                        extra=("-DPCSX_GPU_APPROX",))
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("unai_flat ", run.stdout)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_approx_flat_mutants(self):
        # the spread test and the mean must matter
        mutants = {
            "no spread test": ("    if (hi[ch] - lo[ch] >= limit)\n      return false;", "    (void)limit;"),
            "first color": ("(sum[0] / nv) | (sum[1] / nv) << 8 |\n      (sum[2] / nv) << 16",
                            "(le32_to_u32(w[0]) & 0xffffff)"),
            "limit direction": ("    if (hi[ch] - lo[ch] >= limit)", "    if (hi[ch] - lo[ch] < limit)"),
            "quad 4th vertex": ("APPROX_FLAT(3, 4)", "APPROX_FLAT(3, 3)"),
            "untextured quad 4th vertex": ("APPROX_FLAT(2, 4)", "APPROX_FLAT(2, 3)"),
        }
        for name, (old, new) in mutants.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                run = self.run_renderer(Path(directory), "unai_flat_test", 1024,
                                        ("plugins/gpu_unai/gpulib_if.cpp", old, new),
                                        extra=("-DPCSX_GPU_APPROX",))
                self.assertNotEqual(run.returncode, 0, name)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_reads_past_row_end_match_unpadded(self):
        # Texels and CLUT entries near and past column 1023: 4, 8 and 15 bpp,
        # sprites and polygons, texture windows, sprites over their own texels.
        runs = []
        for stride in (1024, 1056):
            with tempfile.TemporaryDirectory() as directory:
                runs.append(self.run_renderer(Path(directory), "unai_edge_test", stride))
        for run in runs:
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("unai_edge ", run.stdout)
        self.assertEqual(runs[0].stdout, runs[1].stdout)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_reads_past_row_end_mutants(self):
        # Without the logical spans, padded reads past column 1023 take the pad.
        mutants = {
            "polygons keep their span": ("plugins/gpu_unai/gpu_inner.h",
                "\t\t\treturn gpuPolySpanLogical;\n", "\t\t\treturn driver;\n"),
            "sprites keep their span": ("plugins/gpu_unai/gpu_inner.h",
                "\t\t\treturn gpuSpriteDriverLogical;\n", "\t\t\treturn driver;\n"),
            "CLUT not checked": ("plugins/gpu_unai/gpu_inner.h",
                "(tmode == 2 || gpu_unai.clut_x + (tmode ? 256 : 16) <= 1024)", "true"),
        }
        with tempfile.TemporaryDirectory() as directory:
            reference = self.run_renderer(Path(directory), "unai_edge_test", 1024).stdout
        for name, mutant in mutants.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                run = self.run_renderer(Path(directory), "unai_edge_test", 1056, mutant)
                self.assertTrue(run.returncode != 0 or run.stdout != reference, name)

    def run_rows(self, stride, mutant=None, fast=True):
        with tempfile.TemporaryDirectory() as directory:
            run = self.run_renderer(Path(directory), "unai_rows_test", stride, mutant, fast)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("unai rows hash", run.stdout)
        return run.stdout

    def run_ilace(self, stride, mutant=None, fast=True, extra=()):
        with tempfile.TemporaryDirectory() as directory:
            run = self.run_renderer(Path(directory), "unai_ilace_test", stride, mutant, fast, extra)
        return run

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_ilace_no_stores_on_skipped_rows(self):
        # Bob and weave with the core loops: no store of the renderer's C++
        # paths (polygons, tiles, sprites, lines, fills) on a skipped row
        run = self.run_ilace(1024, fast=False, extra=("-DUNAI_STORE_HOOK",))
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("ILACE ORACLE OK", run.stdout)
        self.assertRegex(run.stdout, r"store hook: [1-9][0-9]* stores of filtered draws, 0 on skipped rows")
        # lines that store a skipped pixel and put it back fail
        mutant = ("plugins/gpu_unai/gpu_raster_line.h",
                  "\t\tif ((ilace_line_row(pDst) ^ gpu_unai.inn.ilace_phase) & 1)\n\t\t\tpDst += incr / 2;\n",
                  "\t\tif ((ilace_line_row(pDst) ^ gpu_unai.inn.ilace_phase) & 1) {\n\t\t\tle16_t old = *pDst;\n"
                  "\t\t\tilace_line_driver(pDst, data, incr, 1);\n\t\t\t*pDst = old;\n\t\t\tpDst += incr / 2;\n\t\t}\n")
        run = self.run_ilace(1024, mutant=mutant, fast=False, extra=("-DUNAI_STORE_HOOK",))
        self.assertNotEqual(run.returncode, 0, run.stdout)
        self.assertNotRegex(run.stdout, r"0 on skipped rows")

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_ilace_field_filter(self):
        # Bob and weave: kept rows as progressive, skipped rows untouched,
        # feedback sprites as a sequential reference, the reported field;
        # the same VRAM with and without the fast paths, unpadded and padded.
        hashes = []
        for fast, stride in ((False, 1024), (True, 1024), (True, 1056)):
            with self.subTest(fast=fast, stride=stride):
                run = self.run_ilace(stride, fast=fast)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("ILACE ORACLE OK", run.stdout)
                hashes.append([l for l in run.stdout.splitlines() if l.startswith("unai ilace hash")])
        self.assertEqual(hashes[0], hashes[1])
        self.assertEqual(hashes[0], hashes[2])

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_ilace_field_filter_mutants(self):
        mutants = {
            "sprite rows": ("plugins/gpu_unai/gpu_raster_sprite.h",
                            "\t\tgpu_unai.inn.y0 = y0 + p;\n\t\tgpu_unai.inn.y1 = y1 + p;\n", ""),
            "tile rows": ("plugins/gpu_unai/gpu_raster_sprite.h",
                          "\t\t\tgpu_unai.inn.y0 = y0 + 1;\n\t\t\tgpu_unai.inn.y1 = y1 + 1;\n", ""),
            "polygon rows": ("plugins/gpu_unai/gpu_raster_polygon.h", "\t\t\t\tif ((ya^lp)&li) continue;\n\t\t\t\tif ((ya&pi)==pif) continue;\n\n\t\t\t\txa = FixedCeilToInt(x3);  xb",
                             "\t\t\t\tif (ya&li) continue;\n\t\t\t\tif ((ya&pi)==pif) continue;\n\n\t\t\t\txa = FixedCeilToInt(x3);  xb"),
            "line rows": ("plugins/gpu_unai/gpu_raster_line.h",
                          "\t\tif ((ilace_line_row(pDst) ^ gpu_unai.inn.ilace_phase) & 1) {", "\t\tif (0) {"),
            "Gouraud line steps": ("plugins/gpu_unai/gpu_raster_line.h", "\t\t\tgc->r += gc->r_incr;\n", ""),
            "flat line rows": ("plugins/gpu_unai/gpu_raster_line.h",
                               "\t\tif ((ilace_line_row(pDst) ^ gpu_unai.inn.ilace_phase) & 1)\n\t\t\tpDst += incr / 2;\n\t\telse {",
                               "\t\tif (0)\n\t\t\tpDst += incr / 2;\n\t\telse {"),
            "fill rows": ("plugins/gpu_unai/gpu_raster_image.h", "\t\tconst int m = IL && gpu_unai.ilace.lines,", "\t\tconst int m = 0,"),
            "phase": ("plugins/gpu_unai/gpulib_if.cpp", "p = (gpu_unai.ilace.src_y ^ gpu_unai.ilace.d ^ 1) & 1;",
                      "p = (gpu_unai.ilace.src_y ^ gpu_unai.ilace.d) & 1;"),
            "weave bit 10": ("plugins/gpu_unai/gpulib_if.cpp", "|| !(gpu_unai.GPU_GP1 & 0x400)", "|| 1"),
            "field of a masked command": ("plugins/gpu_unai/gpu_unai.h",
                                          "\t\tgpu_unai.ilace.last = gpu_unai.inn.ilace_phase;\n", "\t\t;\n"),
            "field of an empty command": ("plugins/gpu_unai/gpu_raster_sprite.h",
                                          "void gpuDrawT(PtrUnion packet, const PT gpuTileDriver, s32 *w_out, s32 *h_out)\n{\n",
                                          "void gpuDrawT(PtrUnion packet, const PT gpuTileDriver, s32 *w_out, s32 *h_out)\n{\n"
                                          "\tif (IL)\n\t\tilace_mark();\n"),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name):
                run = self.run_ilace(1024, mutant=mutant)
                self.assertNotEqual(run.returncode, 0, run.stdout)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_port_rows_match_core_loops(self):
        # Textured polygons: the port rows and the interlace row steps draw
        # what the core loops draw, in unpadded and padded VRAM.
        reference = self.run_rows(1024, fast=False)
        for fast, stride in ((False, 1056), (True, 1024), (True, 1056)):
            with self.subTest(fast=fast, stride=stride):
                self.assertEqual(self.run_rows(stride, fast=fast), reference)

    def run_program(self, test, stride=1024, mutant=None, fast=True, extra=()):
        with tempfile.TemporaryDirectory() as directory:
            run = self.run_renderer(Path(directory), test, stride, mutant, fast, extra)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("hash=", run.stdout)
        return run.stdout

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_flat_blend_matches_core(self):
        # Flat blended spans through the renderer as the core loop, with and
        # without the accurate blending option (mode 0 then stays in the core)
        for extra in ((), ("-DGPU_UNAI_USE_ACCURATE_BLENDING",)):
            with self.subTest(extra=extra):
                self.assertEqual(self.run_program("unai_flat_blend_test", extra=extra),
                                 self.run_program("unai_flat_blend_test", fast=False, extra=extra))
        extra = ("-DGPU_UNAI_USE_ACCURATE_BLENDING",)
        mutant = ("unai/unai_poly.h", "#define UNAI_POLY_BLEND0 0", "#define UNAI_POLY_BLEND0 1")
        self.assertNotEqual(self.run_program("unai_flat_blend_test", mutant=mutant, extra=extra),
                            self.run_program("unai_flat_blend_test", fast=False, extra=extra))

    def run_pairs(self, stride=(), mutant=None):
        with tempfile.TemporaryDirectory() as directory:
            unai = Path(directory) / "unai"
            shutil.copytree(REPO / "components/pcsx/unai", unai)
            if mutant:
                text = (unai / "unai_poly.c").read_text()
                self.assertEqual(text.count(mutant[0]), 1, mutant[0])
                (unai / "unai_poly.c").write_text(text.replace(*mutant))
            binary = Path(directory) / "unai_g8_pairs_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-DPCSX_GPU_APPROX", *stride, "-I" + str(unai),
                str(REPO / "tools/tests/unai_g8_pairs_test.c"), str(unai / "unai_poly.c"),
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            return subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)

    def test_8bpp_lit_pairs(self):
        # GPU Approx: flat-lit 8 bpp rows take one texel per pixel pair where
        # the texel step allows, each pixel with its own dither
        for stride in ((), ("-DPCSX_VRAM_STRIDE=1056",)):
            with self.subTest(stride=stride):
                run = self.run_pairs(stride)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("PASS", run.stdout)
        mutants = {
            "pairs stepped by one pixel": (
                "LIT8P_PAIR(p, s_); \\\n\tdst += 2; u += 2 * u_inc; v += 2 * v_inc;",
                "LIT8P_PAIR(p, s_); \\\n\tdst += 2; u += u_inc; v += v_inc;"),
            "texel step ignored": ("int pairs = pair_step && (pair_step == -1 ||",
                                   "int pairs = pair_step && (1 ||"),
            "second pixel with the first dither": (
                "b = ((key[i] & 7) - 4) * 16;", "b = ((key[i] >> 3) - 4) * 16;"),
            "pairs at x & 3 of 2 with the first pair": (
                "\t\tq0 = pt[1];\n\t\tq1 = pt[0];\n", ""),
            "mask bit of the second pixel dropped": ("((s) & 0x8000) * 0x10001u)",
                                                     "((s) & 0x8000))"),
            "dither pairs of the first row for all": ("const int16_t *dl = dither[yi];",
                                                      "const int16_t *dl = dither[y & 3];"),
            "pairs of the first two pixels only": ("b = lit8_pair(dl[2], dl[3]);",
                                                   "b = lit8_pair(dl[0], dl[1]);"),
            "tables kept over a change of form": (
                "if (lit8.bgr != ~0u || lit8.pbgr != bgr) {", "if (lit8.pbgr != bgr) {"),
            "rows per dither value kept over the pairs": ("\t\t\tlit8.bgr = ~0u;\n", ""),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name):
                self.assertNotEqual(self.run_pairs(mutant=mutant).returncode, 0)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_8bpp_lit_rows(self):
        # Flat-lit 8 bpp rows as the core loop: a quad over its CLUT row,
        # small and large halves with new lights
        for stride in (1024, 1056):
            with self.subTest(stride=stride):
                self.assertEqual(self.run_program("unai_g8_rows_test", stride),
                                 self.run_program("unai_g8_rows_test", stride, fast=False))
        reference = self.run_program("unai_g8_rows_test", fast=False)
        mutants = {
            "dither rows": ("unai/unai_poly.c", "int32_t acc = (d - 4) * 16;",
                            "int32_t acc = (d - 4) * 8;"),
            "tables kept over a new light": ("unai/unai_poly.c", "\t\t\tlit8.valid = 0;\n", ""),
            "dither rows of the first row for all": ("unai/unai_poly.c",
                "const int16_t *dl = dither[(y + i * (int32_t)step) & 3];",
                "const int16_t *dl = dither[y & 3];"),
            "component fields": ("unai/unai_poly.c", "(uint16_t)(clamp5(acc >> 7) << (c * 5));",
                                 "(uint16_t)(clamp5(acc >> 7) << (c * 4));"),
            "mask bit dropped": ("unai/unai_poly.c", "(p)[64 + (((s) >> 10) & 31)] | ((s) & 0x8000))",
                                 "(p)[64 + (((s) >> 10) & 31)])"),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name):
                self.assertNotEqual(self.run_program("unai_g8_rows_test", mutant=mutant), reference)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_blended_rows_after_clut_write(self):
        # A half in the core loop that writes the CLUT: the blended rows after
        # it check their table again
        for stride in (1024, 1056):
            with self.subTest(stride=stride):
                self.assertEqual(self.run_program("unai_lb_clut_test", stride),
                                 self.run_program("unai_lb_clut_test", stride, fast=False))
        mutant = ("plugins/gpu_unai/gpu_raster_polygon.h",
                  "\t\t\t\t\tunai_poly_checked = 0;\n\t\t\t\t}\n\t\t\t}", "\t\t\t\t}\n\t\t\t}")
        self.assertNotEqual(self.run_program("unai_lb_clut_test", mutant=mutant),
                            self.run_program("unai_lb_clut_test", fast=False))

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_blended_rows_modes(self):
        # Blending modes 0 and 2 through the rows as the core loop, with and
        # without the accurate blending option
        for extra in ((), ("-DGPU_UNAI_USE_ACCURATE_BLENDING",)):
            with self.subTest(extra=extra):
                self.assertEqual(self.run_program("unai_lb_blend_test", extra=extra),
                                 self.run_program("unai_lb_blend_test", fast=False, extra=extra))
        reference = self.run_program("unai_lb_blend_test", fast=False)
        mutants = {
            "blending modes 0 and 2 swapped": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "gpuPolySpanFn<0x223> ? 0 :", "gpuPolySpanFn<0x223> ? 2 :"),
            "blending mode 2 without clamp": ("unai/unai_poly.c",
                "((diff - borrows) & (borrows - (borrows >> 5)))", "(diff - borrows)"),
            "mode 0 rows with accurate blending": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "#ifndef GPU_UNAI_USE_ACCURATE_BLENDING\n\t\t\t\tgpuPolySpanDriver == gpuPolySpanFn<0x223>",
                "#if 1\n\t\t\t\tgpuPolySpanDriver == gpuPolySpanFn<0x223>"),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name):
                extra = ("-DGPU_UNAI_USE_ACCURATE_BLENDING",) if "accurate" in name else ()
                self.assertNotEqual(
                    self.run_program("unai_lb_blend_test", mutant=mutant, extra=extra),
                    self.run_program("unai_lb_blend_test", fast=False, extra=extra)
                    if extra else reference)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_port_rows_accurate_blending(self):
        # With GPU_UNAI_USE_ACCURATE_BLENDING the port leaves blending mode 0
        # to the core loop: random polygons draw as the core loops draw them
        extra = ("-DGPU_UNAI_USE_ACCURATE_BLENDING",)

        def rows(fast, mutant=None):
            with tempfile.TemporaryDirectory() as directory:
                run = self.run_renderer(Path(directory), "unai_rows_test", 1024, mutant, fast,
                                        extra)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            return run.stdout
        reference = rows(False)
        self.assertEqual(rows(True), reference)
        mutant = ("unai/unai_poly.h", "#define UNAI_POLY_BLEND0 0", "#define UNAI_POLY_BLEND0 1")
        self.assertNotEqual(rows(True, mutant), reference)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_port_rows_mutants(self):
        mutants = {
            "u rounding": ("unai/unai_poly.c", "\t\tu += 512;\n", "\t\tu += 511;\n"),
            "no clip at xmin": ("unai/unai_poly.c", "\t\tif (xmin > xa) {", "\t\tif (0) {"),
            "first kept row": ("unai/unai_poly.c", "\twhile ((y ^ phase) & r->skip) {",
                               "\twhile (0) {"),
            "rows for interlace masks over 1": ("unai/unai_poly.c",
                "\tif (r->skip > 1)\n\t\treturn 0;\n", ""),
            "row steps not scaled": ("unai/unai_poly.c", "\tdu3 *= step;\n", ""),
            "rows over their CLUT": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "} else if ((crow < ya || crow >= ya + loop1) &&", "} else if ("),
            "blended rows over their CLUT": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "\t\t\t\tif (crow < ya || crow >= ya + loop1) {\n\t\t\t\t\tif (unai_poly_4bpp_lb_rows(",
                "\t\t\t\tif (1) {\n\t\t\t\t\tif (unai_poly_4bpp_lb_rows("),
            "blending modes swapped": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "PolySpanPort<0x22b> ? 1 :", "PolySpanPort<0x22b> ? 3 :"),
            "blending modes 0 and 2 swapped": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "gpuPolySpanFn<0x223> ? 0 :", "gpuPolySpanFn<0x223> ? 2 :"),
            "blending mode 2 without clamp": ("unai/unai_poly.c",
                "((diff - borrows) & (borrows - (borrows >> 5)))", "(diff - borrows)"),
            "Gouraud odd first row": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "\t\t\t\tif ((ya ^ lp) & 1) {", "\t\t\t\tif (0) {"),
            "Gouraud steps not scaled": ("plugins/gpu_unai/gpu_raster_polygon.h",
                "sg3 = dg3 * rstep", "sg3 = dg3"),
        }
        reference = self.run_rows(1024, fast=False)
        for name, mutant in mutants.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                run = self.run_renderer(Path(directory), "unai_rows_test", 1056, mutant)
                self.assertTrue(run.returncode != 0 or run.stdout != reference, name)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_fill_hook_matches_cpu_loops(self):
        # Tiles and clears through the board fill hook, with and without
        # padded VRAM rows.
        for stride in (None, 1056):
            with self.subTest(stride=stride), tempfile.TemporaryDirectory() as directory:
                result = self.run_fill(Path(directory), stride)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("unai_fill ok", result.stdout)

    @unittest.skipUnless(shutil.which("c++"), "Host C++ compiler required")
    def test_fill_hook_mutants(self):
        # Fill arguments from the memory row instead of the logical VRAM
        mutants = {
            "tile x from the memory offset": ("plugins/gpu_unai/gpu_inner.h",
                "pDst - gpu_unai.vram - FRAME_OFFSET(0, inn.y0)",
                "(pDst - gpu_unai.vram) & 1023"),
            "clear width to the memory row": ("plugins/gpu_unai/gpu_raster_image.h",
                "if (w0 > 1024) w0 = 1024;", "if (w0 > FRAME_WIDTH) w0 = FRAME_WIDTH;"),
            "odd field tile on its own row": ("plugins/gpu_unai/gpu_inner.h",
                "y -= 2;", "y -= 1;"),
            "odd field tile one stride over": ("plugins/gpu_unai/gpu_inner.h",
                "x += FRAME_OFFSET(0, 2);", "x += FRAME_OFFSET(0, 1);"),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                result = self.run_fill(Path(directory), 1056, mutant)
                self.assertNotEqual(result.returncode, 0, name + ": " + result.stdout)
                self.assertIn("FAIL", result.stdout)


if __name__ == "__main__":
    unittest.main()
