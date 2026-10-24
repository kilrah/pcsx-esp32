#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure several saved scenes on the P4 Nano with one boot per game.

Scenes come from a JSON list (name, game folder in /sdcard/roms, slot, warmup,
frames, optional expect or expect_crc: the stop-picture game CRC, optional
stop_at: the frame since boot to stop at) or from the state catalog
with --catalog and --pick GAME:SLOT. For each scene the tool stops the game
(with stop_at or --stop-at, once it reaches that frame: a lower bound, so the
frames before the load are nearly the same in every leg; the actual stop is
reported as load_frame; a stopped game is resumed first, and a game already
past it fails before any resume, stop or load; scenes of one boot need
increasing stop_at values),
loads the slot, sends "measure WARMUP FRAMES", waits for the stop at the range
end and reads the picture CRCs with "screencrc". Nothing else is sent while a
range runs. A scene fails (exit status 2) when its report does not match the
request or lacks a line, or when its stop picture differs from expect."""

import argparse
import datetime
import importlib.util
import json
import math
from pathlib import Path
import re
import sys
import time

# Next to this script; also found when Python runs with -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import p4_serial
import p4_shots

ANSI = re.compile(r"\x1b\[[0-9;]*m")
# Boot lines kept in the results: build, P4 Nano identity and the game.
BOOT = ("app_init: ELF file SHA256", "p4_nano: PSRAM", "p4_nano_lcd: ST7789",
        "p4_nano: SD card mounted", "p4_nano: Game: ", "p4_nano: Game source: ",
        "pcsx: Game loaded")
NOT_WARNING = re.compile(r"pcsx_profile: \d+-\d+ (disturbed by|interrupted)")
FATAL = ("Guru Meditation", "abort()", "Rebooting")
PROFILE = re.compile(r"pcsx_profile: (\d+)-(\d+) (.*)$")
MEASURE = re.compile(r"pcsx_profile: Measure \d+: frames (\d+)-(\d+)$")
KINDS = ("STAT", "SPLIT", "TASKS", "JIT", "CRC", "OUTPUT", "GPU_YIELD", "GPU_WAIT", "FRAMES")
# Lines that each range report has, with their values.
REQUIRED = {"STAT": ("frame_ms", "speed", "frames"), "SPLIT": ("run",), "TASKS": ("all",),
            "JIT": ("code", "flushes", "compiles"), "CRC": ("vram", "ram")}


def parse_scenes(data):
    scenes = []
    if not isinstance(data, list) or not data:
        raise ValueError("The scene list must be a non-empty JSON list")
    for i, scene in enumerate(data):
        try:
            item = {"name": str(scene["name"]), "game": str(scene["game"]),
                    "slot": int(scene["slot"]), "warmup": int(scene.get("warmup", 256)),
                    "frames": int(scene.get("frames", 1024))}
            expect = scene.get("expect", scene.get("expect_crc"))
            if expect:
                item["expect"] = str(expect).lower()
            if "stop_at" in scene:
                item["stop_at"] = int(scene["stop_at"])
        except (KeyError, TypeError, ValueError) as error:
            raise ValueError(f"scene {i}: {error!r}") from None
        if not 0 <= item["slot"] <= 9 or item["warmup"] < 0 or item["frames"] <= 0 \
                or "/" in item["game"] or not item["game"] \
                or not re.fullmatch(r"[0-9a-f]{8}", item.get("expect", "00000000")) \
                or item.get("stop_at", 0) < 0:
            raise ValueError(f"scene {i}: invalid slot, frames, game or expect")
        scenes.append(item)
    return scenes


def parse_catalog(text):
    """Entries of the state catalog: cue, folder, slot, warmup, window, expect."""
    entries, folders = [], {}
    for line in text.splitlines():
        cells = [c.strip() for c in line.split("|")]
        if len(cells) < 10 or not cells[1].isdigit():
            continue
        match = re.match(r"(.+?\.cue)(?:\s*\(folder \"([^\"]+)\"\))?", cells[0])
        if not match:
            continue
        cue = match[1]
        folder = folders.setdefault(cue, match[2] or cue[:-4])
        window = re.search(r"\b(\d+)-(\d+)\b", cells[8])
        expect = re.search(r"game-row CRC ([0-9a-f]{8})", cells[8])
        entries.append({"cue": cue, "folder": folder, "slot": int(cells[1]),
                        "warmup": int(cells[7]) if cells[7].isdigit() else None,
                        "window": [int(window[1]), int(window[2])] if window else None,
                        "expect": expect[1] if expect else None})
    return entries


def pick(entries, spec):
    """The catalog scene for GAME:SLOT; GAME starts a folder or CUE name."""
    game, _, slot = spec.rpartition(":")
    if not game or not slot.isdigit():
        raise ValueError(f"Use GAME:SLOT, not {spec!r}")
    found = [e for e in entries if e["slot"] == int(slot) and
             (e["folder"].lower().startswith(game.lower()) or e["cue"].lower().startswith(game.lower()))]
    if len({e["folder"] for e in found}) != 1:
        raise ValueError(f"{spec}: {len(found)} catalog entries")
    entry = found[0]
    if not entry["window"]:
        raise ValueError(f"{spec}: no measured window in the catalog")
    start, end = entry["window"]
    scene = {"name": f"{entry['folder']} slot {entry['slot']}", "game": entry["folder"],
             "slot": entry["slot"], "warmup": start, "frames": end - start}
    if entry["expect"]:
        scene["expect"] = entry["expect"]
    return scene


def fields(text):
    """Numbers of "key=value" pairs; slashes give the first value."""
    out = {}
    for item in text.split():
        if "=" in item:
            key, value = item.split("=", 1)
            value = value.split("/")[0].rstrip("%")
            try:
                out[key] = float(value) if "." in value else int(value)
            except ValueError:
                out[key] = value
    return out


def key(kind):
    return "state_crc" if kind == "CRC" else kind.lower()


def parse_range(lines, start, end):
    """Report of the range start-end from its log lines. "errors" lists what
    keeps it from being one complete report of that range."""
    result = {"range": None, "disturbed": [], "interrupted": False, "lines": [], "errors": []}
    errors = result["errors"]
    measured = [[int(m[1]), int(m[2])] for m in map(MEASURE.search, lines) if m]
    if len(measured) == 1:
        result["range"] = measured[0]
    if measured != [[start, end]]:
        errors.append(f"measured {measured or 'nothing'}, requested {start}-{end}")
    for line in lines:
        match = PROFILE.search(line)
        if not match:
            continue
        rest = match[3]
        result["lines"].append(rest)
        kind, _, text = rest.partition(" ")
        if [int(match[1]), int(match[2])] != [start, end]:
            errors.append(f"report of {match[1]}-{match[2]}: {kind}")
        elif rest.startswith("disturbed by "):
            result["disturbed"].append(rest[len("disturbed by "):].split(" ")[0])
        elif rest.startswith("interrupted"):
            result["interrupted"] = True
            errors.append("interrupted")
        elif rest.startswith("exceeds"):
            errors.append(rest)
        elif kind in KINDS and key(kind) in result:
            errors.append(f"repeated {kind} line")
        elif kind == "CRC":
            result["state_crc"] = dict(item.split("=", 1) for item in text.split() if "=" in item)
        elif kind in KINDS:
            text = text.replace(" ms/frame", "").replace(", all=", " all=")
            result[kind.lower()] = fields(text)
    for kind, names in REQUIRED.items():
        values = result.get(key(kind))
        if values is None:
            errors.append(f"no {kind} line")
        elif not all(re.fullmatch(r"[0-9a-f]{8}", values.get(name, "")) if kind == "CRC"
                     else isinstance(values.get(name), (int, float))
                     and math.isfinite(values[name]) for name in names):
            errors.append(f"{kind} line without {', '.join(names)}")
    frames = result.get("stat", {}).get("frames")
    if frames is not None and frames != end - start:
        errors.append(f"STAT frames={frames}, requested {end - start}")
    return result


class Board:
    def __init__(self, device, clock=time.monotonic, log=None, sleep=time.sleep):
        self.device = device
        self.clock = clock
        self.sleep = sleep
        self.pending = b""
        self.queue = []
        self.log = log
        self.boots = []

    def send(self, command):
        data = b"\n" + command.encode() + b"\n"
        if self.device.write(data) != len(data):
            raise RuntimeError("Short serial write")
        self.device.flush()

    def lines(self):
        data = self.device.read(4096)
        if not data:
            return []
        *lines, self.pending = (self.pending + data).split(b"\n")
        if len(self.pending) > 65536:
            raise RuntimeError("Unterminated console output")
        out = [ANSI.sub("", raw.decode("utf-8", "replace")).strip() for raw in lines]
        if self.log:
            self.log.writelines(line + "\n" for line in out)
        return out

    def wait(self, done, timeout, failures=()):
        """Lines up to the first one where done() is true; later lines stay queued."""
        seen = []
        end = self.clock() + timeout
        while self.clock() < end:
            if not self.queue:
                self.queue = self.lines()
            while self.queue:
                line = self.queue.pop(0)
                seen.append(line)
                if any(text in line for text in FATAL + tuple(failures)):
                    raise RuntimeError(line)
                if done(line):
                    return seen
        raise TimeoutError(f"No reply within {timeout} s (check the baud rate)")

    def command(self, command, expect, timeout, failures=()):
        self.device.reset_input_buffer()
        self.pending = b""
        self.queue = []
        self.send(command)
        return self.wait(lambda line: expect in line, timeout, failures)

    def info(self):
        """Build version, ELF SHA256 prefix, app partition, game CUE and its source."""
        lines = self.command("info", "p4_nano: Game source: ", 10)
        build = next((l for l in lines if "p4_nano: Build " in l), "")
        match = re.search(r"Build (\S+) ELF ([0-9a-f]+)", build)
        part = next((l for l in lines if "p4_nano: App partition " in l), "")
        part = part.split("p4_nano: App partition ", 1)[1] if part else None
        cue = next((l.split("p4_nano: Game: ", 1)[1] for l in lines if "p4_nano: Game: " in l), None)
        return {"version": match[1] if match else None, "elf": match[2] if match else None,
                "partition": part, "cue": cue,
                "source": lines[-1].split("p4_nano: Game source: ", 1)[1]}

    def boot(self, timeout, folder=None):
        """Waits for a boot to load a game; keeps its build and identity lines."""
        lines = self.wait(lambda line: "pcsx: Loading /sdcard/roms/" in line, timeout)
        if folder and f"/sdcard/roms/{folder}/" not in lines[-1]:
            raise RuntimeError(f"Loaded another game: {lines[-1]}")
        lines += self.wait(lambda line: "Game loaded" in line, timeout)
        self.boots.append([l[l.index(k):] for l in lines for k in BOOT if k in l])

    def reset(self, timeout):
        """Resets the chip as esptool does; DTR stays off so it runs the app."""
        self.device.dtr = False
        self.device.rts = True
        self.sleep(0.1)
        self.device.rts = False
        self.queue = []
        self.pending = b""
        self.boot(timeout)

    def switch_game(self, folder, timeout):
        """Chooses the folder for the next boot and waits for its game."""
        self.command(f"game {folder}", "Game folder", 10, ("No CUE file", "Cannot write"))
        self.boot(timeout, folder)

    def clear_game(self, timeout):
        """The saved folder after the run; a leftover choice is removed."""
        line = self.command("game", "Game folder: ", 10)[-1]
        saved = line.split("Game folder: ", 1)[1]
        if saved != "default":
            self.command("game -", "Game folder", 10, ("Cannot write",))
            self.boot(timeout)
        return saved

    def stop(self, timeout, at=None):
        """Stops the game; returns its frame count. With at, the game first runs
        to that frame count (a stopped game is resumed); the stop lands a few
        frames later."""
        if at is not None:
            running, frames = self.state()
            # Checked before any resume, stop or load.
            if frames > at:
                raise RuntimeError(f"Frame {frames} is past stop_at {at}")
            if not running and frames < at:
                self.command("resume", "Game resumed at frame", 10)
            end = self.clock() + timeout + (at - frames) / 20
            while frames < at:
                if self.clock() >= end:
                    raise TimeoutError(f"Frame {at} not reached")
                # About 50 frames per second; poll more often near the frame.
                self.sleep(min(1.0, (at - frames) / 100))
                frames = self.frames()
        self.send("stop")
        end = self.clock() + timeout
        while self.clock() < end:
            line = self.command("status", "Game state: ", 10)[-1]
            if "Game state: stopped" in line:
                return int(re.search(r"frames=(\d+)", line)[1])
        raise TimeoutError("The game did not stop")

    def state(self):
        """True while running, and the frame count."""
        line = self.command("status", "Game state: ", 10)[-1]
        return "Game state: running" in line, int(re.search(r"frames=(\d+)", line)[1])

    def frames(self):
        return self.state()[1]

    def measure(self, scene, timeout):
        # A load keeps the frame count; the warm-up starts with the next frame.
        stopped = self.stop(30, scene.get("stop_at"))
        start = stopped + scene["warmup"]
        end = start + scene["frames"]
        load = self.command(f"load {scene['slot']}", "pcsx_state: State loaded: ", 60,
                            (f"State load slot {scene['slot']} failed", "State request busy"))
        lines = self.command(f"measure {scene['warmup']} {scene['frames']}",
                             "Game stopped at frame", timeout, ("Measure busy", "Use measure"))
        report = parse_range(lines, start, end)
        report["load"] = load[-1].split("State loaded: ", 1)[1]
        report["load_line"] = load[-1][load[-1].index("pcsx_state: "):]
        report["stop_frame"] = int(re.search(r"Game stopped at frame (\d+)", lines[-1])[1])
        report["load_frame"] = stopped
        if report["stop_frame"] != end:
            report["errors"].append(f"stopped at frame {report['stop_frame']}, not {end}")
        report["warnings"] = [l for l in lines if re.match(r"[EW] \(\d+\) ", l)
                              and not NOT_WARNING.search(l)]
        line = self.command("screencrc", "SCREENCRC ", 30, ("Screen CRC failed",))[-1]
        report["picture_crc"] = dict(item.split("=", 1) for item in
                                     line[line.index("SCREENCRC ") + 10:].split() if "=" in item)
        if "expect" in scene:
            report["expect_ok"] = report["picture_crc"].get("game") == scene["expect"]
        return report


def run(board, scenes, game_timeout, measure_timeout, picture=None, reset=False, results=None):
    """Update results after each scene, preserving them if a later step fails."""
    results = {} if results is None else results
    results.update(build=None, started=datetime.datetime.now().isoformat(timespec="seconds"),
                   scenes=[], boots=board.boots)
    if reset:
        board.reset(game_timeout)
    build = board.info()
    results["build"] = {k: build[k] for k in ("version", "elf", "partition")}
    game = build
    for scene in scenes:
        if not game["cue"] or f"/sdcard/roms/{scene['game']}/" not in game["cue"]:
            board.switch_game(scene["game"], game_timeout)
            game = board.info()
            if game["elf"] != build["elf"]:
                raise RuntimeError(f"Another build after the game change: {game['elf']}")
        report = board.measure(scene, measure_timeout(scene))
        report.update(cue=game["cue"], game_source=game["source"])
        if picture:
            report["picture"] = picture(scene, report)
        results["scenes"].append({**scene, **report})
    results["game_file"] = board.clear_game(game_timeout)
    return results


def picture_saver(board, shot, folder, tag=None, timeline=None):
    """Saves each stop picture as PNG. With a timeline folder, a scene that
    repeats a game CRC of this run is not archived again: its picture differs
    only in the status bars. A picture still damaged after its attempts
    leaves picture_error in the scene."""
    archived = set()

    def picture(scene, report):
        failures = []
        try:
            width, height, data = shot.receive(
                lambda: board.command("screenshot", "SCREENSHOT_END", 60, ("Screenshot failed",)),
                failed=lambda attempt, error: failures.append(f"attempt {attempt}: {error}"))
        except (ValueError, TimeoutError):
            report["picture_error"] = "; ".join(failures)
            return None
        if failures:
            report["picture_retries"] = failures
        path = folder / (re.sub(r"[^\w.-]+", "-", scene["name"]) + ".png")
        path.write_bytes(shot.png(width, height, shot.rgb565_to_rgb(data, width, height)))
        game = report["picture_crc"].get("game")
        if timeline and game not in archived:
            archived.add(game)
            p4_shots.archive(path, f"{tag}-{scene['name']}", timeline)
        return str(path)

    return picture


def failures(results):
    """Scenes with an incomplete or mismatched report, or another stop picture."""
    return [r for r in results["scenes"] if r["errors"] or r.get("expect_ok") is False]


def table(results):
    def number(values, name, width, digits):
        value = values.get(name)
        return f"{value:{width}.{digits}f}" if isinstance(value, (int, float)) else "-".rjust(width)

    rows = [f"build {results['build']['version']} ELF {results['build']['elf']}"
            f" app partition {results['build'].get('partition')}",
            "scene                     frame_ms speed%   main    gpu game CRC  check  disturbed"]
    for r in results["scenes"]:
        stat, tasks = r.get("stat", {}), r.get("tasks", {})
        check = "BAD" if r["errors"] else {True: "ok", False: "DIFF"}.get(r.get("expect_ok"), "-")
        rows.append(f"{r['name'][:24]:24s} {number(stat, 'frame_ms', 9, 3)} {number(stat, 'speed', 6, 1)}"
                    f" {number(tasks, 'main', 6, 2)} {number(tasks, 'pcsx_gpu', 6, 2)}"
                    f" {r['picture_crc'].get('game', '-'):8s}  {check:5s}  "
                    + (",".join(r["disturbed"]) or "-") + ("  interrupted" if r["interrupted"] else ""))
    return "\n".join(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("scenes", type=Path, nargs="?", help="JSON list of scenes")
    parser.add_argument("--catalog", type=Path, help="state catalog for --pick")
    parser.add_argument("--pick", action="append", default=[], metavar="GAME:SLOT",
                        help="a catalog scene; GAME starts a folder or CUE name")
    parser.add_argument("--output", type=Path, help="JSON results (default: print only)")
    parser.add_argument("--log", type=Path, help="copy of the console lines")
    parser.add_argument("--pictures", type=Path, help="folder for stop pictures (PNG)")
    parser.add_argument("--game-timeout", type=float, default=120,
                        help="seconds from a game change to Game loaded")
    parser.add_argument("--stop-at", type=int, metavar="FRAME",
                        help="stop each scene's game once it reaches this frame since boot (scene "
                        "stop_at wins); later scenes of the same boot need their own larger stop_at")
    parser.add_argument("--reset", action="store_true",
                        help="reset the board first and keep its boot lines")
    p4_serial.add_arguments(parser)
    p4_shots.add_arguments(parser)
    args = parser.parse_args()
    try:
        scenes = parse_scenes(json.loads(args.scenes.read_text())) if args.scenes else []
        if args.pick:
            if not args.catalog:
                raise ValueError("--pick needs --catalog")
            entries = parse_catalog(args.catalog.read_text())
            scenes += parse_scenes([pick(entries, spec) for spec in args.pick])
        if not scenes:
            raise ValueError("No scenes: give a JSON file or --pick")
        if args.stop_at is not None:
            if args.stop_at < 0:
                raise ValueError("--stop-at must not be negative")
            for scene in scenes:
                scene.setdefault("stop_at", args.stop_at)
        baud = p4_serial.baud(args)
        timeline = p4_shots.folder(args)
        if timeline and not args.pictures:
            raise ValueError("--tag needs --pictures")
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if args.output and args.output.exists():
        parser.error(f"{args.output} already exists")

    import serial
    shot = None
    if args.pictures:
        args.pictures.mkdir(parents=True, exist_ok=True)
        spec = importlib.util.spec_from_file_location(
            "p4_screenshot", Path(__file__).resolve().parent / "p4-screenshot.py")
        shot = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(shot)
    log = open(args.log, "w", encoding="utf-8") if args.log else None
    results = {}
    try:
        # As with p4-state.py, leave DTR and RTS asserted together.
        with serial.Serial(args.port, baud, timeout=0.1) as device:
            board = Board(device, log=log)

            # About 10 frames per second at worst, plus the report.
            run(board, scenes, args.game_timeout,
                lambda s: 60 + (s["warmup"] + s["frames"]) / 10,
                picture_saver(board, shot, args.pictures, args.tag, timeline)
                if shot else None, args.reset, results)
    except (OSError, RuntimeError, TimeoutError, ValueError) as error:
        results["error"] = str(error)
    finally:
        if log:
            log.close()
        # Keep completed scenes when a later step fails.
        if args.output:
            args.output.write_text(json.dumps(results, indent=1) + "\n")
    if results.get("build"):
        print(table(results))
    for r in results.get("scenes", []):
        if "picture_error" in r:
            print(f"WARN {r['name']}: no picture ({r['picture_error']})", file=sys.stderr)
    if "error" in results:
        print(f"FAIL: {results['error']}", file=sys.stderr)
        return 1
    for r in failures(results):
        print(f"FAIL {r['name']}: " + "; ".join(r["errors"] or ["stop picture differs"]),
              file=sys.stderr)
    return 2 if failures(results) else 0


if __name__ == "__main__":
    sys.exit(main())
