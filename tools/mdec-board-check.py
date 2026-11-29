#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

"""Checks P4 board logs of the MDEC decoding placements.

usage:
  mdec-board-check.py run --policy P --checksum on|off --pc on|off [--caller-core N] LOG
  mdec-board-check.py sums [--caller-core N] LOG...
  mdec-board-check.py pair [--caller-core N] BASE_LOG CAND_LOG
  mdec-board-check.py placement --core N PROFILE

Every command first checks that each log is one complete run: one game
load, the boot PIE checks passed before it (one, or one after each check
core line in order), each measured range once with its STAT and TASKS
lines and frame count, one stop at frame 4200 and no error lines. The
placement lines (worker start, check cores, decoding and split counts) must
match the policy they claim: given to run, inferred from the worker start
line for sums and pair. An invalid log stops the command before any
comparison.

run: one log against its build: placement (worker and check cores), the
  decoding, split and RGB24 counts, checksum and PC sampler state, the
  worker stack margin. Log lines as in the run-r3 contract and the split
  log line. P is base (no placement code), caller, cpu0, cpu1, split
  (split worker on the other core than the emulator task) or split-same
  (split worker on the emulator task's core: core fallback only).
  --caller-core N (run, sums and pair; default 0) is the emulator task's
  core: the check core of caller, the first check core of split and
  split-same, and the core that tells split from split-same. The check of
  cpu0/cpu1 runs on that worker's core.
  split: worker jobs equal successful splits, splits and fallbacks at most
  the direct DMA jobs, at least MIN blocks per split, a wait with splits;
  blocks on both tasks show that both took part (not how long they ran at
  the same time). split-same: no split, no worker job, no wait.
sums: checksum-on logs; the output sums, the DMA job counts and the output
  byte counts must be equal. DMA jobs are direct jobs in split logs (split
  worker jobs are parts of them), else worker plus direct jobs.
pair: two timing logs with checksum and PC sampler off; prints frame, main
  and gpu per range as base -> cand (delta).
placement: tools/pc-profile.py output of a PC-sampled run (use a large --top);
  in each range the mdec part and the decode functions (rl2blk and a
  conversion) have samples on CPU N, and the other core has under a tenth of
  its mdec samples.
Exit status 1 on any failed check.
"""

import argparse
import re
import sys

RANGES = ("1000-2000", "3000-4200")
FRAMES = {"1000-2000": 1000, "3000-4200": 1200}
STOP = "4200"

PIE_PASS = re.compile(r"mdec_rgb24: PIE check passed: 320 blocks")
PIE_FAIL = re.compile(r"PIE check failed")
CHECK_CORE = re.compile(r"pcsx: MDEC check on CPU(\d)")
WORKER = re.compile(r"mdec_run: MDEC decoding on CPU(\d)")
SPLIT_WORKER = re.compile(r"mdec_run: MDEC split worker on CPU(\d)")
SPLIT_REASONS = ("small", "core", "align", "size", "scan", "overlap")
SPLIT = re.compile(r"pcsx: MDEC split: (\d+) split, fallback (\d+) small, (\d+) core, "
                   r"(\d+) align, (\d+) size, (\d+) scan, (\d+) overlap; "
                   r"blocks (\d+) caller, (\d+) worker")
WORKER_FAIL = re.compile(r"MDEC worker on CPU\d not started")
STATS = re.compile(r"pcsx: MDEC decoding: (\d+) worker jobs, (\d+) direct jobs, "
                   r"wait (\d+) cycles, worker stack free (\d+) bytes")
