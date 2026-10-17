# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import base64
import importlib.util
from pathlib import Path
import random
import unittest
import zlib

REPO = Path(__file__).resolve().parents[2]


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, REPO / "tools" / file)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


tool = load("p4_file", "p4-file.py")
state = load("p4_state", "p4-state.py")
CHUNK = 65536


class Clock:
    def __init__(self):
        self.now = 0.0

    def __call__(self):
        return self.now


class Firmware:
    """Answers file commands as p4_nano_file.c does."""

    def __init__(self, clock, files):
        self.clock = clock
        self.files = files
        self.output = []
        self.commands = []
        # (command number, chunk index) pairs whose second data line is lost
        self.damage = set()
        self.end = True
        self.end_crc = None
        self.error = None
        # Game log lines on every read, as after a resume.
        self.noisy = False
        # Lines starting with these are lost.
        self.lost = ()
        # Header changes: every offset, or the FILE_BEGIN of part replies.
        self.offset = None
        self.part_size = None
        self.chunks_field = None
        # Deflated chunks: (command number, chunk index) pairs with a changed
        # byte, and a deflate= value for every deflated chunk.
        self.corrupt = set()
        self.deflate_field = None
        self.deflated = []

    def say(self, text):
        if text.startswith(self.lost):
            return
        self.output.append(f"\x1b[0;32m{text}\x1b[0m\r\n".encode())

    def write(self, data):
        for command in data.decode().split("\n"):
            if command:
                self.commands.append(command)
                self.handle(command)
        return len(data)

    def flush(self):
        pass

    def reset_input_buffer(self):
        self.output.clear()

    def read(self, size):
        self.clock.now += 0.1
        # A wait that never ends fails instead of hanging the test.
        if self.clock.now > 600:
            raise RuntimeError("fake clock limit")
        if self.noisy and not self.output:
            self.say("pcsx_profile: STAT frame_ms=20.4")
        data, self.output = b"".join(self.output[:64]), self.output[64:]
        return data

    def handle(self, command):
        if self.error:
            self.say(f"FILE_ERROR {self.error}")
            return
        if command.startswith("file ls "):
            folder = command[8:].rstrip("/")
            names = sorted(name[len(folder) + 1:] for name in self.files
                           if name.startswith(folder + "/"))
            self.say(f"FILE_LS path={folder}")
            for name in names:
                self.say(f"FL {len(self.files[folder + '/' + name])} {name}")
            self.say("FL - sub/")
            self.say(f"FILE_LS_END count={len(names) + 1}")
            return
        raw = command.startswith("file raw ")
        command = command.replace("file raw ", "file ", 1)
        if command.startswith("file get "):
            path, first, count = command[9:], 0, None
        else:
            first, count, path = command[10:].split(" ", 2)
            first, count = int(first), int(count)
        data = self.files[path]
        chunks = (len(data) + CHUNK - 1) // CHUNK
        count = chunks if count is None else count
        self.say("pcsx: Game stopped at frame 10; send resume to continue")
        size, shown = len(data), chunks
        if command.startswith("file part ") and self.part_size is not None:
            size, shown = self.part_size, (self.part_size + CHUNK - 1) // CHUNK
        if self.chunks_field is not None:
            shown = self.chunks_field
        self.say(f"FILE_BEGIN size={size} chunk={CHUNK} chunks={shown} path={path}")
        for i in range(first, first + count):
            part = data[i * CHUNK:(i + 1) * CHUNK]
            offset = i * CHUNK if self.offset is None else self.offset
            sent, extra = part, ""
            stream = zlib.compressobj(6, zlib.DEFLATED, -15)
            packed = stream.compress(part) + stream.flush()
            if not raw and len(packed) < len(part):
                sent = bytearray(packed)
                if (len(self.commands), i) in self.corrupt:
                    sent[len(sent) // 2] ^= 0x55
                extra = f" deflate={self.deflate_field or len(packed)}"
                self.deflated.append(i)
            self.say(f"FILE_CHUNK index={i} offset={offset} size={len(part)} "
                     f"crc={zlib.crc32(part):08x}{extra}")
            text = base64.b64encode(sent).decode()
            lines = [text[j:j + 76] for j in range(0, len(text), 76)]
            if (len(self.commands), i) in self.damage:
                del lines[1]
            for line in lines:
                self.say("FD " + line)
        if self.end:
            crc = self.end_crc if self.end_crc is not None else zlib.crc32(data)
            self.say(f"FILE_END crc={crc:08x}" if count == chunks and first == 0 else "FILE_END")
        self.say("pcsx: Game resumed at frame 10")


# The first chunk deflates; the others do not get smaller.
DATA = bytes(i % 7 * 9 for i in range(CHUNK)) + random.Random(1).randbytes(150000 - CHUNK)
PATH = "/sdcard/states/ps1/Game A/Game A.state1"


class FileTest(unittest.TestCase):
    raw = True

    def setUp(self):
        self.clock = Clock()
        self.firmware = Firmware(self.clock, {
            PATH: DATA, "/sdcard/states/ps1/Game A/Game A.state": b"zero",
            "/sdcard/states/ps1/Game A/Game A.state1.bak": b"old",
            "/sdcard/states/ps1/Game A/Game A.state10": b"ten"})
        self.console = tool.Console(self.firmware, self.clock)
        self.log = []
        self.prefix = "file raw" if self.raw else "file"

    def get(self, attempts=3):
        return tool.get(self.console, PATH, attempts, log=self.log.append, raw=self.raw)

    def test_list(self):
        entries = tool.list_dir(self.console, "/sdcard/states/ps1/Game A")
        self.assertIn((150000, "Game A.state1"), entries)
        self.assertIn((None, "sub/"), entries)
        self.assertEqual(len(entries), 5)

    def test_list_lost_with_game_logs(self):
        # Without its end line, or without any listing line, a listing times out
        # although the game logs on every read.
        self.firmware.noisy = True
        for lost in (("FILE_LS_END",), ("FILE_LS", "FL ")):
            self.clock.now = 0
            self.firmware.lost = lost
            with self.subTest(lost=lost), self.assertRaises(TimeoutError):
                tool.list_dir(self.console, "/sdcard/states/ps1/Game A", timeout=10)
            self.assertLess(self.clock.now, 15)

    def test_get(self):
        self.assertEqual(self.get(), DATA)
        self.assertEqual(self.firmware.commands, [f"{self.prefix} get {PATH}"])
        # Size and time first, then one line per chunk.
        self.assertRegex(self.log[0], r"150000 bytes in 3 chunks, about \d+ s( uncompressed)?$")
        self.assertRegex(self.log[3], r"^chunk 3/3, \d+ KiB/s$")
        self.assertEqual(self.firmware.deflated, [] if self.raw else [0])

    def test_damaged_chunk_requested_again(self):
        self.firmware.damage = {(1, 1), (2, 1)}
        self.assertEqual(self.get(), DATA)
        self.assertEqual(self.firmware.commands, [f"{self.prefix} get {PATH}",
                                                  f"{self.prefix} part 1 1 {PATH}",
                                                  f"{self.prefix} part 1 1 {PATH}"])
        self.firmware.damage = {(n, 2) for n in range(1, 10)}
        self.firmware.commands = []
        with self.assertRaisesRegex(RuntimeError, r"Chunks \[2\] still damaged after 2"):
            self.get(attempts=2)
        self.assertEqual(len(self.firmware.commands), 3)

    def test_end_line(self):
        # Without FILE_END the chunk CRCs still hold; a wrong file CRC fails.
        self.firmware.end = False
        self.assertEqual(self.get(), DATA)
        self.assertIn("no FILE_END line", "\n".join(self.log))
        self.firmware.end, self.firmware.end_crc = True, 0x12345678
        with self.assertRaisesRegex(RuntimeError, "expected 12345678"):
            self.get()

    def test_lost_end_with_game_logs(self):
        # Log lines after the release do not keep the transfer waiting.
        self.firmware.end = False
        self.firmware.noisy = True
        self.assertEqual(self.get(), DATA)
        self.assertLess(self.clock.now, 60)

    def test_headers_that_do_not_fit(self):
        self.firmware.offset = 4294967295
        with self.assertRaisesRegex(RuntimeError, r"Chunks \[0, 1, 2\] still damaged"):
            self.get(attempts=1)
        self.firmware.offset = None
        self.firmware.commands = []
        self.firmware.damage = {(1, 0)}
        self.firmware.part_size = 4096
        with self.assertRaisesRegex(RuntimeError, "changed"):
            self.get()
        self.firmware.part_size = None
        self.firmware.chunks_field = 2
        with self.assertRaisesRegex(RuntimeError, "inconsistent"):
            self.get()

    def test_errors(self):
        self.firmware.error = "busy"
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.get()
        self.firmware.error = None
        self.firmware.handle = lambda command: None
        with self.assertRaises(TimeoutError):
            self.get()

    def test_pull(self):
        # The slot's own name: not .state10 or .bak.
        self.assertEqual(state.pull(self.console, tool, "Game A", 1, raw=self.raw), DATA)
        self.assertEqual(self.firmware.commands[-1], f"{self.prefix} get {PATH}")
        self.assertEqual(state.pull(self.console, tool, "Game A", 0, raw=self.raw), b"zero")
        with self.assertRaisesRegex(RuntimeError, "0 files end in .state2"):
            state.pull(self.console, tool, "Game A", 2, raw=self.raw)

    def test_estimate(self):
        # About 7 s per MB at 2 Mbps.
        self.assertAlmostEqual(tool.seconds(1 << 20, 2000000), 7.4, delta=0.2)


class DeflateTest(FileTest):
    """The tests above with deflated chunks, and damaged deflate data."""
    raw = False

    def test_sent_bytes(self):
        self.assertEqual(self.get(), DATA)
        self.assertRegex(self.log[-1],
                         r"^\d+ payload bytes in the accepted chunks \(5\d%\), \d+ KiB/s$")

    def test_damaged_stream_requested_again(self):
        # Base64 and length right, stream changed: inflate or the CRC fails.
        self.firmware.corrupt = {(1, 0)}
        self.assertEqual(self.get(), DATA)
        self.assertEqual(self.firmware.commands[1:], [f"file part 0 1 {PATH}"])

    def test_deflate_field_that_does_not_fit(self):
        # Not smaller than the chunk, or not the length of the data lines.
        for field in (CHUNK, 99):
            self.firmware.deflate_field = field
            self.firmware.commands = []
            with self.subTest(field=field), self.assertRaisesRegex(
                    RuntimeError, r"Chunks \[0\] still damaged after 1"):
                self.get(attempts=1)


if __name__ == "__main__":
    unittest.main()
