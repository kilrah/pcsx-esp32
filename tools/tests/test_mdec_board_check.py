# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import contextlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
DATA = REPO / "tools/tests/mdec_board"

spec = importlib.util.spec_from_file_location("mdec_board_check", REPO / "tools/mdec-board-check.py")
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)

PASS = (DATA / "product-pass.txt").read_text()
WORKER = "I (1780) mdec_run: MDEC decoding on CPU{}\n"
CORE = "I (1781) pcsx: MDEC check on CPU{}\n"
STATS = ("I (83185) pcsx: MDEC decoding: {} worker jobs, {} direct jobs, wait {} cycles, "
         "worker stack free {} bytes\n")
SUM = "I (83185) pcsx: MDEC output: {} bytes, sum {}\n"
STOP = "I (83185) pcsx: MDEC RGB24 blocks: 422448 vector, 0 C\n"
PIE = "I (1782) mdec_rgb24: PIE check passed"
PIE_LINE = [l for l in PASS.split("\n") if PIE in l][0] + "\n"
SPLIT_WORKER = "I (1780) mdec_run: MDEC split worker on CPU{}\n"
SPLIT = ("I (83185) pcsx: MDEC split: {} split, fallback {} small, {} core, {} align, {} size, "
         "{} scan, {} overlap; blocks {} caller, {} worker\n")
# (done, small, core, align, size, scan, overlap, caller blocks, worker blocks)
SPLIT_COUNTS = {"split": (500, 900, 0, 300, 0, 0, 1, 3000, 2500),
                "split-same": (0, 900, 800, 0, 0, 0, 0, 0, 0)}


def board_log(policy="cpu1", checksum=True, total="1f2e3d4c", stats=None, extra="", size=324440064,
              split=None, caller=0):
    """The product log with the placement lines of the run-r3 contract added;
    caller is the emulator task's core"""
    text = PASS
    other = 1 - caller
    if policy in ("cpu0", "cpu1"):
        text = text.replace(PIE, WORKER.format(policy[-1]) + CORE.format(policy[-1]) + PIE)
        stats = stats or (2001, 0, 9000000, 1520)
    elif policy == "caller":
        text = text.replace(PIE, CORE.format(caller) + PIE)
        stats = stats or (0, 2001, 0, 0)
    elif policy == "split":
        text = text.replace(PIE_LINE, SPLIT_WORKER.format(other) + CORE.format(caller) + PIE_LINE
                            + CORE.format(other) + PIE_LINE)
        stats = stats or (500, 2001, 9000000, 1520)
    elif policy == "split-same":
        text = text.replace(PIE_LINE, SPLIT_WORKER.format(caller) + CORE.format(caller) + PIE_LINE)
        stats = stats or (0, 2001, 0, 1520)
    tail = STATS.format(*stats) if stats else ""
    if policy in SPLIT_COUNTS:
        tail += SPLIT.format(*(split or SPLIT_COUNTS[policy]))
    if checksum:
        tail += SUM.format(size, total)
    return text.replace(STOP, STOP + tail + extra)


class MdecBoardCheckTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.n = 0

    def write(self, text):
        self.n += 1
        path = Path(self.tmp.name) / f"{self.n}.log"
        path.write_text(text)
        return str(path)

    def run_check(self, *argv):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = check.main(list(argv))
        return status, out.getvalue()

    def run_log(self, text, policy="cpu1", checksum="on", pc="off", *extra):
        return self.run_check("run", "--policy", policy, "--checksum", checksum, "--pc", pc,
                              *extra, self.write(text))

    def assert_fails(self, result, msg):
        status, out = result
        self.assertEqual(status, 1, out)
        self.assertIn(msg, out)

    def test_real_product_log_is_a_base_run(self):
        status, out = self.run_check("run", "--policy", "base", "--checksum", "off", "--pc", "off",
                                     str(DATA / "product-pass.txt"))
        self.assertEqual(status, 0, out)
        self.assertIn("vector: 422448", out)
        self.assertIn("1000-2000: frame 20.056 main 18.95 gpu 2.9", out)

    def test_real_failed_check(self):
        result = self.run_check("run", "--policy", "base", "--checksum", "off", "--pc", "off",
                                str(DATA / "check-failed.txt"))
        self.assert_fails(result, "PIE check failed: ")
        self.assertIn("0 PIE check passed lines, expected 1", result[1])
        self.assertIn("no vector blocks", result[1])

    def test_real_pc_log(self):
        path = str(DATA / "pc-on.txt")
        status, out = self.run_check("run", "--policy", "base", "--checksum", "off", "--pc", "on", path)
        self.assertNotIn("PC samples", out)
        self.assertNotIn("ranges", out)
        self.assert_fails(self.run_check("run", "--policy", "base", "--checksum", "off", "--pc", "off",
                                         path), "PC header lines in a sampler-off log")

    def test_policies_pass(self):
        for policy in ("caller", "cpu0", "cpu1"):
            status, out = self.run_log(board_log(policy), policy, "on", "off", "--min-stack", "1024")
            self.assertEqual(status, 0, out)
            self.assertIn("sum: 1f2e3d4c", out)

    def test_wrong_core_and_counts(self):
        cases = [
            (board_log("cpu0"), "cpu1", "worker core lines [0], expected [1]"),
            (board_log("cpu1"), "caller", "worker started for policy caller"),
            (board_log("caller"), "cpu1", "worker core lines [], expected [1]"),
            (board_log("cpu1", stats=(0, 2001, 0, 1520)), "cpu1", "0 worker jobs, 2001 direct"),
            (board_log("cpu1", stats=(1990, 11, 9, 1520)), "cpu1", "1990 worker jobs, 11 direct"),
            (board_log("caller", stats=(3, 1998, 7, 0)), "caller", "3 worker jobs"),
            (board_log("caller", stats=(0, 2001, 0, 512)), "caller", "stack 512"),
            (board_log("cpu1", stats=(2001, 0, 9, 0)), "cpu1", "worker stack free 0 < 1"),
            (board_log("cpu1").replace("on CPU1\n", "on CPU1\nW (1781) mdec_run: MDEC worker on CPU1"
                                       " not started; decoding on the caller\n", 1), "cpu1",
             "worker not started"),
            (board_log("cpu1").replace("0 C\n", "17 C\n"), "cpu1", "17 C blocks, at most 0"),
        ]
        for text, policy, msg in cases:
            self.assert_fails(self.run_log(text, policy), msg)

    def test_check_core(self):
        text = board_log("cpu1")
        self.assert_fails(self.run_log(text.replace(CORE.format(1), CORE.format(0))),
                          "check on CPU0, expected CPU1")
        self.assert_fails(self.run_log(text.replace(CORE.format(1), "")), "0 check core lines")
        self.assert_fails(self.run_log(text.replace(CORE.format(1), CORE.format(1) * 2)),
                          "2 check core lines")
        self.assert_fails(self.run_log(text.replace(CORE.format(1), "").replace(
            "I (1782) pcsx: Core", CORE.format(1) + "I (1782) pcsx: Core")),
            "check core line not before the PIE check line")
        self.assert_fails(self.run_log(board_log("caller").replace(CORE.format(0), CORE.format(1)),
                                       "caller"), "check on CPU1, expected CPU0")
        self.assert_fails(self.run_log(board_log("caller").replace(CORE.format(0), ""), "caller"),
                          "0 check core lines")
        self.assert_fails(self.run_check("run", "--policy", "base", "--checksum", "off", "--pc", "off",
                                         self.write(PASS.replace(PIE, CORE.format(0) + PIE))),
                          "check core line in a base log")

    def test_checksum_state(self):
        self.assert_fails(self.run_log(board_log(checksum=False)), "no output sum line")
        self.assert_fails(self.run_log(board_log(), "cpu1", "off"), "output sum in a checksum-off log")
        status, out = self.run_log(board_log(total="811c9dc5"))
        self.assertEqual(status, 0, out)
        self.assert_fails(self.run_log(board_log(size=0)), "output sum of no output")

    def test_lines_outside_the_stop(self):
        text = board_log()
        line = SUM.format(324440064, "1f2e3d4c")
        moved = text.replace(line, "").replace("I (1782) pcsx: Core", line + "I (1782) pcsx: Core")
        self.assert_fails(self.run_log(moved), "output sum line not at the stop")
        self.assert_fails(self.run_log(text + line), "2 output sum lines")

    def test_run_integrity(self):
        text = board_log()
        drop = lambda s: "\n".join(l for l in text.split("\n") if s not in l)
        late = text.replace("I (1782) mdec_rgb24: PIE check passed", "I (1782) mdec_rgb24: x").replace(
            "I (2106) pcsx: Game loaded", "I (1990) mdec_rgb24: PIE check passed: 320 blocks\n"
            "I (2106) pcsx: Game loaded")
        cases = [
            (late, "PIE check after the game load"),
            (drop("pcsx: Loading"), "0 game loading lines"),
            (drop("Game loaded"), "0 game loaded lines"),
            (text.replace("frames=1200", "frames=1100"), "range 3000-4200: 1100 frames"),
            (drop("1000-2000 STAT"), "ranges: STAT ['3000-4200']"),
            (drop("3000-4200 TASKS"), "TASKS ['1000-2000']"),
            (text.replace("I (83185) pcsx: Stop", [l for l in text.split("\n") if "1000-2000 STAT" in l][0]
                          + "\nI (83185) pcsx: Stop"), "once each"),
            (text.replace("stopped at frame 4200", "stopped at frame 3000"), "stop at frame 3000"),
            (text + "I (90000) pcsx: Game stopped at frame 4200; send resume to continue\n",
             "2 game stopped lines"),
            (drop("Measured 2"), "0 measured ranges lines"),
            (text.replace("I (2106) pcsx: Game loaded", "I (2105) pcsx_profile: Measured 2 frame ranges\n"
                          "I (2106) pcsx: Game loaded").replace("I (83184) pcsx_profile: Measured 2 frame ranges\n",
                                                                  ""), "measured line before the game load"),
            (text.replace("I (83184) pcsx_profile: Measured 2 frame ranges\n", "").replace(
                "I (83186) pcsx: Game stopped", "I (83186) pcsx_profile: Measured 2 frame ranges\n"
                "I (83186) pcsx: Game stopped"), "range 1000-2000 TASKS outside the measured lines"),
            (text + "I (90000) pcsx_profile: 1000-2000 TASKS main=1 pcsx_gpu=1 ms/frame\n",
             "TASKS outside the measured lines"),
            (text.replace("1000-2000 TASKS main=18.95", "1000-2000 TASKS"), "no main/pcsx_gpu in TASKS"),
            (text.replace("pcsx_gpu=2.90", "gpu=2.90", 1), "no main/pcsx_gpu in TASKS"),
        ]
        for t, msg in cases:
            self.assert_fails(self.run_log(t), msg)
        for line in ("Guru Meditation Error: Core  1 panic'ed (Load access fault)",
                     "E (5000) task_wdt: Task watchdog got triggered",
                     "***ERROR*** A stack overflow in task pcsx_mdec has been detected."):
            self.assert_fails(self.run_log(text.replace("I (2106)", line + "\nI (2106)")), "error line")

    def test_pc_state(self):
        def headers(n0=20804, n1=20805, ranges=("1000-2000", "3000-4200")):
            return "".join(f"I (83185) pcsx_profile: {r} PC cpu{c} period_us=1003 samples={n} generated=0\n"
                           for r in ranges for c, n in ((0, n0), (1, n1)))
        status, out = self.run_log(board_log(extra=headers()), "cpu1", "on", "on")
        self.assertEqual(status, 0, out)
        self.assert_fails(self.run_log(board_log(extra=headers(0, 0))), "PC header lines in a sampler-off log")
        self.assert_fails(self.run_log(board_log(extra=headers(0, 0)), "cpu1", "on", "on"),
                          "no PC samples 1000-2000 cpu0")
        self.assert_fails(self.run_log(board_log(extra=headers(n1=0)), "cpu1", "on", "on"),
                          "no PC samples 3000-4200 cpu1")
        self.assert_fails(self.run_log(board_log(extra=headers(ranges=("1000-2000",))), "cpu1", "on", "on"),
                          "0 PC headers 3000-4200 cpu0, expected 1")
        self.assert_fails(self.run_log(board_log(extra=headers() + headers(ranges=("1000-2000",))),
                                       "cpu1", "on", "on"), "2 PC headers 1000-2000 cpu1")
        self.assert_fails(self.run_log(board_log(), "cpu1", "on", "on"), "0 PC headers")

    def test_stack(self):
        self.assert_fails(self.run_log(board_log(), "cpu1", "on", "off", "--min-stack", "2048"),
                          "worker stack free 1520 < 2048")
        status, out = self.run_log(board_log(), "cpu1", "on", "off", "--min-stack", "1024")
        self.assertEqual(status, 0, out)
        old = board_log().replace(", worker stack free 1520 bytes", "")
        self.assert_fails(self.run_log(old), "no decoding count line")

    def test_sums(self):
        a, b = self.write(board_log("caller")), self.write(board_log("cpu1"))
        status, out = self.run_check("sums", a, b)
        self.assertEqual(status, 0, out)
        cases = [
            (board_log("cpu0", total="1f2e3d4d"), "sums differ"),
            (board_log("cpu0", stats=(2002, 0, 9000000, 1520)), "DMA job counts differ"),
            (board_log("cpu0", size=324440000), "byte counts differ"),
            (board_log(checksum=False), "no output sum line"),
            (board_log(size=0), "output sum of no output"),
            (board_log("caller", stats=(0, 0, 0, 0)), "0 direct, wait 0, stack 0"),
            ("I (1) pcsx: MDEC output: 0 bytes, sum 811c9dc5\nI (2) pcsx: MDEC output: 0 bytes, sum 811c9dc5\n",
             "invalid run log"),
            (board_log().replace("I (2106)", "Guru Meditation Error\nI (2106)"), "invalid run log"),
        ]
        for text, msg in cases:
            self.assert_fails(self.run_check("sums", a, b, self.write(text)), msg)
        self.assert_fails(self.run_check("sums", a), "at least two logs")
        # No rows when a log has no usable sum
        status, out = self.run_check("sums", a, b, self.write(board_log(size=0)))
        self.assertEqual(status, 1, out)
        self.assertNotIn(", jobs ", out)

    def test_pair(self):
        base = self.write(board_log("caller", checksum=False))
        cand_text = (board_log("cpu1", checksum=False).replace("frame_ms=20.056", "frame_ms=20.300")
                     .replace("main=18.95", "main=19.20"))
        status, out = self.run_check("pair", base, self.write(cand_text))
        self.assertEqual(status, 0, out)
        self.assertIn("1000-2000: frame 20.056 -> 20.300 (+0.244), main 18.95 -> 19.20 (+0.250), "
                      "gpu 2.90 -> 2.90 (+0.000)", out)
        self.assert_fails(self.run_check("pair", base, self.write(board_log("cpu1"))), "checksum on")
        sampled = board_log("cpu1", checksum=False, extra="I (83185) pcsx_profile: 1000-2000 PC cpu1 "
                            "period_us=1003 samples=20805 generated=0\n")
        self.assert_fails(self.run_check("pair", base, self.write(sampled)), "PC sampler lines")
        zero = sampled.replace("samples=20805", "samples=0")
        self.assert_fails(self.run_check("pair", base, self.write(zero)), "PC sampler lines")
        for bad in ("Guru Meditation Error: Core  0 panic'ed", "abort() was called"):
            status, out = self.run_check("pair", base, self.write(cand_text.replace(
                "I (2106)", bad + "\nI (2106)")))
            self.assertEqual(status, 1, out)
            self.assertIn("invalid run log", out)
            self.assertNotIn("->", out)
        self.assert_fails(self.run_check("pair", base, self.write(cand_text.replace(
            "frames=1000", "frames=999"))), "invalid run log")

    def test_placement(self):
        caller = DATA / "pc-profile-caller.txt"
        status, out = self.run_check("placement", "--core", "0", str(caller))
        self.assertEqual(status, 0, out)
        self.assert_fails(self.run_check("placement", "--core", "1", str(caller)),
                          "no mdec samples on cpu1")
        text = caller.read_text()
        swapped = text.replace(" cpu0: ", " cpuX: ").replace(" cpu1: ", " cpu0: ").replace(" cpuX: ", " cpu1: ")
        status, out = self.run_check("placement", "--core", "1", self.write(swapped))
        self.assertEqual(status, 0, out)
        # mdec part present but no decode function listed
        self.assert_fails(self.run_check("placement", "--core", "1", self.write(
            swapped.replace("  rl2blk [", "  rl2blk_x ["))), "no decode function on cpu1")
        # the mdec work split between the cores
        split = swapped.replace("  idle          17129   82.3%", "  mdec           3000   14.4%")
        self.assert_fails(self.run_check("placement", "--core", "1", self.write(split)),
                          "not under a tenth")
        self.assert_fails(self.run_check("placement", "--core", "1", self.write(
            swapped.split("3000-4200 cpu0")[0])), "range 3000-4200: no cpu1/cpu0 section")

    def test_split_pass(self):
        for policy in ("split", "split-same"):
            status, out = self.run_log(board_log(policy), policy)
            self.assertEqual(status, 0, out)
        status, out = self.run_log(board_log("split"), "split")
        self.assertIn("check_cores: [0, 1]", out)
        self.assertIn("blocks: (3000, 2500)", out)
        # Other policies reject the split lines.
        self.assert_fails(self.run_log(board_log("split"), "caller"), "check core lines")
        self.assert_fails(self.run_log(board_log("split-same"), "caller"),
                          "split worker started for policy caller")
        self.assert_fails(self.run_log(board_log("caller") + SPLIT.format(*SPLIT_COUNTS["split"]),
                                       "caller"), "split count in a caller log")

    def test_split_counts(self):
        S = SPLIT_COUNTS["split"]
        cases = [
            (board_log("split", stats=(499, 2001, 9, 1520)), "499 worker jobs, 500 splits"),
            (board_log("split", split=(500, 1600, 0, 0, 0, 0, 0, 3000, 2500)),
             "500 splits and 1600 fallbacks > 2001 direct jobs"),
            (board_log("split", split=(500,) + S[1:7] + (1000, 999)), "1999 blocks < 4 x 500 splits"),
            (board_log("split", split=S[:7] + (5500, 0)), "no blocks on both tasks: 5500 caller, 0"),
            (board_log("split", split=S[:7] + (0, 5500)), "no blocks on both tasks: 0 caller"),
            (board_log("split", stats=(0, 2001, 0, 1520), split=(0,) + S[1:7] + (0, 0)),
             "no split DMA"),
            (board_log("split", stats=(500, 0, 9, 1520)), "policy split: no direct jobs"),
            (board_log("split", stats=(500, 2001, 9, 512)), "worker stack free 512 < 1024"),
            (board_log("split", stats=(500, 2001, 0, 1520)), "500 splits without wait cycles"),
            (board_log("split").replace(SPLIT.format(*S), ""), "no split count line"),
            (board_log("split") + SPLIT.format(*S), "2 split count lines"),
            (board_log("split").replace(SPLIT_WORKER.format(1), SPLIT_WORKER.format(0)),
             "split worker core lines [0], expected [1]"),
            (board_log("split").replace(SPLIT_WORKER.format(1), ""), "split worker core lines []"),
        ]
        for text, msg in cases:
            self.assert_fails(self.run_log(text, "split"), msg)
        cases = [
            (board_log("split-same", split=(0, 900, 0, 0, 0, 0, 0, 0, 0)),
             "split-same: no core fallback"),
            (board_log("split-same", split=(3, 900, 800, 0, 0, 0, 0, 10, 2)), "split-same: 3 splits"),
            (board_log("split-same", split=(0, 900, 800, 5, 0, 0, 0, 0, 0)), "'align': 5"),
            (board_log("split-same", stats=(4, 2001, 0, 1520)), "4 worker jobs"),
            (board_log("split-same", stats=(0, 2001, 123456, 1520)),
             "split-same: wait 123456 cycles without a split"),
        ]
        for text, msg in cases:
            self.assert_fails(self.run_log(text, "split-same"), msg)
        self.assert_fails(self.run_log(board_log("split", split=(500,) + S[1:7] + (1300, 1300)),
                                       "split", "on", "off", "--split-min", "6"),
                          "2600 blocks < 6 x 500 splits")

    def test_split_checks(self):
        text = board_log("split")
        c0, c1 = CORE.format(0), CORE.format(1)
        cases = [
            # The worker's check missing, failed, duplicated, out of turn, after the load
            (text.replace(c1 + PIE_LINE, ""), "check cores [0], expected [0, 1]"),
            (text.replace(c1 + PIE_LINE, c1), "1 PIE check passed lines, expected 2"),
            (text.replace(c1 + PIE_LINE, c1 + "E (1783) mdec_rgb24: PIE check failed: block 3\n"),
             "PIE check failed"),
            (text.replace(c1 + PIE_LINE, c1 + PIE_LINE + PIE_LINE), "3 PIE check passed lines"),
            (text.replace(c1 + PIE_LINE, c1 + PIE_LINE + c1 + PIE_LINE),
             "check cores [0, 1, 1], expected [0, 1]"),
            (text.replace(c0 + PIE_LINE + c1 + PIE_LINE, c0 + c1 + PIE_LINE + PIE_LINE),
             "check core and PIE check lines not in turn"),
            (text.replace(c0 + PIE_LINE + c1 + PIE_LINE, c1 + PIE_LINE + c0 + PIE_LINE),
             "check cores [1, 0], expected [0, 1]"),
            (text.replace(c1 + PIE_LINE, "").replace("I (2106) pcsx: Game loaded",
                                                     c1 + PIE_LINE + "I (2106) pcsx: Game loaded"),
             "PIE check after the game load"),
        ]
        for t, msg in cases:
            self.assert_fails(self.run_log(t, "split"), msg)
        self.assert_fails(self.run_log(board_log("split-same").replace(
            PIE_LINE, PIE_LINE + c1 + PIE_LINE, 1), "split-same"), "check cores [0, 1], expected [0]")

    def test_split_sums(self):
        caller, cpu1 = self.write(board_log("caller")), self.write(board_log("cpu1"))
        for policy in ("split", "split-same"):
            status, out = self.run_check("sums", caller, cpu1, self.write(board_log(policy)))
            self.assertEqual(status, 0, out)
            self.assertIn("jobs 2001", out)
        self.assert_fails(self.run_check("sums", caller, self.write(board_log(
            "split", stats=(500, 2002, 9, 1520)))), "DMA job counts differ")
        self.assert_fails(self.run_check("sums", caller, self.write(board_log(
            "split", total="00000000"))), "sums differ")
        # A pair of split and caller timing logs
        status, out = self.run_check("pair", self.write(board_log("caller", checksum=False)),
                                     self.write(board_log("split", checksum=False)))
        self.assertEqual(status, 0, out)

    def test_layout_in_every_command(self):
        """Placement errors stop sums and pair before any comparison."""
        line = [l for l in board_log("split").split("\n") if "MDEC split:" in l][0] + "\n"
        c0, c1 = CORE.format(0), CORE.format(1)
        caller = board_log("caller")
        cases = [
            # A second check and pass in a caller log
            (caller.replace(c0 + PIE_LINE, c0 + PIE_LINE + c0 + PIE_LINE), "2 check core lines"),
            # Two split summaries
            (board_log("split") + line, "2 split count lines"),
            # A CPU1 split worker whose check says CPU0
            (board_log("split").replace(c1 + PIE_LINE, c0 + PIE_LINE),
             "check cores [0, 0], expected [0, 1]"),
            # Wait without a split
            (board_log("split-same", stats=(0, 2001, 123456, 1520)), "wait 123456 cycles"),
            # The worker starts after the checks
            (board_log("split").replace(SPLIT_WORKER.format(1), "").replace(
                c1 + PIE_LINE, c1 + PIE_LINE + SPLIT_WORKER.format(1)),
             "worker start line after a check or the game load"),
            (board_log("cpu1").replace(WORKER.format(1), "").replace(
                "I (2106) pcsx: Game loaded", WORKER.format(1) + "I (2106) pcsx: Game loaded"),
             "worker start line after a check or the game load"),
        ]
        good = self.write(board_log("caller"))
        good_timing = self.write(board_log("caller", checksum=False))
        for text, msg in cases:
            bad = self.write(text)
            status, out = self.run_check("sums", good, bad)
            self.assertEqual(status, 1, out)
            self.assertIn(msg, out)
            self.assertIn("invalid run log: no comparison", out)
            self.assertNotIn("sum 1f2e3d4c", out)
            timing = self.write(text.replace(SUM.format(324440064, "1f2e3d4c"), ""))
            status, out = self.run_check("pair", good_timing, timing)
            self.assertEqual(status, 1, out)
            self.assertIn(msg, out)
            self.assertNotIn("->", out)
        # The same logs with the policy they claim also fail run.
        self.assert_fails(self.run_log(cases[0][0], "caller"), "2 check core lines")
        self.assert_fails(self.run_log(cases[4][0], "split"), "worker start line after")

    def test_caller_core(self):
        """--caller-core 1: the emulator task on CPU1"""
        c0, c1 = CORE.format(0), CORE.format(1)
        one = ("--caller-core", "1")
        # main 1 / worker 0 split [1, 0]; main 1 / worker 1 same [1]; caller [1];
        # sync workers check on their own core
        for policy in ("split", "split-same", "caller", "cpu0", "cpu1"):
            status, out = self.run_log(board_log(policy, caller=1), policy, "on", "off", *one)
            self.assertEqual(status, 0, (policy, out))
        status, out = self.run_log(board_log("split", caller=1), "split", "on", "off", *one)
        self.assertIn("check_cores: [1, 0]", out)
        self.assertIn("caller CPU1", out)
        status, out = self.run_log(board_log("split-same", caller=1), "split-same", "on", "off", *one)
        self.assertIn("check_cores: [1]", out)
        # The default (0) and the logs of CPU0 callers do not change.
        status, out = self.run_log(board_log("split"), "split")
        self.assertEqual(status, 0, out)
        self.assertNotIn("caller CPU", out)
        cases = [
            # main-1 logs read with the default caller 0
            (board_log("split", caller=1), "split", (), "split worker core lines [0], expected [1]"),
            (board_log("split-same", caller=1), "split-same", (),
             "split worker core lines [1], expected [0]"),
            (board_log("caller", caller=1), "caller", (), "check on CPU1, expected CPU0"),
            # main-0 logs read with caller 1
            (board_log("split"), "split", one, "split worker core lines [1], expected [0]"),
            (board_log("caller"), "caller", one, "check on CPU0, expected CPU1"),
            # The opposite policy
            (board_log("split", caller=1), "split-same", one, "split worker core lines [0], expected [1]"),
            (board_log("split-same", caller=1), "split", one, "split worker core lines [1], expected [0]"),
            # Wrong, reversed and duplicate checks
            (board_log("split", caller=1).replace(c1 + PIE_LINE + c0, c0 + PIE_LINE + c1), "split", one,
             "check cores [0, 1], expected [1, 0]"),
            (board_log("split", caller=1).replace(c0 + PIE_LINE, c0 + PIE_LINE + c0 + PIE_LINE), "split",
             one, "check cores [1, 0, 0], expected [1, 0]"),
            (board_log("split-same", caller=1).replace(c1, c0), "split-same", one,
             "check cores [0], expected [1]"),
        ]
        for text, policy, extra, msg in cases:
            self.assert_fails(self.run_log(text, policy, "on", "off", *extra), msg)

    def test_caller_core_sums_pair(self):
        one = ("--caller-core", "1")
        logs = [self.write(board_log(p, caller=1)) for p in ("caller", "split", "split-same", "cpu0")]
        status, out = self.run_check("sums", *one, *logs)
        self.assertEqual(status, 0, out)
        self.assertEqual(out.count("jobs 2001"), 4, out)
        # Without the option the main-1 logs are invalid: no rows.
        status, out = self.run_check("sums", *logs)
        self.assertEqual(status, 1, out)
        self.assertIn("invalid run log: no comparison", out)
        self.assertNotIn(", jobs ", out)
        self.assert_fails(self.run_check("sums", *one, logs[0], self.write(board_log(
            "split", caller=1, stats=(500, 2002, 9, 1520)))), "DMA job counts differ")
        base = self.write(board_log("caller", checksum=False, caller=1))
        cand = self.write(board_log("split", checksum=False, caller=1))
        status, out = self.run_check("pair", *one, base, cand)
        self.assertEqual(status, 0, out)
        self.assertIn("->", out)
        for argv in ((base, cand), (*one, self.write(board_log("caller", checksum=False)), cand)):
            status, out = self.run_check("pair", *argv)
            self.assertEqual(status, 1, out)
            self.assertIn("invalid run log: no comparison", out)
            self.assertNotIn("->", out)


if __name__ == "__main__":
    unittest.main()