COUNTS = re.compile(r"pcsx: MDEC RGB24 blocks: (\d+) vector, (\d+) C")
SUM = re.compile(r"pcsx: MDEC output: (\d+) bytes, sum ([0-9a-f]{8})")
STAT = re.compile(r"pcsx_profile: (\S+) STAT frame_ms=([\d.]+) .*frames=(\d+)")
TASKS = re.compile(r"pcsx_profile: (\S+) TASKS (.*) ms/frame")
PC = re.compile(r"pcsx_profile: (\S+) PC cpu(\d) period_us=\d+ samples=(\d+)")
MEASURED = re.compile(r"pcsx_profile: Measured 2 frame ranges")
STOPPED = re.compile(r"pcsx: Game stopped at frame (\d+)")
LOADING = re.compile(r"pcsx: Loading ")
LOADED = re.compile(r"pcsx: Game loaded: ")
ERROR = re.compile(r"Guru Meditation|panic|abort\(\)|[Ww]atchdog|Backtrace:|assert failed"
                   r"|[Ss]tack overflow|stack canary|disturbed")


def read(path):
    with open(path, "rb") as f:
        return f.read().decode("utf-8", "replace").replace("\r", "").split("\n")


def find(lines, pattern):
    """(index, match) of each line matching pattern"""
    return [(i, m) for i, line in enumerate(lines) for m in [pattern.search(line)] if m]


def one(lines, pattern, name, errs):
    """the single (index, match) of pattern, or None with an error"""
    found = find(lines, pattern)
    if len(found) != 1:
        errs.append(f"{len(found)} {name} lines, expected 1")
        return None
    return found[0]


def integrity(lines):
    """(errors, windows) for one complete run; windows maps a range to
    (frame_ms, frames, main, gpu)"""
    errs = []
    for i, line in enumerate(lines):
        if ERROR.search(line):
            errs.append(f"error line {i + 1}: {line.strip()[:120]}")
    if find(lines, PIE_FAIL):
        errs.append("PIE check failed: " + lines[find(lines, PIE_FAIL)[0][0]].strip()[:120])
    # One pass, or one after each check core line: check, pass, check, pass
    checks, passes = find(lines, CHECK_CORE), find(lines, PIE_PASS)
    want = max(1, len(checks))
    if len(passes) != want:
        errs.append(f"{len(passes)} PIE check passed lines, expected {want}")
    elif checks:
        order = sorted([(i, "check") for i, _ in checks] + [(i, "pass") for i, _ in passes])
        if [k for _, k in order] != ["check", "pass"] * len(checks):
            errs.append("check core and PIE check lines not in turn")
    loading = one(lines, LOADING, "game loading", errs)
    loaded = one(lines, LOADED, "game loaded", errs)
    if loading and any(i > loading[0] for i, _ in passes + checks):
        errs.append("PIE check after the game load")
    if loading and loaded and loaded[0] < loading[0]:
        errs.append("game loaded before loading")
    measured = one(lines, MEASURED, "measured ranges", errs)
    stopped = one(lines, STOPPED, "game stopped", errs)
    if loaded and measured and measured[0] < loaded[0]:
        errs.append("measured line before the game load")
    if measured and stopped and stopped[0] < measured[0]:
        errs.append("stop before the measured line")
    if stopped and stopped[1].group(1) != STOP:
        errs.append(f"stop at frame {stopped[1].group(1)}, expected {STOP}")

    windows = {}
    stats, tasks = find(lines, STAT), find(lines, TASKS)
    names = [m.group(1) for _, m in stats]
    if sorted(names) != sorted(RANGES) or sorted(m.group(1) for _, m in tasks) != sorted(RANGES):
        errs.append(f"ranges: STAT {names}, TASKS {[m.group(1) for _, m in tasks]}, "
                    f"expected {list(RANGES)} once each")
    t = {m.group(1): dict(re.findall(r"(\S+)=([\d.]+)", m.group(2))) for _, m in tasks}
    for i, m in tasks:
        if (measured and i < measured[0]) or (stopped and i > stopped[0]):
            errs.append(f"range {m.group(1)} TASKS outside the measured lines")
    for i, m in stats:
        r = m.group(1)
        frames = int(m.group(3))
        if r in FRAMES and frames != FRAMES[r]:
            errs.append(f"range {r}: {frames} frames, expected {FRAMES[r]}")
        if measured and i < measured[0]:
            errs.append(f"range {r} before the measured line")
        if stopped and i > stopped[0]:
            errs.append(f"range {r} after the stop")
        tr = t.get(r, {})
        if "main" not in tr or "pcsx_gpu" not in tr:
            errs.append(f"range {r}: no main/pcsx_gpu in TASKS")
        windows[r] = (float(m.group(2)), frames, float(tr.get("main", "nan")),
                      float(tr.get("pcsx_gpu", "nan")))
    return errs, windows


