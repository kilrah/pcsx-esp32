#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that every symbol a linker fragment places in internal RAM is there.

A fragment entry "object:symbol (noflash_text)" matches nothing when the
symbol is renamed (a C++ template, a static rename): the linker then leaves
the function in flash text without a message. For each such entry of the
given .lf files this tool needs the symbol in the ELF and its address in an
internal RAM section (.iram0.* for noflash_text, .dram0.* for noflash_data).
Entries inside "if NAME = y:" apply only when CONFIG_NAME is set in the
given sdkconfig.h. Whole-object entries ("object (noflash_text)") are not
checked. Exit 0 when all are placed, 1 otherwise."""

import argparse
import re
import subprocess
import sys
from pathlib import Path

ENTRY = re.compile(r"^\s*([A-Za-z0-9_]+):([A-Za-z0-9_.$]+)\s+\((noflash_text|noflash_data|noflash)\)\s*$")
CONDITION = re.compile(r"^(\s*)if\s+([A-Z0-9_]+)\s*=\s*y\s*:\s*$")
SECTIONS = {"noflash_text": (".iram0.",), "noflash_data": (".dram0.",), "noflash": (".iram0.", ".dram0.")}


def entries(text, config):
    """(object, symbol, scheme) of the fragment's symbol entries that apply."""
    found, blocks = [], []
    for line in text.splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        indent = len(line) - len(line.lstrip())
        # a line at or left of an "if" ends its block
        while blocks and indent <= blocks[-1][0]:
            blocks.pop()
        m = CONDITION.match(line)
        if m:
            blocks.append((len(m[1]), m[2] in config))
            continue
        m = ENTRY.match(line)
        if m and all(on for _, on in blocks):
            found.append((m[1], m[2], m[3]))
    return found


def problems(found, symbols, sections):
    """Entries whose symbol is missing or outside the sections of its scheme."""
    bad = []
    for obj, sym, scheme in found:
        if sym not in symbols:
            bad.append(f"{obj}:{sym} ({scheme}): no such symbol")
            continue
        addr = symbols[sym]
        where = next((name for name, start, size in sections if start <= addr < start + size), None)
        if not where or not where.startswith(SECTIONS[scheme]):
            bad.append(f"{obj}:{sym} ({scheme}): at {addr:08x} in {where or 'no section'}")
    return bad


def config_names(path):
    names = set()
    for line in Path(path).read_text().splitlines():
        m = re.match(r"#define CONFIG_([A-Z0-9_]+) 1\s*$", line)
        if m:
            names.add(m[1])
    return names


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("elf")
    parser.add_argument("sdkconfig_h")
    parser.add_argument("fragments", nargs="+")
    parser.add_argument("--nm", default="riscv32-esp-elf-nm")
    parser.add_argument("--objdump", default="riscv32-esp-elf-objdump")
    args = parser.parse_args()
    config = config_names(args.sdkconfig_h)
    found = [e for f in args.fragments for e in entries(Path(f).read_text(), config)]
    symbols = {}
    for line in subprocess.run([args.nm, args.elf], capture_output=True, text=True, check=True).stdout.splitlines():
        f = line.split()
        if len(f) == 3:
            symbols.setdefault(f[2], int(f[0], 16))
    sections = []
    for line in subprocess.run([args.objdump, "-h", args.elf], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        f = line.split()
        if len(f) >= 6 and f[0].isdigit():
            sections.append((f[1], int(f[3], 16), int(f[2], 16)))
    bad = problems(found, symbols, sections)
    for b in bad:
        print(b)
    print(f"lf-check: {len(found)} entries, {len(bad)} not placed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
