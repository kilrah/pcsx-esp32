#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Group PC samples from a board log by core part and function."""

import argparse
import bisect
import re
import sys
from collections import Counter
from pathlib import Path

# Source files of the pcsx component by part. Some names exist twice (core
# and plugin spu.c, gpu.c); both copies belong to the same part.
PCSX_PARTS = {
    "gte": ("gte.c", "gte_nf.c", "gte_divider.c", "rv32rec_gte.c"),
    "gpu": ("gpu.c", "gpulib_if.cpp", "prim.c", "gpu_async.c", "unai_sprite.c",
            "vram_copy48_esp_pie.S"),
    "vout": ("vout_pl.c", "cspace.c", "cspace_rgb565.c", "cspace_rgb565_esp_pie.S"),
    "spu": ("spu.c", "dma.c", "registers.c", "out.c", "freeze.c", "nullsnd.c"),
    "mdec": ("mdec.c", "mdec_rgb24.c", "mdec_rgb24_esp_pie.S", "mdec_run.c", "mdec_split.c"),
    "cd": ("cdrom.c", "cdrom-async.c", "cdriso.c", "decode_xa.c", "miniz.c", "ppf.c"),
    "hw": ("psxhw.c", "psxmem.c", "psxdma.c", "sio.c", "pad.c"),
    "rcnt": ("psxcounters.c",),
    "events": ("psxevents.c", "r3000a.c"),
    "bios": ("psxbios.c",),
    "interp": ("psxinterpreter.c",),
    "rec": ("rv32rec.c", "rv32rec_gen.c", "rv32rec_decode.c", "rv32rec_esp.c", "emu_if.c"),
    "frontend": ("libretro.c", "main.c", "plugin.c", "plugins.c", "misc.c", "cheat.c",
                 "database.c", "psxcommon.c"),
}
PCSX_FILES = {name: part for part, names in PCSX_PARTS.items() for name in names}
LIBC = {"libesp_libc.a", "libc.a", "libm.a", "libgcc.a", "libstdc++.a"}
IDLE = {"esp_cpu_wait_for_intr", "prvIdleTask", "esp_vApplicationIdleHook",
        "vApplicationIdleHook"}
ROM = (0x4fc00000, 0x4fd00000)

SECTION = re.compile(r"^ (\.\S+)(?:\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*))?$")
PLACED = re.compile(r"^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$")
SYMBOL = re.compile(r"^\s+0x([0-9a-f]+)\s+([A-Za-z_.$][\w.$]*)$")
OBJECT = re.compile(r"(?:^|/)([^/(]+\.a)\(([^)]+)\)$")
ANSI = re.compile(r"\x1b\[[0-9;]*m")
HEADER = re.compile(r"pcsx_profile: (?P<tag>(?:\S+ )?)PC cpu(?P<cpu>\d) period_us=(?P<period>\d+) "
                    r"samples=(?P<samples>\d+) generated=(?P<generated>\d+) "
                    r"zero=(?P<zero>\d+) lost=(?P<lost>\d+) pcs=(?P<pcs>\d+)")
PAIRS = re.compile(r"pcsx_profile: (?P<tag>(?:\S+ )?)PCS cpu(?P<cpu>\d)(?P<pairs>(?: [0-9a-f]{8}:\d+)+)")


class Map:
    """Code ranges of a GNU ld map file with their objects and symbols."""

    def __init__(self, text):
        sections = []
        pending = None
        for line in text.splitlines():
            if line.startswith(" *") or line.startswith("*"):
                pending = None
                continue
            match = SECTION.match(line)
            if match:
                pending = None
                if match.group(2):
                    self._add(sections, match.group(1), match.group(2), match.group(3),
                              match.group(4))
                else:
                    pending = match.group(1)
                continue
            if pending:
                match = PLACED.match(line)
                if match:
                    self._add(sections, pending, *match.groups())
                pending = None
                continue
            match = SYMBOL.match(line)
            if match and sections:
                address = int(match.group(1), 16)
                start, end, _, _, symbols = sections[-1]
                if start <= address < end:
                    symbols.append((address, match.group(2)))
        sections.sort()
        self.sections = sections
        self.starts = [s[0] for s in sections]

    @staticmethod
    def _add(sections, name, address, size, source):
        start, size = int(address, 16), int(size, 16)
        # Code only: .text, .text.f, .iram1.N, .exception_vectors.text and so on
        code = name.startswith(".iram") or "text" in name.split(".")
        if start and size and code:
            sections.append((start, start + size, name, source.strip(), []))

    def lookup(self, pc):
        """Return (function, object, function start) for pc, or Nones."""
        i = bisect.bisect_right(self.starts, pc) - 1
        if i < 0:
            return None, None, None
        start, end, name, source, symbols = self.sections[i]
        if pc >= end:
            return None, None, None
        # .text.f.constprop.0 is f.constprop.0; other sections keep their name.
        function = name[len(".text."):] if name.startswith(".text.") else f"{name}@{start:x}"
        address = start
        for symbol_address, symbol in symbols:
            if symbol_address <= pc:
                function, address = symbol, symbol_address
        return function, source, address