def stop_line(lines, pattern, name, errs, need=True):
    """the match of a line printed once at the stop, between the last range and the stop"""
    found = find(lines, pattern)
    if not found:
        if need:
            errs.append(f"no {name} line")
        return None
    if len(found) != 1:
        errs.append(f"{len(found)} {name} lines, expected 1")
    i, m = found[-1]
    last = max([j for j, _ in find(lines, STAT)] + [-1])
    stopped = find(lines, STOPPED)
    if i < last or (stopped and i > stopped[-1][0]):
        errs.append(f"{name} line not at the stop")
    return m


def infer(lines, caller=0):
    """the policy that the placement lines of a log claim, for the emulator
    task on CPU caller"""
    split = find(lines, SPLIT_WORKER)
    if split:
        return "split" if int(split[0][1].group(1)) != caller else "split-same"
    worker = find(lines, WORKER)
    if worker:
        return "cpu" + worker[0][1].group(1)
    if find(lines, CHECK_CORE) or find(lines, STATS) or find(lines, SPLIT):
        return "caller"
    return "base"


def placement(lines, policy, min_stack=1024, split_min=4, caller=0):
    """(errors, facts) of the placement, decoding and split lines for policy,
    with the emulator task on CPU caller"""
    errs, facts = [], {}
    worker_policy = policy in ("cpu0", "cpu1")
    split_policy = policy in ("split", "split-same")

    # Placement: the worker start line and the core of the boot check (before the game)
    started, split_started = find(lines, WORKER), find(lines, SPLIT_WORKER)
    if find(lines, WORKER_FAIL):
        errs.append("worker not started")
    # The check runs on the worker for cpu0/cpu1, else on the caller.
    want = int(policy[-1]) if worker_policy else caller
    if worker_policy:
        if len(started) != 1 or int(started[0][1].group(1)) != want:
            errs.append(f"worker core lines {[int(m.group(1)) for _, m in started]}, expected [{want}]")
    elif started:
        errs.append(f"worker started for policy {policy}")
    split_core = 1 - caller if policy == "split" else caller
    if split_policy:
        cores = [int(m.group(1)) for _, m in split_started]
        if cores != [split_core]:
            errs.append(f"split worker core lines {cores}, expected [{split_core}]")
    elif split_started:
        errs.append(f"split worker started for policy {policy}")
    # A worker starts before the checks and the game
    first = min([i for i, _ in find(lines, CHECK_CORE) + find(lines, LOADING)] + [len(lines)])
    if any(i > first for i, _ in started + split_started):
        errs.append("worker start line after a check or the game load")
    if split_policy:
        # The emulator task checks first; a split worker on the other core then
        cores = [int(m.group(1)) for _, m in find(lines, CHECK_CORE)]
        expect = [caller, 1 - caller] if policy == "split" else [caller]
        facts["check_cores"] = cores
        if cores != expect:
            errs.append(f"check cores {cores}, expected {expect}")
    elif policy != "base":
        core = one(lines, CHECK_CORE, "check core", errs)
        if core:
            facts["check_core"] = int(core[1].group(1))
            if facts["check_core"] != want:
                errs.append(f"check on CPU{facts['check_core']}, expected CPU{want}")
            passed = find(lines, PIE_PASS) + find(lines, PIE_FAIL)
            if not passed or core[0] > passed[0][0]:
                errs.append("check core line not before the PIE check line")
    elif find(lines, CHECK_CORE):
        errs.append("check core line in a base log")

    m = stop_line(lines, STATS, "decoding count", errs, need=policy != "base")
    if m and policy == "base":
        errs.append("decoding count in a base log")
    elif m:
        on_worker, direct, wait, stack = (int(x) for x in m.groups())
        facts.update(worker_jobs=on_worker, direct=direct, wait_cycles=wait, stack_free=stack)
        if worker_policy:
            if on_worker == 0 or direct != 0 or wait == 0:
                errs.append(f"policy {policy}: {on_worker} worker jobs, {direct} direct, wait {wait}")
            if stack < max(min_stack, 1):
                errs.append(f"worker stack free {stack} < {max(min_stack, 1)}")
        elif split_policy:
            if direct == 0:
                errs.append(f"policy {policy}: no direct jobs")
            # The counts start after the boot checks: a wait needs a split.
            if policy == "split-same" and wait:
                errs.append(f"split-same: wait {wait} cycles without a split")
            if stack < max(min_stack, 1):
                errs.append(f"worker stack free {stack} < {max(min_stack, 1)}")
        elif on_worker or wait or stack or direct == 0:
            errs.append(f"policy {policy}: {on_worker} worker jobs, {direct} direct, wait {wait}, "
                        f"stack {stack}")

    m = stop_line(lines, SPLIT, "split count", errs, need=split_policy)
    if m and not split_policy:
        errs.append(f"split count in a {policy} log")
    elif m:
        done, *rest = (int(x) for x in m.groups())
        fallback = dict(zip(SPLIT_REASONS, rest[:6]))
        caller, worker = rest[6:]
        facts.update(split=done, fallback=fallback, blocks=(caller, worker))
        on_worker, direct = facts.get("worker_jobs"), facts.get("direct")
        if direct is not None and done + sum(fallback.values()) > direct:
            errs.append(f"{done} splits and {sum(fallback.values())} fallbacks > {direct} direct jobs")
        if policy == "split":
            if done == 0:
                errs.append("no split DMA")
            if on_worker is not None and on_worker != done:
                errs.append(f"{on_worker} worker jobs, {done} splits")
            if caller + worker < split_min * done:
                errs.append(f"{caller + worker} blocks < {split_min} x {done} splits")
            # Parallel evidence: both tasks decoded blocks
            if not caller or not worker:
                errs.append(f"no blocks on both tasks: {caller} caller, {worker} worker")
            if done and not facts.get("wait_cycles"):
                errs.append(f"{done} splits without wait cycles")
        else:
            others = {k: v for k, v in fallback.items() if k not in ("small", "core") and v}
            if done or on_worker or caller or worker or others:
                errs.append(f"split-same: {done} splits, {on_worker} worker jobs, blocks "
                            f"{caller}/{worker}, fallbacks {others}")
            if not fallback["core"]:
                errs.append("split-same: no core fallback")
    return errs, facts


