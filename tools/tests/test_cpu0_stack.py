# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

"""main/cpu0_stack.S: the emulator task's stack block. Assembles it with the
ESP RISC-V toolchain and checks the layout of cpu0_stack.h.
tools/check_sp_writes.py rejects writes to sp from an upper part (lui,
auipc); it runs on the block, on a mutant, and on raw dumps."""

from pathlib import Path
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / "main/cpu0_stack.S"
CHECK = REPO / "tools/check_sp_writes.py"
ENTRY = "\tla\tt0, cpu0_stack + CPU0_C_TOP\n\tmv\tsp, t0\n"


def tool(name):
    found = shutil.which(name)
    if found:
        return found
    # IDF_TOOLS_PATH is the install root (tools/ below it); some installs set
    # it to the tools directory itself
    root = os.environ.get("IDF_TOOLS_PATH", os.path.expanduser("~/.espressif"))
    paths = []
    for tools in (f"{root}/tools", root):
        paths += glob.glob(f"{tools}/riscv32-esp-elf/*/riscv32-esp-elf/bin/{name}")
    return sorted(paths)[-1] if paths else None


GCC = tool("riscv32-esp-elf-gcc")
OBJDUMP = tool("riscv32-esp-elf-objdump")
OBJCOPY = tool("riscv32-esp-elf-objcopy")
NM = tool("riscv32-esp-elf-nm")


@unittest.skipUnless(GCC and OBJDUMP and OBJCOPY and NM, "riscv32-esp-elf toolchain")
class Cpu0StackTest(unittest.TestCase):
    def assemble(self, text, rv32rec=True):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        work = Path(directory.name)
        (work / "sdkconfig.h").write_text(f"#define CONFIG_PCSX_RV32REC {int(rv32rec)}\n")
        source = work / "cpu0_stack.S"
        source.write_text(text)
        obj = work / "cpu0_stack.o"
        subprocess.run([GCC, "-march=rv32imac_zicsr", "-mabi=ilp32", "-c", "-I", str(work),
                        "-I", str(REPO / "main"), str(source), "-o", str(obj)], check=True)
        return obj

    def check(self, obj, raw=None):
        command = [sys.executable, str(CHECK), "--objdump", OBJDUMP]
        if raw:
            command += ["--raw", raw]
        return subprocess.run(command + [str(obj)], capture_output=True, text=True)

    def raw_dump(self, text):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        work = Path(directory.name)
        source = work / "code.S"
        source.write_text(text)
        subprocess.run([GCC, "-march=rv32imac_zicsr", "-mabi=ilp32", "-c", str(source), "-o",
                        str(work / "code.o")], check=True)
        dump = work / "code.bin"
        subprocess.run([OBJCOPY, "-O", "binary", "-j", ".text", str(work / "code.o"), str(dump)],
                       check=True)
        return dump

    def symbols(self, obj):
        out = subprocess.run([NM, "-S", str(obj)], capture_output=True, text=True,
                             check=True).stdout
        return {m.group(4): (int(m.group(1), 16), int(m.group(2) or "0", 16))
                for m in re.finditer(r"^([0-9a-f]+) (?:([0-9a-f]+) )?(\w) (\S+)$", out, re.M)}

    def constants(self):
        text = (REPO / "main/cpu0_stack.h").read_text()
        raw = dict(re.findall(r"^#define (CPU0_\w+) (.+)$", text, re.M))
        values = {}
        for name in ("CPU0_ISR_GAP", "CPU0_SLOTS", "CPU0_REGS", "CPU0_TOP"):
            values[name] = int(raw[name])
        values["CPU0_C_STACK"] = 64 * 1024
        return values

    def test_no_upper_part_sp_writes(self):
        result = self.check(self.assemble(SOURCE.read_text()))
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_split_sp_write_is_caught(self):
        text = SOURCE.read_text()
        self.assertIn(ENTRY, text)
        result = self.check(self.assemble(text.replace(ENTRY, "\tla\tsp, cpu0_stack + CPU0_C_TOP\n")))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("cpu0_stack_entry", result.stdout)

    def test_raw_dumps(self):
        bad = self.check(self.raw_dump("lui sp, 0x481e1\naddi sp, sp, 0x7c0\nnop\n"), "40000000")
        self.assertEqual(bad.returncode, 1, bad.stdout)
        good = self.check(self.raw_dump("lui ra, 0x481e1\naddi sp, ra, 0x7c0\n"), "40000000")
        self.assertEqual(good.returncode, 0, good.stdout)
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        empty = Path(directory.name) / "empty.bin"
        empty.write_bytes(b"")
        self.assertEqual(self.check(empty, "40000000").returncode, 1)

    def test_layout(self):
        c = self.constants()
        sym = self.symbols(self.assemble(SOURCE.read_text()))
        base = sym["cpu0_stack"][0]
        slots = c["CPU0_C_STACK"] + c["CPU0_ISR_GAP"]
        self.assertEqual(sym["cpu0_jit_slots"][0] - base, slots)
        self.assertEqual(sym["psxRegs"][0] - base, slots + c["CPU0_SLOTS"])
        self.assertEqual(sym["cpu0_stack"][1], slots + c["CPU0_SLOTS"] + c["CPU0_REGS"] + c["CPU0_TOP"])
        for name in ("cpu0_jit_slots", "psxRegs"):
            self.assertEqual((sym[name][0] - base) % 16, 0, name)
        # an interrupt frame (128 bytes) and an exception frame (160) fit the gap
        self.assertGreaterEqual(c["CPU0_ISR_GAP"], 160)

    def test_no_psxregs_without_recompiler(self):
        sym = self.symbols(self.assemble(SOURCE.read_text(), rv32rec=False))
        self.assertNotIn("psxRegs", sym)
        self.assertIn("cpu0_stack", sym)


if __name__ == "__main__":
    unittest.main()
