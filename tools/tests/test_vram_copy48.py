# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
GPULIB = REPO / "components/pcsx/core/plugins/gpulib"
HOOK = "  else if (l == 24 && !(((uintptr_t)vram | (uintptr_t)mem) & 15))\n"

# Each must make the host check fail.
MUTANTS = {
    "no alignment guard": (HOOK, "  else if (l == 24)\n"),
    "dst alignment only": (HOOK, "  else if (l == 24 && !((uintptr_t)vram & 15))\n"),
    "4-byte alignment": (HOOK, "  else if (l == 24 && !(((uintptr_t)vram | (uintptr_t)mem) & 3))\n"),
    "size 23": (HOOK, HOOK.replace("l == 24", "l == 23")),
    "size 25": (HOOK, HOOK.replace("l == 24", "l == 25")),
    "size at least 24": (HOOK, HOOK.replace("l == 24", "l >= 24")),
    "before the read": ("  if (unlikely(is_read))\n", "  if (l == 24 && !(((uintptr_t)vram | "
                        "(uintptr_t)mem) & 15) && !r6)\n    vram_copy48_esp_pie(vram, mem);\n"
                        "  else if (unlikely(is_read))\n"),
    "before the mask": ("  else if (unlikely(r6))\n", "  else if (l == 24 && !(((uintptr_t)vram | "
                        "(uintptr_t)mem) & 15))\n    vram_copy48_esp_pie(vram, mem);\n"
                        "  else if (unlikely(r6))\n"),
}


def cpy_mask():
    """gpulib's cpy_mask() from gpu.c"""
    text = (GPULIB / "gpu.c").read_text()
    start = text.index("void cpy_mask(")
    return text[start:text.index("\n}\n", start) + 3]


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class VramCopy48Test(unittest.TestCase):
    def build_run(self, root, header, sanitizer):
        # gpu.h includes ../../include/compiler_features.h
        (root / "plugins/gpulib").mkdir(parents=True, exist_ok=True)
        (root / "include").mkdir(exist_ok=True)
        (root / "plugins/gpulib/gpu.h").write_text(header)
        shutil.copy(REPO / "components/pcsx/core/include/compiler_features.h", root / "include")
        (root / "cpy_mask.inc").write_text(cpy_mask())
        flags = (["-fsanitize=" + sanitizer, "-fno-sanitize-recover=all"] if sanitizer
                 else ["-O2"])
        binary = root / "vram_copy48_test"
        build = subprocess.run([
            shutil.which("cc"), "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
            "-DPCSX_VRAM_COPY48", "-g", *flags, "-I" + str(root / "plugins/gpulib"), "-I" + str(root),
            "-I" + str(REPO / "components/pcsx/vram"),
            str(REPO / "tools/tests/vram_copy48_test.c"), "-o", str(binary)],
            capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr)
        return subprocess.run([str(binary)], capture_output=True, text=True)

    def test_do_vram_line(self):
        header = (GPULIB / "gpu.h").read_text()
        self.assertIn(HOOK, header)
        for sanitizer in ("address,undefined", None):
            with self.subTest(sanitizer=sanitizer), tempfile.TemporaryDirectory() as directory:
                run = self.build_run(Path(directory), header, sanitizer)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("vram_copy48 ok: 13824 cases, 3 fast", run.stdout)

    def test_mutants(self):
        header = (GPULIB / "gpu.h").read_text()
        for name, (old, new) in MUTANTS.items():
            with self.subTest(mutant=name), tempfile.TemporaryDirectory() as directory:
                self.assertEqual(header.count(old), 1, name)
                run = self.build_run(Path(directory), header.replace(old, new), None)
                self.assertNotEqual(run.returncode, 0, name + ": " + run.stdout)

    def run_lines(self, root, header, stride):
        (root / "plugins/gpulib").mkdir(parents=True, exist_ok=True)
        (root / "include").mkdir(exist_ok=True)
        (root / "plugins/gpulib/gpu.h").write_text(header)
        shutil.copy(REPO / "components/pcsx/core/include/compiler_features.h", root / "include")
        (root / "cpy_mask.inc").write_text(cpy_mask())
        binary = root / ("vram_line_test_%d" % stride)
        build = subprocess.run([
            shutil.which("cc"), "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
            "-DPCSX_VRAM_COPY48", "-DPCSX_VRAM_STRIDE=%d" % stride, "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(root / "plugins/gpulib"), "-I" + str(root),
            "-I" + str(REPO / "components/pcsx/vram"),
            str(REPO / "tools/tests/vram_line_test.c"), "-o", str(binary)],
            capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr)
        return subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)

    def test_padded_rows_match_unpadded(self):
        # Lines past column 1023 go on in the next row in both layouts.
        header = (GPULIB / "gpu.h").read_text()
        with tempfile.TemporaryDirectory() as directory:
            runs = [self.run_lines(Path(directory), header, stride) for stride in (1024, 1056)]
        for run in runs:
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("vram_line ", run.stdout)
        self.assertEqual(runs[0].stdout, runs[1].stdout)

    def test_padded_rows_without_next_row(self):
        # Without the port's split, padded lines write the pad columns.
        header = (GPULIB / "gpu.h").read_text()
        old = "  if (unlikely(x + l > 1024)) {\n"
        self.assertEqual(header.count(old), 1)
        with tempfile.TemporaryDirectory() as directory:
            run = self.run_lines(Path(directory), header.replace(old, "  if (0) {\n"), 1056)
        self.assertNotEqual(run.returncode, 0, run.stdout)
        self.assertIn("pad changed", run.stdout)

    def test_hook_only_in_p4_build(self):
        """The hook is compiled only with PCSX_VRAM_COPY48, which only the P4
        board build (not ESP-EMU) defines."""
        cmake = (REPO / "components/pcsx/CMakeLists.txt").read_text()
        block = cmake[cmake.index('if(NOT "$ENV{PCSX_BOARD}" STREQUAL "espemu")'):]
        depth = 0
        for match in re.finditer(r"^\s*(if|endif)\(", block, re.M):
            depth += 1 if match.group(1) == "if" else -1
            if depth == 0:
                block = block[:match.start()]
                break
        self.assertIn("PCSX_VRAM_COPY48", block)
        self.assertIn("vram/vram_copy48_esp_pie.S", block)
        self.assertEqual(len(re.findall(r"PCSX_VRAM_COPY48", cmake)), 1)


if __name__ == "__main__":
    unittest.main()