def check_run(lines, policy, checksum, pc, min_stack, max_c, split_min=4, caller=0):
    """(errors, facts) for one log"""
    errs, w = integrity(lines)
    facts = {"windows": w}
    e, f = placement(lines, policy, min_stack, split_min, caller)
    errs += e
    facts.update(f)

    m = stop_line(lines, COUNTS, "RGB24 count", errs)
    if m:
        facts["vector"], facts["c"] = int(m.group(1)), int(m.group(2))
        if facts["vector"] == 0:
            errs.append("no vector blocks")
        if facts["c"] > max_c:
            errs.append(f"{facts['c']} C blocks, at most {max_c}")

    m = stop_line(lines, SUM, "output sum", errs, need=checksum)
    if m:
        facts["bytes"], facts["sum"] = int(m.group(1)), m.group(2)
        if not checksum:
            errs.append("output sum in a checksum-off log")
        elif facts["bytes"] == 0:
            errs.append("output sum of no output")

    headers = find(lines, PC)
    if pc:
        keys = [(m.group(1), int(m.group(2))) for _, m in headers]
        for r in RANGES:
            for cpu in (0, 1):
                n = keys.count((r, cpu))
                if n != 1:
                    errs.append(f"{n} PC headers {r} cpu{cpu}, expected 1")
        if len(keys) != 4:
            errs.append(f"{len(keys)} PC headers, expected 4")
        for _, m in headers:
            if not int(m.group(3)):
                errs.append(f"no PC samples {m.group(1)} cpu{m.group(2)}")
    elif headers:
        errs.append("PC header lines in a sampler-off log")
    return errs, facts


