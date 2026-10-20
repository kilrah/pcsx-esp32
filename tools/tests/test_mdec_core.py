# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from test_mdec_run import HEADERS


REPO = Path(__file__).resolve().parents[2]
CORE = REPO / "components/pcsx/core"

SPLIT = "#define CONFIG_PCSX_MDEC_RUN_SPLIT 1\n#define CONFIG_PCSX_MDEC_SPLIT_MIN 4\n"
SPLIT_DEFINES = ["-DPCSX_MDEC_RUN", "-DPCSX_MDEC_SPLIT"]
WORKER = "#define CONFIG_PCSX_MDEC_SPLIT_CORE %d\n"

# Name: (mdec.c defines, sdkconfig.h, sanitizer)
VARIANTS = {
    "direct": ([], "#define CONFIG_PCSX_MDEC_RUN_CALLER 1\n", "address"),
    "caller": (["-DPCSX_MDEC_RUN"], "#define CONFIG_PCSX_MDEC_RUN_CALLER 1\n", "address"),
    "cpu1": (["-DPCSX_MDEC_RUN"], "#define CONFIG_PCSX_MDEC_RUN_CPU1 1\n", "address"),
    "cpu1-thread": (["-DPCSX_MDEC_RUN"], "#define CONFIG_PCSX_MDEC_RUN_CPU1 1\n", "thread"),
    # Caller on CPU0, worker on CPU1
    "split": (SPLIT_DEFINES, SPLIT + WORKER % 1, "address,undefined"),
    "split-thread": (SPLIT_DEFINES, SPLIT + WORKER % 1, "thread"),
    # Caller on CPU1, worker on CPU0
    "split-w0": (SPLIT_DEFINES + ["-DCALLER_CORE=1"], SPLIT + WORKER % 0, "address,undefined"),
    # Small start table: the size fallback
    "split-max": (SPLIT_DEFINES + ["-DMDEC_SPLIT_MAX=7"], SPLIT + WORKER % 1, "address"),
    # The caller on the worker's core: the core fallback only
    "split-same1": (SPLIT_DEFINES + ["-DCALLER_CORE=1"], SPLIT + WORKER % 1, "address"),
    "split-same0": (SPLIT_DEFINES, SPLIT + WORKER % 0, "address"),
}

REASONS = ("done", "small", "core", "align", "size", "scan", "overlap")


class MdecCoreTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
    def test_placements_match(self):
        results = {name: self.run_variant(*variant) for name, variant in VARIANTS.items()}
        reference = results["direct"][0]
        for name, (output, _) in results.items():
            self.assertEqual(output, reference, name)
        # The results per case do not depend on timing or on the cores.
        table = self.cases(results["split"][1])
        for name in ("split-thread", "split-w0"):
            self.assertEqual(self.cases(results[name][1]), table, name)
        delta = {case: {r: table[case][r] - table[case - 1][r] for r in REASONS}
                 for case in range(1, len(table))}
        none = dict.fromkeys(REASONS, 0)
        # Whole macroblocks: RGB24, RGB15, BW 15 and 24, END in DC, k > 63
        for case in range(8, 14):
            self.assertGreater(delta[case]["done"], 0, case)
        # Output not 64-byte aligned (word aligned): split
        for case in (16, 17):
            self.assertGreater(delta[case]["done"], 0, case)
            self.assertEqual(delta[case]["align"], 0, case)
        # Full blocks at each word offset of a line, after a partial head:
        # the pending DMA's one block is small, the 8 blocks split.
        for case in range(24, 88):
            self.assertEqual(delta[case], {**none, "done": 1, "small": 1}, case)
        # RAM end; output from before and from inside the stream; adjacent
        # before and after; a partial head over the stream, then 2 small
        # blocks
        self.assertEqual(delta[18], {**none, "scan": 1})
        self.assertEqual(delta[19], {**none, "overlap": 1})
        self.assertEqual(delta[20], {**none, "overlap": 1})
        self.assertEqual(delta[21], {**none, "done": 1})
        self.assertEqual(delta[22], {**none, "done": 1})
        self.assertEqual(delta[23], {**none, "done": 1, "small": 1})
        for name in ("split", "split-thread", "split-w0"):
            split = self.split_counts(results[name][1])
            self.assertEqual(split["core"] + split["size"], 0, name)
            self.assertGreater(split["caller"], 0, name)
            self.assertGreater(split["worker"], 0, name)
        # Start table of 7: the 8-block DMAs of cases 19-23 hit the size check.
        table = self.cases(results["split-max"][1])
        for case in range(19, 24):
            self.assertEqual(table[case]["size"] - table[case - 1]["size"], 1, case)
        # mdec_split_block() alone keeps the bytes around its block; a call
        # with output 2 bytes off a word writes nothing.
        for name in ("split", "split-thread", "split-w0", "split-max"):
            self.assertIn("edges 20 ok, unaligned align", results[name][1], name)
        for name in ("split-same0", "split-same1"):
            self.assertIn("edges 20 ok, unaligned core", results[name][1], name)
        # Caller on the worker's core: no split, the core fallback
        for name in ("split-same0", "split-same1"):
            split = self.split_counts(results[name][1])
            self.assertEqual(split["done"], 0, name)
            self.assertGreater(split["core"], 0, name)
        # The script reaches the vector code and its C fallback.
        counts = re.findall(r"rgb24 (\d+)/(\d+)", reference)
        fast, fallback = map(int, counts[-1])
        self.assertGreater(fast, 0)
        self.assertGreater(fallback, 0)
        self.assertIn("state ", reference)

    def cases(self, stderr):
        """[{reason: calls so far}] by case, from 1; [0] is all zero"""
        table = [dict.fromkeys(REASONS, 0)]
        for m in re.finditer(r"^case (\d+)((?: \d+){%d})$" % len(REASONS), stderr, re.M):
            self.assertEqual(int(m.group(1)), len(table))
            table.append(dict(zip(REASONS, map(int, m.group(2).split()))))
        self.assertEqual(len(table), 88)
        return table

    def split_counts(self, stderr):
        m = re.search(r"^split ((?:\d+ ){%d})blocks (\d+) (\d+)$" % len(REASONS), stderr,
                      re.M)
        self.assertIsNotNone(m, stderr)
        counts = dict(zip(REASONS, map(int, m.group(1).split())))
        counts["caller"], counts["worker"] = int(m.group(2)), int(m.group(3))
        return counts

    def run_variant(self, defines, config, sanitizer):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in {**HEADERS, "sdkconfig.h": config}.items():
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("#pragma once\n" + text)
            binary = root / "mdec_core_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-w", "-g", "-pthread", "-fwrapv",
                "-fsanitize=" + sanitizer, "-fno-sanitize-recover=all", "-DPCSX_MDEC_RGB24",
                *defines,
                "-I" + str(root), "-I" + str(REPO / "components/pcsx/mdec"),
                "-I" + str(REPO / "components/pcsx/pie"),
                "-I" + str(CORE / "libpcsxcore"), "-I" + str(CORE / "include"),
                str(REPO / "tools/tests/mdec_core_test.c"),
                str(REPO / "tools/tests/mdec_freertos_mock.c"),
                str(REPO / "components/pcsx/mdec/mdec_run.c"),
                str(REPO / "components/pcsx/mdec/mdec_rgb24.c"),
                *([str(REPO / "components/pcsx/mdec/mdec_split.c")]
                  if "-DPCSX_MDEC_SPLIT" in defines else []),
                str(CORE / "libpcsxcore/mdec.c"),
                "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            # The RGB24 check logs once per checking task.
            output = "".join(line for line in result.stdout.splitlines(True)
                             if not line.startswith("PIE check"))
            return output, result.stderr


if __name__ == "__main__":
    unittest.main()
