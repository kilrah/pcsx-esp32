# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import importlib.util
from pathlib import Path
import unittest


REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("lf_check", REPO / "tools/lf-check.py")
lf_check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lf_check)

FRAGMENT = """# comment
[mapping:test]
archive: libpcsx.a
entries:
    gpulib_if:_Z5drawFv (noflash_text)
    unai_poly (noflash_text)
    sio:table (noflash_data)
    if ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY = y:
        sio:big (noflash_data)
    gpulib_if:_Z4spanv (noflash_text)

[mapping:other]
archive: libother.a
entries:
    if OTHER_FEATURE = y:
        other:hot (noflash_text)
"""

SECTIONS = [(".iram0.text", 0x4ff40000, 0x22000), (".dram0.data", 0x4ff62000, 0x5000),
            (".flash.text", 0x48000020, 0xd0000)]


class LfCheckTest(unittest.TestCase):
    def test_entries_follow_conditions(self):
        found = lf_check.entries(FRAGMENT, {"ESP_ALLOW_BSS_SEG_EXTERNAL_MEMORY"})
        self.assertEqual(found, [("gpulib_if", "_Z5drawFv", "noflash_text"), ("sio", "table", "noflash_data"),
                                 ("sio", "big", "noflash_data"), ("gpulib_if", "_Z4spanv", "noflash_text")])
        names = [s for _, s, _ in lf_check.entries(FRAGMENT, set())]
        self.assertNotIn("big", names)
        # the entry after the conditional block applies again
        self.assertIn("_Z4spanv", names)
        self.assertNotIn("hot", names)

    def test_placed(self):
        found = lf_check.entries(FRAGMENT, set())
        symbols = {"_Z5drawFv": 0x4ff40100, "table": 0x4ff62010, "_Z4spanv": 0x4ff41000}
        self.assertEqual(lf_check.problems(found, symbols, SECTIONS), [])

    def test_renamed_symbol(self):
        # a template rename leaves the old name matching nothing
        found = lf_check.entries(FRAGMENT, set())
        symbols = {"_Z5drawILb0EEvv": 0x48010000, "table": 0x4ff62010, "_Z4spanv": 0x4ff41000}
        bad = lf_check.problems(found, symbols, SECTIONS)
        self.assertEqual(len(bad), 1)
        self.assertIn("_Z5drawFv (noflash_text): no such symbol", bad[0])

    def test_symbol_in_flash(self):
        found = lf_check.entries(FRAGMENT, set())
        symbols = {"_Z5drawFv": 0x48010000, "table": 0x4ff40200, "_Z4spanv": 0x4ff41000}
        bad = lf_check.problems(found, symbols, SECTIONS)
        self.assertEqual(bad, ["gpulib_if:_Z5drawFv (noflash_text): at 48010000 in .flash.text",
                               "sio:table (noflash_data): at 4ff40200 in .iram0.text"])


if __name__ == "__main__":
    unittest.main()