def cmd_run(a):
    errs, facts = check_run(read(a.log), a.policy, a.checksum == "on", a.pc == "on",
                            a.min_stack, a.max_c, a.split_min, a.caller_core)
    w = facts.pop("windows")
    caller = f", caller CPU{a.caller_core}" if a.caller_core else ""
    print(f"{a.log}: policy {a.policy}{caller}, checksum {a.checksum}, pc {a.pc}")
    for k, v in facts.items():
        print(f"  {k}: {v}")
    for r in RANGES:
        if r in w:
            print(f"  {r}: frame {w[r][0]:.3f} main {w[r][2]} gpu {w[r][3]}")
    for e in errs:
        print("  FAIL " + e)
    print("  PASS" if not errs else f"  {len(errs)} failed")
    return 1 if errs else 0


def validate(path, caller=0):
    """(errors, policy, placement facts): integrity, and the placement lines
    against the policy they claim"""
    lines = read(path)
    errs, _ = integrity(lines)
    policy = infer(lines, caller)
    e, facts = placement(lines, policy, caller=caller)
    return errs + e, policy, facts


def invalid(paths, caller=0):
    """{path: (policy, facts)}, or None after printing the errors of any log"""
    out, bad = {}, False
    for path in paths:
        errs, policy, facts = validate(path, caller)
        for e in errs:
            print(f"FAIL {path}: {e}")
        bad |= bool(errs)
        out[path] = (policy, facts)
    if bad:
        print("invalid run log: no comparison")
        return None
    return out


def cmd_sums(a):
    if len(a.logs) < 2:
        print("FAIL: at least two logs")
        return 1
    valid = invalid(a.logs, a.caller_core)
    if valid is None:
        return 1
    rows = {}
    bad = []
    for path in a.logs:
        errs = []
        policy, facts = valid[path]
        s = stop_line(read(path), SUM, "output sum", errs)
        if "direct" not in facts:
            errs.append(f"policy {policy}: no decoding count")
        if s and int(s.group(1)) == 0:
            errs.append("output sum of no output")
        if errs:
            bad += [f"{path}: {e}" for e in errs]
            continue
        # A split worker job is a part of a direct job.
        split = policy in ("split", "split-same")
        jobs = facts["direct"] + (0 if split else facts["worker_jobs"])
        if not jobs:
            bad.append(f"{path}: no DMA jobs")
        rows[path] = (s.group(2), jobs, s.group(1), policy)
    if not bad:
        for path, row in rows.items():
            print(f"{path}: policy {row[3]}, sum {row[0]}, jobs {row[1]}, bytes {row[2]}")
        for i, name in enumerate(("sums", "DMA job counts", "byte counts")):
            if len({r[i] for r in rows.values()}) != 1:
                bad.append(f"{name} differ")
    for b in bad:
        print("FAIL " + b)
    print("PASS: sums, jobs and bytes equal" if not bad else "FAIL")
    return 1 if bad else 0


def cmd_pair(a):
    paths = (a.base, a.cand)
    if invalid(paths, a.caller_core) is None:
        return 1
    logs = [read(p) for p in paths]
    bad = []
    for path, lines in zip(paths, logs):
        if find(lines, SUM):
            bad.append(f"{path}: checksum on")
        if find(lines, PC):
            bad.append(f"{path}: PC sampler lines")
    if bad:
        for b in bad:
            print("FAIL " + b)
        print("not a timing pair")
        return 1
    wb, wc = integrity(logs[0])[1], integrity(logs[1])[1]
    for r in RANGES:
        parts = []
        for name, k, fmt in (("frame", 0, "{:.3f}"), ("main", 2, "{:.2f}"), ("gpu", 3, "{:.2f}")):
            b, c = wb[r][k], wc[r][k]
            parts.append(f"{name} {fmt.format(b)} -> {fmt.format(c)} ({c - b:+.3f})")
        print(f"{r}: " + ", ".join(parts))
    return 0


