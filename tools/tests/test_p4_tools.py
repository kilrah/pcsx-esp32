# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
import base64
import importlib.util
import json
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

REPO = Path(__file__).resolve().parents[2]


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, REPO / "tools" / file)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


screenshot = load("p4_screenshot", "p4-screenshot.py")
state = load("p4_state", "p4-state.py")
p4_serial = sys.modules["p4_serial"]


def png_rows(data):
    """Rows of a PNG written by p4-screenshot.py, each with its filter byte."""
    pos, idat = 8, b""
    while pos < len(data):
        size, kind = struct.unpack(">I4s", data[pos:pos + 8])
        if kind == b"IDAT":
            idat += data[pos + 8:pos + 8 + size]
        pos += 12 + size
    raw = zlib.decompress(idat)
    return [raw[y * 961:(y + 1) * 961] for y in range(240)]


class Device:
    def __init__(self, replies):
        self.replies = list(replies)

    def reset_input_buffer(self):
        pass

    def write(self, data):
        return len(data)

    def flush(self):
        pass

    def read(self, size):
        return self.replies.pop(0) if self.replies else b""


class ToolsTest(unittest.TestCase):
    def test_baud(self):
        parser = argparse.ArgumentParser()
        p4_serial.add_arguments(parser)
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            (build / "config").mkdir()
            (build / "config/sdkconfig.json").write_text(
                json.dumps({"ESP_CONSOLE_UART_BAUDRATE": 115200}))
            cases = [([], {}, 2000000), ([], {"PCSX_P4_BAUD": "921600"}, 921600),
                     (["--baud", "460800"], {"PCSX_P4_BAUD": "921600"}, 460800),
                     (["--build", str(build)], {"PCSX_P4_BAUD": "921600"}, 115200)]
            for argv, environ, expected in cases:
                self.assertEqual(p4_serial.baud(parser.parse_args(argv), environ), expected)
            for argv, environ in ((["--baud", "0"], {}), ([], {"PCSX_P4_BAUD": "fast"}),
                                  (["--build", directory + "/missing"], {})):
                with self.assertRaises(ValueError):
                    p4_serial.baud(parser.parse_args(argv), environ)
            (build / "config/sdkconfig.json").write_text("{}")
            with self.assertRaisesRegex(ValueError, "No console baud rate"):
                p4_serial.build_baud(build)
        parser.error = lambda message: (_ for _ in ()).throw(ValueError(message))
        with self.assertRaisesRegex(ValueError, "not allowed"):
            parser.parse_args(["--baud", "1", "--build", "x"])

    def test_screen_crcs(self):
        random.seed(3)
        data = bytes(random.getrandbits(8) for _ in range(320 * 240 * 2))
        rows = png_rows(screenshot.png(320, 240, screenshot.rgb565_to_rgb(data, 320, 240)))
        # The game-row definition of the board checks: rows 15..224 without
        # filter bytes.
        expected = zlib.crc32(b"".join(r[1:] for r in rows[15:225]))
        self.assertEqual(screenshot.game_crc(data, 320, 240), expected)
        if not shutil.which("cc"):
            self.skipTest("Host C compiler required")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "esp_rom_crc.h").write_text(
                "#pragma once\n#include <stdint.h>\n#include <zlib.h>\n"
                "static inline uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, "
                "uint32_t len) { return crc32(crc, buf, len); }\n")
            (root / "picture").write_bytes(data)
            binary = root / "screen_crc_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-I" + str(root), "-I" + str(REPO / "components/p4_shared/include"),
                str(REPO / "tools/tests/screen_crc_test.c"),
                str(REPO / "components/p4_shared/p4_crc.c"), "-lz", "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary), str(root / "picture")], capture_output=True,
                                    text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            game, full, wide = result.stdout.split()
            self.assertEqual(int(game, 16), expected)
            self.assertEqual(int(full, 16), zlib.crc32(b"".join(r[1:] for r in rows)))
            # The same bytes in longer rows give the same CRC.
            self.assertEqual(wide, full)

    def test_screen_crc_line(self):
        lines = ["\x00\xff garbled ROM line", "I (5) pcsx: other",
                 "\x1b[0;32mI (9) p4_nano_lcd: SCREENCRC lcd=0b2c751a game=6d492048 rows=15-224"
                 "\x1b[0m"]
        self.assertFalse(screenshot.screen_done(lines[1]))
        self.assertTrue(screenshot.screen_done(lines[2]))
        self.assertEqual(screenshot.screen_crc(lines),
                         {"lcd": "0b2c751a", "game": "6d492048", "rows": "15-224"})
        with self.assertRaisesRegex(ValueError, "failed"):
            screenshot.screen_crc(["W (1) p4_nano: Screen CRC failed: ESP_ERR_INVALID_STATE"])
        with self.assertRaisesRegex(ValueError, "baud"):
            screenshot.screen_crc(lines[:2])

    def test_garbled_lines(self):
        data = bytes(range(256)) * 600
        encoded = base64.b64encode(data).decode()
        payload = [f"SS {encoded[i:i + 76]}" for i in range(0, len(encoded), 76)]
        header = f"SCREENSHOT_BEGIN 320 240 RGB565LE 153600 {zlib.crc32(data):08x}"
        lines = ["\ufffd\ufffdESP-ROM\ufffd", "SS garbage before", header, *payload,
                 "SCREENSHOT_END"]
        self.assertEqual(screenshot.parse(lines)[2], data)
        with self.assertRaisesRegex(ValueError, "baud"):
            screenshot.parse(["\ufffd" * 80])

        # Lost bytes fail the header CRC or the base64 check; the picture is
        # requested again, up to three times.
        damaged = [lines[:300] + [lines[300][:40]] + lines[301:],
                   lines[:500] + lines[501:]]
        replies, failures = [*damaged, lines], []
        self.assertEqual(screenshot.receive(lambda: replies.pop(0),
                                            failed=lambda n, e: failures.append(n))[2], data)
        self.assertEqual(failures, [1, 2])
        replies = [*damaged, damaged[0]]
        with self.assertRaises(ValueError):
            screenshot.receive(lambda: replies.pop(0))
        self.assertEqual(replies, [])

        device = Device([b"\xe0\x00\xfe\x80 ESP-ROM:esp32p4\xff\r\n", b"\x1b[0;32mI (9) ",
                         b"pcsx_state: State saved: /sdcard/x.state\x1b[0m\r\n"])
        self.assertIn("State saved", state.request(device, "save", 0, 5))
        with self.assertRaisesRegex(TimeoutError, "baud"):
            state.request(Device([b"\xff\xfe\x00" * 40]), "load", 0, 0.2)

    def test_deflated_picture(self):
        data = b"".join(bytes((x // 10, y // 8)) for y in range(240) for x in range(320))
        stream = zlib.compressobj(6, zlib.DEFLATED, -15)
        packed = stream.compress(data) + stream.flush()

        def lines(sent, field):
            encoded = base64.b64encode(sent).decode()
            return [f"SCREENSHOT_BEGIN 320 240 RGB565LE 153600 {zlib.crc32(data):08x} "
                    f"deflate={field}",
                    *(f"SS {encoded[i:i + 76]}" for i in range(0, len(encoded), 76)),
                    "SCREENSHOT_END"]
        self.assertEqual(screenshot.parse(lines(packed, len(packed)))[2], data)
        # A changed byte, a wrong size field or a lost line is damage.
        changed = bytearray(packed)
        changed[len(changed) // 2] ^= 0x55
        for bad in (lines(changed, len(packed)), lines(packed, len(packed) - 1),
                    lines(packed, len(packed))[:5] + lines(packed, len(packed))[6:]):
            with self.assertRaisesRegex(ValueError, "damaged"):
                screenshot.parse(bad)


if __name__ == "__main__":
    unittest.main()