def part_of(pc, function, source):
    """Return the part name for a sampled PC."""
    if source is None:
        return "rom" if ROM[0] <= pc < ROM[1] else "unknown"
    if function in IDLE:
        return "idle"
    match = OBJECT.search(source)
    archive, member = match.groups() if match else ("", source)
    member = member.rsplit(".obj", 1)[0].rsplit(".o", 1)[0]
    if archive == "libpcsx.a":
        return PCSX_FILES.get(member, "pcsx")
    if archive == "libmain.a":
        return "vout" if member == "pcsx_vout.c" else "frontend"
    if archive == "libpcsx_platform.a":
        return "frontend"
    if archive in LIBC:
        return "libc"
    return "system"


def parse_log(lines):
    """Return {(tag, cpu): {"header": dict, "pcs": Counter}} in log order."""
    runs = {}
    for line in lines:
        line = ANSI.sub("", line)
        match = HEADER.search(line)
        if match:
            key = (match.group("tag").strip(), int(match.group("cpu")))
            runs[key] = {"header": {k: int(v) for k, v in match.groupdict().items()
                                    if k not in ("tag", "cpu")},
                         "pcs": Counter()}
            continue
        match = PAIRS.search(line)
        if match:
            key = (match.group("tag").strip(), int(match.group("cpu")))
            if key in runs:
                for pair in match.group("pairs").split():
                    pc, count = pair.split(":")
                    runs[key]["pcs"][int(pc, 16)] += int(count)
    return runs


def summarize(run, code_map):
    """Return part counts, and function counts keyed by object and start."""
    parts = Counter()
    functions = Counter()
    labels = {}
    header = run["header"]
    if header["generated"]:
        parts["generated"] += header["generated"]
    for pc, count in run["pcs"].items():
        function, source, address = code_map.lookup(pc)
        part = part_of(pc, function, source)
        parts[part] += count
        if source is None:
            key = (None, pc)
            labels[key] = (f"0x{pc:08x}", part)
        else:
            key = (source, address)
            match = OBJECT.search(source)
            member = match.group(2) if match else source.rsplit("/", 1)[-1]
            labels[key] = (f"{function} [{member}]", part)
        functions[key] += count
    return parts, functions, labels


def report(runs, code_map, top, out):
    for (tag, cpu), run in runs.items():
        header = run["header"]
        total = header["samples"]
        parts, functions, labels = summarize(run, code_map)
        listed = sum(run["pcs"].values())
        print(f"{tag or 'range'} cpu{cpu}: {total} samples every {header['period']} us",
              file=out)
        notes = []
        if header["zero"]:
            notes.append(f"{header['zero']} without a PC record")
        if header["lost"]:
            notes.append(f"{header['lost']} not stored (no free slot within the probe "
                         "limit); function shares are biased toward PCs stored early")
        if listed + header["generated"] + header["zero"] + header["lost"] != total:
            notes.append("the log is incomplete")
        if notes:
            print("  note: " + ", ".join(notes), file=out)
        if not total:
            continue
        print("  part        samples   share", file=out)
        for part, count in parts.most_common():
            print(f"  {part:<10} {count:8d} {100.0 * count / total:6.1f}%", file=out)
        print("  function                                            part        share",
              file=out)
        for key, count in functions.most_common(top):
            name, part = labels[key]
            print(f"  {name[:50]:<50}  {part:<10} {100.0 * count / total:5.1f}%", file=out)
        print(file=out)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="console log with PC and PCS lines")
    parser.add_argument("map", type=Path, help="linker map of the same build, such as "
                        "build-p4/pcsx_esp32.map")
    parser.add_argument("--top", type=int, default=25, help="functions to list (default 25)")
    args = parser.parse_args(argv)
    runs = parse_log(args.log.read_text(errors="replace").splitlines())
    if not runs:
        print("No PC samples in the log", file=sys.stderr)
        return 1
    report(runs, Map(args.map.read_text(errors="replace")), args.top, sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