PART = re.compile(r"^  (\w+)\s+(\d+)\s+[\d.]+%$")
FUNC = re.compile(r"^  (\S+) \[(\S+?)\]?\s+(\w+)\s+([\d.]+)%$")
SECTION = re.compile(r"^(\S+) cpu(\d): (\d+) samples")
DECODE = ("rl2blk",)
CONVERT = ("putquadrgb24", "yuv2rgb24", "yuv2rgb24_c", "mdec_rgb24", "mdec_rgb24_esp_pie",
           "yuv2rgb15", "putquadrgb15")


def profile(lines):
    """{(range, cpu): (samples, {part: samples}, {function: share})}"""
    out, key = {}, None
    for line in lines:
        m = SECTION.match(line)
        if m:
            key = (m.group(1), int(m.group(2)))
            out[key] = (int(m.group(3)), {}, {})
            continue
        if key is None:
            continue
        m = PART.match(line)
        if m:
            out[key][1][m.group(1)] = int(m.group(2))
            continue
        m = FUNC.match(line)
        if m:
            out[key][2][m.group(1)] = float(m.group(4))
    return out


def cmd_placement(a):
    prof = profile(read(a.profile))
    other = 1 - a.core
    bad = []
    for r in RANGES:
        if (r, a.core) not in prof or (r, other) not in prof:
            bad.append(f"range {r}: no cpu{a.core}/cpu{other} section")
            continue
        here, there = prof[(r, a.core)], prof[(r, other)]
        mdec, mdec_other = here[1].get("mdec", 0), there[1].get("mdec", 0)
        print(f"{r}: mdec cpu{a.core} {mdec}, cpu{other} {mdec_other} samples")
        if not mdec:
            bad.append(f"range {r}: no mdec samples on cpu{a.core}")
        if mdec_other * 10 >= max(mdec, 1):
            bad.append(f"range {r}: cpu{other} mdec {mdec_other} not under a tenth of {mdec}")
        for name, group in (("decode", DECODE), ("conversion", CONVERT)):
            if not any(here[2].get(f) for f in group):
                bad.append(f"range {r}: no {name} function on cpu{a.core}")
    for b in bad:
        print("FAIL " + b)
    print("PASS" if not bad else "FAIL")
    return 1 if bad else 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--policy", required=True,
                   choices=("base", "caller", "cpu0", "cpu1", "split", "split-same"))
    r.add_argument("--checksum", required=True, choices=("on", "off"))
    r.add_argument("--pc", required=True, choices=("on", "off"))
    r.add_argument("--min-stack", type=int, default=1024,
                   help="least free worker stack in bytes (worker and split policies)")
    r.add_argument("--split-min", type=int, default=4,
                   help="MDEC_SPLIT_MIN of the build (mdec_split.h)")
    r.add_argument("--max-c", type=int, default=0, help="most C-converted RGB24 blocks")
    r.add_argument("log")
    caller_help = "core of the emulator task (main task; default 0)"
    r.add_argument("--caller-core", type=int, default=0, choices=(0, 1), help=caller_help)
    s = sub.add_parser("sums")
    s.add_argument("--caller-core", type=int, default=0, choices=(0, 1), help=caller_help)
    s.add_argument("logs", nargs="+")
    q = sub.add_parser("pair")
    q.add_argument("--caller-core", type=int, default=0, choices=(0, 1), help=caller_help)
    q.add_argument("base")
    q.add_argument("cand")
    q = sub.add_parser("placement")
    q.add_argument("--core", type=int, required=True, choices=(0, 1))
    q.add_argument("profile")
    a = p.parse_args(argv)
    return {"run": cmd_run, "sums": cmd_sums, "pair": cmd_pair,
            "placement": cmd_placement}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
