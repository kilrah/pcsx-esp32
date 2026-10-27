# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

"""components/p4_shared/bgr555_rgb565.bsasm against to_rgb565() of
components/pcsx/cspace/cspace_rgb565.c, for every 16-bit value in both
halves of a word: as its set lines read, and as IDF's bsasm.py assembles it
when IDF_PATH is set."""

import json
import os
from pathlib import Path
import random
import re
import sys
import unittest


REPO = Path(__file__).resolve().parents[2]
PROGRAM = REPO / "components/p4_shared/bgr555_rgb565.bsasm"


def to_rgb565(word):
    return ((word & 0x001f001f) << 11 | (word & 0x03e003e0) << 1
            | (word >> 10 & 0x001f001f)) & 0xffffffff


def source_routing(text):
    """Output bit -> input bit from the "set a..b c..d" lines."""
    mux = {}
    for a, b, c, d in re.findall(r"set (\d+)\.\.(\d+) (\d+)\.\.(\d+)", text):
        a, b, c, d = map(int, (a, b, c, d))
        assert b - a == d - c, (a, b, c, d)
        for i in range(b - a + 1):
            mux[a + i] = c + i
    return mux


def assembled_routing(text, idf):
    sys.path.insert(0, os.path.join(idf, "tools"))
    import bsasm
    cfg = json.loads((Path(idf) / "components/esp_driver_bitscrambler/bsasm_targets/"
                      "esp32p4.json").read_text())
    insts, meta, lut = bsasm.bsasm_assemble(bsasm.bsasm_parse(text), cfg)
    assert len(insts) == 1 and not lut, (len(insts), lut)
    assert insts[0]["read"] == 32 and insts[0]["write"] == 32, insts[0]
    assert meta["prefetch"] == 1 and meta["eof_on"] == 1, meta
    low = bsasm.parse_input({}, "l", {"lut_width_bits": 8})["input"]
    mux = {}
    for bit in range(32):
        m = insts[0]["mux"].get(bit)
        sel = m["muxsel"] if m else low
        assert sel < 32 or sel == low, (bit, sel)
        if sel < 32:
            mux[bit] = sel
    return mux


def mismatch(mux):
    """The first word that the routing converts unlike to_rgb565(), or None."""
    rng = random.Random(1)
    for v in range(65536):
        for word in (v, v << 16, v | rng.getrandbits(16) << 16, rng.getrandbits(16) | v << 16):
            out = sum((word >> s & 1) << b for b, s in mux.items())
            if out != to_rgb565(word):
                return word
    return None


class BitScramblerTest(unittest.TestCase):
    def test_program_routes_as_the_cpu_convert(self):
        text = PROGRAM.read_text()
        self.assertIsNone(mismatch(source_routing(text)))
        bad = text.replace("set 6..10 5..9", "set 5..9 5..9")
        self.assertIsNotNone(mismatch(source_routing(bad)))

    @unittest.skipUnless(os.environ.get("IDF_PATH"), "IDF_PATH required")
    def test_assembled_program_routes_as_the_cpu_convert(self):
        self.assertIsNone(mismatch(assembled_routing(PROGRAM.read_text(),
                                                     os.environ["IDF_PATH"])))


if __name__ == "__main__":
    unittest.main()
