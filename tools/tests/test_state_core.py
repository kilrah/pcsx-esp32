# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import importlib.util
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CORE = REPO / "components/pcsx/core"
RECHECK = ("main/pcsx_state.c loads without a copy of the running state. Recheck that "
           "LoadState() and retro_unserialize() still fail only before they restore the "
           "core, then update tools/tests/state_core_test.c and this test.")

# (file, first marker, end marker): the sections state_core_test.c includes
SECTIONS = (
    ("libpcsxcore/misc.c", "static const char PcsxHeader", "int SaveState("),
    ("frontend/libretro.c", "size_t retro_serialize_size(void)", "bool retro_serialize(void *"),
    ("libpcsxcore/misc.c", "int LoadState(", "int CheckState("),
    ("frontend/libretro.c", "bool retro_unserialize(const void *", "/* cheats */"),
)
# state_stream_core_test.c: saves too
STREAM_SECTIONS = (
    ("libpcsxcore/misc.c", "static const char PcsxHeader", "int SaveState("),
    ("libpcsxcore/misc.c", "int SaveState(", "int LoadState("),
    ("libpcsxcore/misc.c", "int LoadState(", "int CheckState("),
    ("frontend/libretro.c", "size_t retro_serialize_size(void)", "bool retro_serialize(void *"),
    ("frontend/libretro.c", "bool retro_serialize(void *",
     "static bool disk_set_image_index(unsigned int index);"),
    ("frontend/libretro.c", "bool retro_unserialize(const void *", "/* cheats */"),
)


def extract(path, first, end):
    text = (CORE / path).read_text(errors="replace")
    start = text.find(first)
    stop = text.find(end, start + 1) if start >= 0 else -1
    if start < 0 or stop < 0:
        raise LookupError(f"{path}: '{first}' ... '{end}' not found")
    return text[start:stop]


class StateCoreTest(unittest.TestCase):
    def test_restore_ends_in_success(self):
        # Check exits and result assignments in the restore section.
        try:
            load = extract("libpcsxcore/misc.c", "int LoadState(", "int CheckState(")
        except LookupError as error:
            self.fail(f"{error}. {RECHECK}")
        start = load.find("oldhle = Config.HLE;")
        self.assertGreaterEqual(start, 0, f"LoadState(): restore start not found. {RECHECK}")
        restore = load[start:]
        self.assertIsNone(re.search(r"\bgoto\b", restore),
                          f"LoadState(): goto in the restore. {RECHECK}")
        self.assertEqual(len(re.findall(r"\breturn\b", restore)), 1,
                         f"LoadState(): return in the restore. {RECHECK}")
        self.assertRegex(restore, r"\breturn\s+result\s*;",
                         f"LoadState(): no final return of result. {RECHECK}")
        self.assertEqual(re.findall(r"\bresult\s*([-+*/%&|^<>]*=)(?!=)\s*([^;]*);", restore),
                         [("=", "0")], f"LoadState(): result set in the restore. {RECHECK}")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_rejected_state_keeps_the_core(self):
        try:
            code = "".join(extract(*section) for section in SECTIONS)
        except LookupError as error:
            self.fail(f"{error}. {RECHECK}")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "core_state.inc").write_text(code)
            binary = root / "state_core_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-DHAVE_LIBRETRO", "-I" + str(root),
                "-I" + str(CORE / "libpcsxcore"), "-I" + str(CORE / "include"),
                "-I" + str(CORE / "frontend"), "-I" + str(CORE / "deps/libretro-common/include"),
                str(REPO / "tools/tests/state_core_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, f"{build.stdout}{build.stderr}\n{RECHECK}")
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, f"{result.stdout}{result.stderr}\n{RECHECK}")

    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_stream_with_the_core(self):
        try:
            code = "".join(extract(*section) for section in STREAM_SECTIONS)
        except LookupError as error:
            self.fail(f"{error}. {RECHECK}")
        spec = importlib.util.spec_from_file_location("test_state", REPO / "tools/tests/test_state.py")
        state = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(state)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in state.HEADERS.items():
                if name != "libretro.h":
                    (root / name).parent.mkdir(parents=True, exist_ok=True)
                    (root / name).write_text("#pragma once\n" + text)
            (root / "core_state.inc").write_text(code)
            # psxcommon.h declares struct PcsxSaveFuncs (test_state.py checks they match).
            source = (REPO / "main/pcsx_state.c").read_text()
            source, n = re.subn(r"struct PcsxSaveFuncs\s*\{[^}]*\};", "", source)
            self.assertEqual(n, 1)
            (root / "pcsx_state.inc").write_text(source)
            binary = root / "state_stream_core_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
                "-Wno-unused-variable", "-ftrivial-auto-var-init=pattern",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-DHAVE_LIBRETRO", "-I" + str(root), "-I" + str(REPO / "main"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                "-I" + str(CORE / "libpcsxcore"), "-I" + str(CORE / "include"),
                "-I" + str(CORE / "frontend"), "-I" + str(CORE / "deps/libretro-common/include"),
                str(REPO / "tools/tests/state_stream_core_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, f"{build.stdout}{build.stderr}\n{RECHECK}")
            files = root / "files"
            files.mkdir()
            result = subprocess.run([str(binary), str(files)], capture_output=True, text=True,
                                    timeout=60)
            self.assertEqual(result.returncode, 0, f"{result.stdout}{result.stderr}\n{RECHECK}")


if __name__ == "__main__":
    unittest.main()
