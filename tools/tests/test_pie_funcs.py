# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

"""tools/check_pie_funcs.py: the set of functions with PIE instructions must
match its list, since each one that runs in the emulator task clears the
GTE routines' q bit. Checked on small objects and raw dumps."""

from pathlib import Path
import glob
import os
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
CHECK = REPO / "tools/check_pie_funcs.py"


def tool(name):
    found = shutil.which(name)
    if found:
        return found
    root = os.environ.get("IDF_TOOLS_PATH", os.path.expanduser("~/.espressif"))
    paths = []
    for tools in (f"{root}/tools", root):
        paths += glob.glob(f"{tools}/riscv32-esp-elf/*/riscv32-esp-elf/bin/{name}")
    return sorted(paths)[-1] if paths else None


GCC = tool("riscv32-esp-elf-gcc")
OBJDUMP = tool("riscv32-esp-elf-objdump")
OBJCOPY = tool("riscv32-esp-elf-objcopy")
MARCH = "-march=rv32imafc_zicsr_zifencei_xesploop_xespv"
CODE = """\t.text
\t.globl pie_a
pie_a:
\tesp.zero.xacc
\tret
\t.globl plain
plain:
\taddi a0, a0, 1
\tret
"""


@unittest.skipUnless(GCC and OBJDUMP and OBJCOPY, "riscv32-esp-elf toolchain")
class PieFuncsTest(unittest.TestCase):
    def work(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        return Path(directory.name)

    def assemble(self, text):
        work = self.work()
        (work / "code.S").write_text(text)
        subprocess.run([GCC, MARCH, "-mabi=ilp32f", "-c", str(work / "code.S"), "-o",
                        str(work / "code.o")], check=True)
        return work / "code.o"

    def check(self, path, names=None, raw=None):
        command = [sys.executable, str(CHECK), "--objdump", OBJDUMP]
        if names is not None:
            listed = self.work() / "list.txt"
            listed.write_text("".join(n + "\n" for n in names))
            command += ["--list", str(listed)]
        if raw:
            command += ["--raw", raw]
        return subprocess.run(command + [str(path)], capture_output=True, text=True)

    def test_listed_functions_pass(self):
        result = self.check(self.assemble(CODE), ["pie_a"])
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_new_pie_function_fails(self):
        obj = self.assemble(CODE + "\t.globl pie_b\npie_b:\n\tesp.zero.q q4\n\tret\n")
        result = self.check(obj, ["pie_a"])
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("new PIE function: pie_b", result.stdout)

    def test_listed_function_without_pie_fails(self):
        result = self.check(self.assemble(CODE), ["pie_a", "plain"])
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("listed but no PIE: plain", result.stdout)

    def test_optional_function_may_be_missing(self):
        obj = self.assemble(CODE + "\t.globl pie_b\npie_b:\n\tesp.zero.q q4\n\tret\n")
        self.assertEqual(self.check(obj, ["pie_a", "pie_b?"]).returncode, 0)
        result = self.check(self.assemble(CODE), ["pie_a", "pie_b?"])
        self.assertEqual(result.returncode, 0, result.stdout)
        result = self.check(self.assemble(CODE), ["pie_c", "pie_a?"])
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("listed but no PIE: pie_c", result.stdout)

    def test_raw_dumps(self):
        obj = self.assemble(CODE)
        dump = obj.with_suffix(".bin")
        subprocess.run([OBJCOPY, "-O", "binary", "-j", ".text", str(obj), str(dump)], check=True)
        bad = self.check(dump, raw="4fc00000")
        self.assertEqual(bad.returncode, 1, bad.stdout)
        plain = self.assemble("\t.text\n\taddi a0, a0, 1\n\tret\n").with_suffix(".bin")
        subprocess.run([OBJCOPY, "-O", "binary", "-j", ".text", str(plain.with_suffix(".o")),
                        str(plain)], check=True)
        good = self.check(plain, raw="4fc00000")
        self.assertEqual(good.returncode, 0, good.stdout)


if __name__ == "__main__":
    unittest.main()
