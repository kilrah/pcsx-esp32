# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import base64
import datetime
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest
import zlib

REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("p4_measure", REPO / "tools/p4-measure.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)
shots = tool.p4_shots
spec = importlib.util.spec_from_file_location("p4_screenshot", REPO / "tools/p4-screenshot.py")
screenshot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(screenshot)


class Clock:
    def __init__(self):
        self.now = 0.0

    def __call__(self):
        return self.now


class Firmware:
    """Answers console commands as the P4 Nano console does."""

    def __init__(self, clock, game="Mr. Driller (USA)", folders=("Mr. Driller (USA)", "GT2")):
        self.clock = clock
        self.game = game
        self.elf = "3d14d40ce0a1b2c3"
        self.source = "CONFIG_PCSX_P4_GAME_DIR"
        self.saved = "default"
        self.folders = folders
        self.running = True
        self.frames = 100
        self.output = []
        self.commands = []
        self.measures = 0
        self.fail_load = False
        # Changes the report lines of a measure, up to the stop line.
        self.edit = None
        # Screenshots that lose a line.
        self.damaged_shots = 0

    def say(self, *lines):
        self.output += [f"\x1b[0;32mI ({int(self.clock.now * 1000)}) {line}\x1b[0m\r\n".encode()
                        for line in lines]

    def write(self, data):
        for command in data.decode().split("\n"):
            if command:
                self.commands.append(command)
                self.handle(command)
        return len(data)

    def boot(self):
        # Boot at 2 Mbps: the ROM line is garbled.
        self.output.append(b"\xe0\x80\xfe ESP-ROM\xff\r\n")
        self.say("app_init: ELF file SHA256:  3d14d40ce...", "p4_nano: PSRAM 32 MiB, free 31000 KiB",
                 "p4_nano_lcd: ST7789 320x240", "p4_nano: SD card mounted: SD32G, 30436 MiB",
                 f"p4_nano: Game: /sdcard/roms/{self.game}/{self.game}.cue",
                 f"p4_nano: Game source: {self.source}",
                 f"pcsx: Loading /sdcard/roms/{self.game}/{self.game}.cue",
                 "pcsx: Game loaded: 320x240, 60.00 Hz")
        self.running, self.frames = True, 0

    def handle(self, command):
        if command == "info":
            self.say(f"p4_nano: Build 889d6de3 ELF {self.elf}",
                     "p4_nano: App partition factory at 0x10000, 4096 KiB",
                     f"p4_nano: Game: /sdcard/roms/{self.game}/{self.game}.cue",
                     f"p4_nano: Game source: {self.source}")
        elif command == "screenshot":
            data = bytes(range(256)) * 600
            text = base64.b64encode(data).decode()
            self.output.append(f"SCREENSHOT_BEGIN 320 240 RGB565LE 153600 "
                               f"{zlib.crc32(data):08x}\r\n".encode())
            lines = [f"SS {text[i:i + 76]}\r\n".encode() for i in range(0, len(text), 76)]
            if self.damaged_shots:
                self.damaged_shots -= 1
                del lines[100]
            self.output += lines
            self.output.append(b"SCREENSHOT_END\r\n")
        elif command == "game":
            self.say(f"p4_nano: Game folder: {self.saved}", *(f"p4_nano:   {f}" for f in self.folders))
        elif command == "game -":
            self.saved = "default"
            self.say("p4_nano: Game folder default; restarting")
            self.source = "CONFIG_PCSX_P4_GAME_DIR"
            self.game = self.folders[0]
            self.boot()
        elif command.startswith("game "):
            folder = command[5:]
            if folder not in self.folders:
                self.say(f"p4_nano: No CUE file in /sdcard/roms/{folder}")
                return
            self.game, self.source = folder, "/sdcard/game.txt (this boot)"
            self.say(f"p4_nano: Game folder {folder} for the next boot; restarting")
            self.boot()
        elif command == "stop":
            self.say("pcsx: Stop requested")
            if self.running:
                self.running = False
                self.say(f"pcsx: Game stopped at frame {self.frames}; send resume to continue")
        elif command == "resume":
            self.say("pcsx: Resume requested")
            if not self.running:
                self.running = True
                self.say(f"pcsx: Game resumed at frame {self.frames}")
        elif command == "status":
            self.say(f"pcsx: Game state: {'running' if self.running else 'stopped'}, "
                     f"frames={self.frames}")
        elif command.startswith("load "):
            if self.fail_load:
                self.say(f"pcsx: State load slot {command[5:]} failed: ESP_ERR_NOT_FOUND")
            else:
                self.say(f"pcsx_state: State loaded: /sdcard/states/ps1/{self.game}.state{command[5:]}")
        elif command.startswith("measure "):
            warmup, frames = map(int, command.split()[1:])
            self.measures += 1
            start = self.frames + warmup
            end = start + frames
            self.frames = end
            tag = f"pcsx_profile: {start}-{end} "
            self.say("pcsx: Resume requested", f"pcsx: Game resumed at frame {start - warmup}")
            if self.game == "GT2":
                self.output.append(f"W (1) {tag}disturbed by log\r\n".encode())
                self.output.append(b"\x1b[0;33mW (2) pcsx: CD read retry\x1b[0m\r\n")
            report = [f"pcsx_profile: Measure {self.measures}: frames {start}-{end}",
                      "pcsx_profile: Measured 1 frame ranges",
                      tag + f"STAT frame_ms=20.463 guest_fps=48.87 speed=81.4% cpu0=97% cpu1=78% "
                      f"frames={frames} video=1024 dupe=0 cd=N/A copy=0/0us",
                      tag + "SPLIT run=19.93 core=19.93 wait=0.15 ms/frame",
                      tag + "TASKS main=19.00 pcsx_gpu=15.27 IDLE1=4.56 Tmr Svc=0.00 ms/frame, "
                      "all=100.0% of 2 cores",
                      tag + "JIT code=180/8192KiB flushes=+0 compiles=+355",
                      tag + "CRC vram=00a1b2c3 ram=12345678 mdec=811c9dc5 mdec_bytes=0",
                      f"pcsx: Game stopped at frame {end}; send resume to continue"]
            self.say(*(self.edit(report) if self.edit else report))
            self.running = False
        elif command == "screencrc":
            self.say("p4_nano_lcd: SCREENCRC lcd=669a1aa7 game=cb4a882c rows=15-224")

    def flush(self):
        pass

    def reset_input_buffer(self):
        self.output.clear()

    def read(self, size):
        # Each read takes the port timeout and returns what has arrived, in parts.
        self.clock.now += 0.1
        data, self.output = b"".join(self.output[:64]), self.output[64:]
        return data


SCENES = [
    {"name": "md demo", "game": "Mr. Driller (USA)", "slot": 0, "warmup": 256, "frames": 1024,
     "expect": "cb4a882c"},
    {"name": "md title", "game": "Mr. Driller (USA)", "slot": 1, "frames": 384},
    {"name": "gt2 replay", "game": "GT2", "slot": 3, "warmup": 256, "frames": 512,
     "expect": "6d492048"},
]

CATALOG = """State catalog (owner: A). One line per state; "|" separates the fields:
CUE | slot | saved at | scene | picture | firmware | size | warm-up | window | status
Mr. Driller (USA).cue | 0 | 5427 | demo | p.png | 71008af6 | not logged | 256 | 256-1280; stop picture game-row CRC 6d492048 (E1) | ok
Mr. Driller (USA).cue | 1 | 2959 | title | p.png | 71008af6 | not logged | 256 | 256-640; stop picture game-row CRC d56ad86a (E1) | ok
GT2.cue (folder "Gran Turismo 2 - Arcade Mode") | 2 | 1005 | movie | p.png | x | not logged | 256 | for MDEC k checks; window not run yet | saved; game-row CRC d352c2c4
GT2.cue | 3 | 12303 | replay | p.png | x | not logged | 256 | 256-1280; stop picture game-row CRC c76edc4d (jit-diag) | ok
"""


class MeasureTest(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()

    def test_scenes(self):
        scenes = tool.parse_scenes(SCENES)
        self.assertEqual(scenes[1]["warmup"], 256)
        self.assertNotIn("expect", scenes[1])
        for bad in ([], {}, [{"name": "x"}], [{"name": "x", "game": "a/b", "slot": 0}],
                    [{"name": "x", "game": "g", "slot": 10}],
                    [{"name": "x", "game": "g", "slot": 0, "frames": 0}],
                    [{"name": "x", "game": "g", "slot": 0, "expect": "12"}]):
            with self.assertRaises(ValueError):
                tool.parse_scenes(bad)

    def test_catalog(self):
        entries = tool.parse_catalog(CATALOG)
        self.assertEqual(len(entries), 4)
        self.assertEqual(entries[3]["folder"], "Gran Turismo 2 - Arcade Mode")
        self.assertEqual(tool.pick(entries, "mr. driller:1"),
                         {"name": "Mr. Driller (USA) slot 1", "game": "Mr. Driller (USA)",
                          "slot": 1, "warmup": 256, "frames": 384, "expect": "d56ad86a"})
        self.assertEqual(tool.pick(entries, "Gran Turismo:3")["frames"], 1024)
        self.assertEqual(tool.pick(entries, "GT2.cue:3")["expect"], "c76edc4d")
        for spec in ("Gran Turismo:2", "Mr:7", "x", "GT2:x"):
            with self.assertRaises(ValueError):
                tool.pick(entries, spec)

    def test_run(self):
        firmware = Firmware(self.clock, game="Tekken 3")
        log = io.StringIO()
        results = tool.run(tool.Board(firmware, self.clock, log), tool.parse_scenes(SCENES),
                           30, lambda s: 60)
        # One game change per game, then stop, load, measure and screencrc per scene.
        # The final "game" query checks that no choice is left.
        self.assertEqual([c for c in firmware.commands if c.startswith("game")],
                         ["game Mr. Driller (USA)", "game GT2", "game"])
        self.assertEqual([c.split()[0] for c in firmware.commands
                          if not c.startswith(("game", "info"))],
                         ["stop", "status", "load", "measure", "screencrc"] * 3)
        self.assertEqual(firmware.commands.count("measure 256 1024"), 1)
        self.assertEqual(firmware.commands.count("measure 256 384"), 1)
        self.assertEqual(results["build"], {"version": "889d6de3", "elf": "3d14d40ce0a1b2c3",
                                            "partition": "factory at 0x10000, 4096 KiB"})
        self.assertEqual(results["game_file"], "default")
        self.assertEqual(len(results["boots"]), 2)
        self.assertEqual(results["boots"][1][0], "app_init: ELF file SHA256:  3d14d40ce...")
        self.assertEqual(results["boots"][1][5], "p4_nano: Game source: /sdcard/game.txt (this boot)")
        self.assertEqual(len(results["boots"][1]), 7)
        demo = results["scenes"][0]
        self.assertEqual(demo["range"], [256, 1280])
        self.assertEqual(demo["stat"]["frame_ms"], 20.463)
        self.assertEqual(demo["stat"]["speed"], 81.4)
        self.assertEqual(demo["tasks"]["main"], 19.0)
        self.assertEqual(demo["tasks"]["all"], 100.0)
        self.assertEqual(demo["jit"], {"code": 180, "flushes": 0, "compiles": 355})
        self.assertEqual(demo["state_crc"], {"vram": "00a1b2c3", "ram": "12345678",
                                             "mdec": "811c9dc5", "mdec_bytes": "0"})
        self.assertEqual(demo["load_line"],
                         "pcsx_state: State loaded: /sdcard/states/ps1/Mr. Driller (USA).state0")
        self.assertEqual(demo["stop_frame"], 1280)
        self.assertEqual(demo["errors"], [])
        self.assertEqual(demo["warnings"], [])
        self.assertEqual(results["scenes"][2]["warnings"], ["W (2) pcsx: CD read retry"])
        self.assertEqual(demo["picture_crc"], {"lcd": "669a1aa7", "game": "cb4a882c",
                                               "rows": "15-224"})
        self.assertEqual(demo["load"], "/sdcard/states/ps1/Mr. Driller (USA).state0")
        self.assertEqual(demo["cue"], "/sdcard/roms/Mr. Driller (USA)/Mr. Driller (USA).cue")
        self.assertEqual(demo["game_source"], "/sdcard/game.txt (this boot)")
        self.assertTrue(demo["expect_ok"])
        self.assertNotIn("expect_ok", results["scenes"][1])
        self.assertEqual(results["scenes"][2]["disturbed"], ["log"])
        self.assertFalse(results["scenes"][2]["expect_ok"])
        self.assertIn("SCREENCRC", log.getvalue())
        self.assertEqual([r["name"] for r in tool.failures(results)], ["gt2 replay"])
        text = tool.table(results)
        self.assertIn("gt2 replay", text)
        self.assertIn("DIFF", text)
        self.assertIn("ELF 3d14d40ce0a1b2c3", text)

    def test_reset_and_leftover_choice(self):
        class Lines(Firmware):
            def __setattr__(self, name, value):
                if name in ("dtr", "rts"):
                    self.lines_set.append((name, value))
                    if name == "rts" and not value:
                        self.boot()
                object.__setattr__(self, name, value)
        firmware = Lines(self.clock)
        firmware.lines_set = []
        firmware.saved = "GT2"
        sleeps = []
        board = tool.Board(firmware, self.clock, sleep=sleeps.append)
        results = tool.run(board, tool.parse_scenes(SCENES[:1]), 30, lambda s: 60, reset=True)
        self.assertEqual(firmware.lines_set, [("dtr", False), ("rts", True), ("rts", False)])
        self.assertEqual(sleeps, [0.1])
        # The leftover choice is reported and removed, with one more boot.
        self.assertEqual(results["game_file"], "GT2")
        self.assertIn("game -", firmware.commands)
        self.assertEqual(len(results["boots"]), 2)

    def test_expect_crc_name(self):
        scene = dict(SCENES[0])
        scene["expect_crc"] = scene.pop("expect")
        self.assertEqual(tool.parse_scenes([scene])[0]["expect"], "cb4a882c")

    def test_no_change_for_the_running_game(self):
        firmware = Firmware(self.clock)
        results = tool.run(tool.Board(firmware, self.clock), tool.parse_scenes(SCENES[:2]), 30,
                           lambda s: 60)
        self.assertEqual([c for c in firmware.commands if c.startswith("game")], ["game"])
        # Each range starts the warm-up after the frame count at the stop.
        self.assertEqual([r["range"] for r in results["scenes"]], [[356, 1380], [1636, 2020]])
        self.assertEqual(tool.failures(results), [])

    def test_stop_at(self):
        """With stop_at the game runs to that frame since boot before the stop,
        so the frames before the load are nearly the same in every leg."""
        clock = self.clock

        class Running(Firmware):
            # Frames advance with the clock at 50 per second while running.
            def __init__(self, *args, **kwargs):
                super().__init__(*args, **kwargs)
                self.run_from, self.run_base = clock.now, self.frames

            def handle(self, command):
                if self.running:
                    self.frames = max(self.frames,
                                      self.run_base + int((clock.now - self.run_from) * 50))
                was = self.running
                super().handle(command)
                if self.running and not was:
                    self.run_from, self.run_base = clock.now, self.frames

            def boot(self):
                super().boot()
                self.run_from, self.run_base = clock.now, 0

        def advance(seconds):
            clock.now += seconds

        def board(firmware):
            return tool.Board(firmware, self.clock, sleep=advance)

        def scene(name, slot, stop_at, **extra):
            return dict({"name": name, "game": "Mr. Driller (USA)", "slot": slot, "warmup": 0,
                         "frames": 64, "stop_at": stop_at}, **extra)

        firmware = Running(self.clock)
        firmware.frames = firmware.run_base = 0
        results = tool.run(board(firmware), tool.parse_scenes([scene("one", 0, 900, warmup=256)]),
                           30, lambda s: 60)
        one = results["scenes"][0]
        self.assertTrue(900 <= one["load_frame"] <= 910, one["load_frame"])
        self.assertEqual(one["range"], [one["load_frame"] + 256, one["load_frame"] + 320])
        self.assertEqual(one["errors"], [])
        self.assertEqual(firmware.commands[firmware.commands.index("stop") - 1], "status")
        self.assertNotIn("resume", firmware.commands)

        # Scenes of one game in a row: the first measure leaves the game stopped,
        # so the second resumes it and waits for its larger stop_at.
        firmware = Running(self.clock)
        firmware.frames = firmware.run_base = 0
        results = tool.run(board(firmware), tool.parse_scenes(
            [scene("first", 0, 900), scene("second", 1, 1200)]), 30, lambda s: 60)
        first, second = results["scenes"]
        self.assertTrue(900 <= first["load_frame"] <= 910)
        self.assertTrue(1200 <= second["load_frame"] <= 1210, second["load_frame"])
        self.assertEqual(firmware.commands.count("resume"), 1)
        self.assertLess(firmware.commands.index("resume"), firmware.commands.index("load 1"))
        self.assertEqual(second["errors"], [])

        # Already stopped exactly at stop_at: no resume, the stop and load follow.
        firmware = Running(self.clock)
        firmware.frames, firmware.running = 900, False
        results = tool.run(board(firmware), tool.parse_scenes([scene("equal", 0, 900)]), 30,
                           lambda s: 60)
        self.assertEqual(results["scenes"][0]["load_frame"], 900)
        self.assertNotIn("resume", firmware.commands)

        # Past stop_at, running or stopped: fails before any resume, stop or load.
        for running in (True, False):
            firmware = Firmware(self.clock)
            firmware.frames, firmware.running = 2000, running
            with self.assertRaisesRegex(RuntimeError, "Frame 2000 is past stop_at 900"):
                tool.run(board(firmware), tool.parse_scenes([scene("past", 0, 900)]), 30,
                         lambda s: 60)
            self.assertFalse(any(c in ("resume", "stop") or c.startswith("load ")
                                 for c in firmware.commands), firmware.commands)
        # The second of two scenes past its stop_at: the first is kept, nothing more is sent.
        firmware = Running(self.clock)
        firmware.frames = firmware.run_base = 0
        results = {}
        with self.assertRaisesRegex(RuntimeError, "past stop_at 900"):
            tool.run(board(firmware), tool.parse_scenes([scene("first", 0, 900),
                                                         scene("again", 1, 900)]),
                     30, lambda s: 60, results=results)
        self.assertEqual(len(results["scenes"]), 1)
        self.assertNotIn("load 1", firmware.commands)
        self.assertNotIn("resume", firmware.commands)

        # Without stop_at the stop comes first, as before.
        firmware = Running(self.clock)
        tool.run(board(firmware), tool.parse_scenes([dict(SCENES[0])]), 30, lambda s: 60)
        self.assertEqual([c for c in firmware.commands if c in ("stop", "status")][:1], ["stop"])
        self.assertNotIn("resume", firmware.commands)
        with self.assertRaises(ValueError):
            tool.parse_scenes([dict(SCENES[0], stop_at=-1)])
        self.assertNotIn("stop_at", tool.parse_scenes(SCENES)[0])

    def test_frame_times(self):
        lines = ["pcsx_profile: Measure 1: frames 256-1280",
                 "pcsx_profile: 256-1280 STAT frame_ms=16.700 speed=99.9% frames=1024",
                 "pcsx_profile: 256-1280 FRAMES budget=16.68 max=24.31 max_frame=1000"
                 " p99=18.25 p999=24.31 over=12 run=3 worst30=17.20 worst30_frame=990"
                 " worst=1000:24.31,700:20.10 worst_why=23.90:1.20:0.50:0.00:4,"
                 "19.80:0.00:0.10:0.00:0"]
        frames = tool.parse_range(lines, 256, 1280)["frames"]
        self.assertEqual(frames["max"], 24.31)
        self.assertEqual(frames["max_frame"], 1000)
        self.assertEqual(frames["over"], 12)
        self.assertEqual(frames["worst30_frame"], 990)
        self.assertEqual(frames["worst"], "1000:24.31,700:20.10")
        self.assertEqual(frames["worst_why"], "23.90:1.20:0.50:0.00:4,19.80:0.00:0.10:0.00:0")

    def test_incomplete_or_other_reports(self):
        tag = "pcsx_profile: 256-1280 "
        stat = lambda line: " STAT " in line
        cases = {
            "no STAT line": lambda r: [l for l in r if not stat(l)],
            "report of 10-20: STAT": lambda r: [l.replace(tag, "pcsx_profile: 10-20 ") for l in r],
            "measured [[10, 20]], requested 256-1280":
                lambda r: [l.replace("frames 256-1280", "frames 10-20") for l in r],
            "measured nothing": lambda r: r[1:],
            "repeated STAT line": lambda r: r[:3] + r[2:],
            "STAT frames=1023, requested 1024": lambda r: [l.replace("frames=1024", "frames=1023")
                                                           for l in r],
            "STAT line without frame_ms": lambda r: [l.replace("frame_ms=20.463", "frame_ms=nan")
                                                     for l in r],
            "stopped at frame 1279, not 1280": lambda r: [l.replace("at frame 1280", "at frame 1279")
                                                          for l in r],
            "interrupted": lambda r: r[:2] + [tag + "interrupted by a stop"] + r[-1:],
            "TASKS line without all": lambda r: [tag + "TASKS unavailable" if " TASKS " in l else l
                                                 for l in r],
            "no JIT line": lambda r: [l for l in r if " JIT " not in l],
            "CRC line without vram": lambda r: [l.replace("vram=00a1b2c3 ", "") for l in r],
        }
        for error, edit in cases.items():
            with self.subTest(error):
                clock = Clock()
                firmware = Firmware(clock, game="Mr. Driller (USA)")
                firmware.boot()
                firmware.edit = edit
                results = tool.run(tool.Board(firmware, clock), tool.parse_scenes(SCENES[:1]), 30,
                                   lambda s: 60)
                scene = results["scenes"][0]
                self.assertTrue(any(e.startswith(error) for e in scene["errors"]), scene["errors"])
                self.assertEqual(tool.failures(results), [scene])
                row = tool.table(results).splitlines()[2]
                self.assertIn(" BAD ", row)
                self.assertTrue(scene["lines"] or error == "measured nothing")
                if error == "no STAT line":
                    self.assertNotIn("0.000", row)
                    self.assertEqual(row.split()[2:5], ["-", "-", "19.00"])

    def test_pictures_and_timeline(self):
        firmware = Firmware(self.clock)
        board = tool.Board(firmware, self.clock)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "timeline").mkdir()
            picture = tool.picture_saver(board, screenshot, root, "check", root / "timeline")
            results = tool.run(board, tool.parse_scenes(SCENES[:2]), 30, lambda s: 60, picture)
            self.assertEqual([Path(r["picture"]).name for r in results["scenes"]],
                             ["md-demo.png", "md-title.png"])
            self.assertTrue((root / "md-title.png").exists())
            # Both stop pictures have the same game CRC: one timeline copy.
            index = (root / "timeline/index.tsv").read_text().splitlines()
            self.assertEqual(len(index), 1)
            name, digest, source = index[0].split("\t")
            self.assertRegex(name, r"^\d{8}-\d{6}-check-md-demo\.png$")
            self.assertEqual(len(digest), 16)
            self.assertTrue(source.endswith("md-demo.png"))

    def test_picture_attempts(self):
        firmware = Firmware(self.clock)
        board = tool.Board(firmware, self.clock)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            picture = tool.picture_saver(board, screenshot, root)
            # One damaged transfer is requested again; three leave an error and
            # the run goes on.
            firmware.damaged_shots = 1
            results = tool.run(board, tool.parse_scenes(SCENES[:1]), 30, lambda s: 60, picture)
            demo = results["scenes"][0]
            self.assertTrue(Path(demo["picture"]).exists())
            self.assertEqual(len(demo["picture_retries"]), 1)
            self.assertNotIn("picture_error", demo)
            firmware.damaged_shots = 3
            results = tool.run(board, tool.parse_scenes(SCENES[:2]), 30, lambda s: 60, picture)
            first, second = results["scenes"]
            self.assertIsNone(first["picture"])
            self.assertIn("attempt 3: Screenshot data is damaged", first["picture_error"])
            self.assertTrue(Path(second["picture"]).exists())
            self.assertEqual(tool.failures(results), [])
            self.assertEqual(firmware.commands.count("screenshot"), 2 + 3 + 1)

    def test_results_kept_after_a_failure(self):
        firmware = Firmware(self.clock)
        handle = firmware.handle

        def handle_second_load(command):
            if command == "load 1":
                firmware.fail_load = True
            handle(command)
        firmware.handle = handle_second_load
        results = {}
        with self.assertRaisesRegex(RuntimeError, "failed"):
            tool.run(tool.Board(firmware, self.clock), tool.parse_scenes(SCENES[:2]), 30,
                     lambda s: 60, results=results)
        self.assertEqual(results["build"]["elf"], "3d14d40ce0a1b2c3")
        self.assertEqual([r["name"] for r in results["scenes"]], ["md demo"])
        self.assertEqual(results["boots"], [])

    def test_archive(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            png = root / "a.png"
            png.write_bytes(b"one")
            when = datetime.datetime(2026, 10, 17, 9, 5, 7)
            self.assertEqual(shots.archive(png, "GT2 Replay / Base!", root, when),
                             "20261017-090507-gt2-replay-base.png")
            self.assertIsNone(shots.archive(png, "again", root, when))
            png.write_bytes(b"two")
            self.assertEqual(shots.archive(png, "gt2 replay base", root, when),
                             "20261017-090507-gt2-replay-base-2.png")
            with self.assertRaises(ValueError):
                shots.clean_tag("!!")
            class Args:
                tag, archive = "x", None
            with self.assertRaisesRegex(ValueError, "PCSX_SHOT_ARCHIVE"):
                shots.folder(Args(), {})
            self.assertEqual(shots.folder(Args(), {"PCSX_SHOT_ARCHIVE": directory}), root)
            Args.tag = None
            self.assertIsNone(shots.folder(Args(), {}))

    def test_failures(self):
        firmware = Firmware(self.clock, game="Tekken 3", folders=("Mr. Driller (USA)",))
        with self.assertRaisesRegex(RuntimeError, "No CUE file"):
            tool.run(tool.Board(firmware, self.clock), tool.parse_scenes(SCENES[2:]), 30,
                     lambda s: 60)
        firmware = Firmware(self.clock)
        firmware.fail_load = True
        with self.assertRaisesRegex(RuntimeError, "failed"):
            tool.run(tool.Board(firmware, self.clock), tool.parse_scenes(SCENES[:1]), 30,
                     lambda s: 60)
        firmware = Firmware(self.clock)
        firmware.handle = lambda command: None
        with self.assertRaisesRegex(TimeoutError, "baud"):
            tool.run(tool.Board(firmware, self.clock), tool.parse_scenes(SCENES[:1]), 30,
                     lambda s: 60)


if __name__ == "__main__":
    unittest.main()
