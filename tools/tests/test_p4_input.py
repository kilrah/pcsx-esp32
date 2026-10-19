# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import importlib.util
import io
import os
from pathlib import Path
import re
import sys
import types
import unittest
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("p4_input", REPO / "tools/p4-input.py")
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)


class Clock:
    def __init__(self):
        self.now = 1000.0

    def __call__(self):
        return self.now

    def sleep(self, seconds):
        assert seconds >= 0
        self.now += seconds


class Device:
    """Records writes with their times and returns scripted reads."""

    def __init__(self, clock, replies=()):
        self.clock = clock
        self.writes = []
        self.replies = list(replies)
        self.resets = 0

    def write(self, data):
        self.writes.append((round(self.clock() - 1000, 6), bytes(data)))
        return len(data)

    def flush(self):
        pass

    def reset_input_buffer(self):
        self.resets += 1

    def read(self, size):
        # Each read takes the port timeout.
        self.clock.now += 0.1
        if not self.replies:
            return b""
        reply = self.replies.pop(0)
        return reply(self) if callable(reply) else reply


def decode(data):
    header = tool.HEADER.unpack(data[:24])
    return header + tool.INPUT.unpack(data[24:])


class FakeSerial:
    """Records how a tool opens the port; DTR or RTS changes would reset the board.
    Answers the binary status command with state."""
    opened = []
    state = "running"

    def __init__(self, *args, **kwargs):
        object.__setattr__(self, "lines", [])
        object.__setattr__(self, "writes", [])
        FakeSerial.opened.append((args, kwargs))

    def __setattr__(self, name, value):
        raise AssertionError(f"{name} changed")

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def write(self, data):
        self.writes.append(bytes(data))
        return len(data)

    def flush(self):
        pass

    def reset_input_buffer(self):
        pass

    def read(self, size):
        last = self.writes[-1] if self.writes else b""
        if len(last) == 28 and decode(last)[7] == tool.COMMANDS["status"]:
            return (f"I (1) pcsx: Game state: {self.state}, frames=10\r\n"
                    f"I (1) p4_nano: SERIAL seq={decode(last)[4]} command=status slot=0 "
                    "result=done\r\n").encode()
        return b"I (1) pcsx_state: State loaded: /sdcard/x.state\r\n"


class InputTest(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()

    def pad(self, replies=()):
        self.device = Device(self.clock, replies)
        return tool.Pad(self.device, self.clock, self.clock.sleep)

    def test_constants_match_header(self):
        text = (REPO / "components/pcsx_platform/include/pcsx_serial_protocol.h").read_text()
        defines = dict(re.findall(r"#define (PCSX_SERIAL_\w+) (\w+)u\b", text))
        enum = {name: int(value) for name, value in
                re.findall(r"PCSX_SERIAL_(?:TYPE|COMMAND)_(\w+) = (\d+),", text)}
        bits = {name: int(bit) for name, bit in
                re.findall(r"PCSX_SERIAL_(\w+) = 1u << (\d+),", text)}
        self.assertEqual(int(defines["PCSX_SERIAL_MAGIC"], 16), tool.MAGIC)
        self.assertEqual(int(defines["PCSX_SERIAL_VERSION"]), tool.VERSION)
        self.assertEqual(int(defines["PCSX_SERIAL_HEADER_SIZE"]), tool.HEADER.size)
        self.assertEqual(int(defines["PCSX_SERIAL_INPUT_SIZE"]), tool.INPUT.size)
        self.assertEqual(enum["INPUT"], tool.TYPE_INPUT)
        commands = {name.lower(): value for name, value in enum.items()
                    if name not in ("INPUT", "NONE")}
        commands["save"] = commands.pop("save_state")
        commands["load"] = commands.pop("load_state")
        self.assertEqual(commands, tool.COMMANDS)
        self.assertEqual(bits, tool.BUTTONS)

    def test_message_layout(self):
        data = tool.message(0xdeadbeef, 0x0102030405060708, 0x0108, 0x0302)
        self.assertEqual(data, bytes([
            0x89, ord("P"), ord("S"), ord("X"), 0, 1, 0, 3, 0, 0, 0, 4,
            0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4, 5, 6, 7, 8, 0x01, 0x08, 0x03, 0x02]))

    def test_buttons(self):
        self.assertEqual(tool.buttons("START"), 1 << 3)
        self.assertEqual(tool.buttons("a+Right"), 1 << 8 | 1 << 7)
        self.assertEqual(tool.buttons("CROSS+circle+square+triangle+l1+R1"),
                         1 << 0 | 1 << 8 | 1 << 1 | 1 << 9 | 1 << 10 | 1 << 11)
        self.assertEqual(tool.buttons("none"), 0)
        self.assertEqual(tool.buttons("-"), 0)
        for bad in ("", "START+", "HOME", "A B"):
            with self.assertRaises(ValueError):
                tool.buttons(bad)

    def test_tap_resends_then_releases(self):
        pad = self.pad()
        pad.tap(tool.buttons("START"), 0.25)
        sent = [(time, decode(data)) for time, data in self.device.writes]
        self.assertEqual([time for time, _ in sent], [0, 0.1, 0.2, 0.25])
        self.assertEqual([fields[6] for _, fields in sent], [8, 8, 8, 0])
        self.assertEqual([fields[4] for _, fields in sent], [1, 2, 3, 4])
        self.assertTrue(all(fields[7] == 0 for _, fields in sent))
        self.assertEqual(sent[1][1][5], 1000100000)
        pad = self.pad()
        pad.tap(tool.buttons("A"), 0)
        self.assertEqual([decode(data)[6] for _, data in self.device.writes], [256, 0])

    def test_sequence(self):
        steps = tool.parse_sequence(
            "# title\n\nSTART 100  # press\nnone 300\nA+RIGHT 150\ncmd save 3\ncmd status\n")
        self.assertEqual(steps, [("press", 8, 0.1), ("press", 0, 0.3), ("press", 384, 0.15),
                                 ("cmd", "save", 3), ("cmd", "status", 0)])
        for bad, line in (("START\n", 1), ("\nSTART -1\n", 2), ("FOO 10\n", 1),
                          ("cmd fly\n", 1), ("cmd load 10\n", 1), ("START ten\n", 1)):
            with self.assertRaisesRegex(ValueError, f"line {line}:"):
                tool.parse_sequence(bad)
        # The status check takes two reads first.
        pad = self.pad(self.status("running"))
        tool.run_sequence(pad, steps[:3], 1)
        self.assertEqual(decode(self.device.writes[0][1])[7], tool.COMMANDS["status"])
        sent = [(round(time - 0.2, 6), decode(data)[6]) for time, data in self.device.writes[1:]]
        self.assertEqual(sent, [(0, 8), (0.1, 0), (0.2, 0), (0.3, 0), (0.4, 384), (0.5, 384),
                                (0.55, 0)])

    def response(self, result, command="save", slot=0):
        return lambda device: (
            f"I (1) p4_nano: SERIAL seq={decode(device.writes[-1][1])[4]} "
            f"command={command} slot={slot} result={result}\r\n").encode()

    def status(self, state):
        return [f"I (1) pcsx: Game state: {state}, frames=3534\r\n".encode(),
                self.response("done", "status")]

    def commands(self):
        return [decode(data)[7] for _, data in self.device.writes if decode(data)[7]]

    def test_stopped_game(self):
        # A stopped game gets no buttons.
        pad = self.pad(self.status("stopped"))
        with self.assertRaisesRegex(tool.Stopped, "stopped at frame 3534"):
            pad.check_running()
        self.assertEqual(self.commands(), [3])
        self.assertEqual(len(self.device.writes), 1)
        # --resume resumes it first.
        pad = self.pad(self.status("stopped") + [self.response("done", "resume")])
        with patch("sys.stderr", io.StringIO()) as error:
            pad.check_running(resume=True)
        self.assertEqual(self.commands(), [3, 10])
        self.assertIn("Resumed the game at frame 3534", error.getvalue())
        pad = self.pad(self.status("running"))
        pad.check_running()
        self.assertEqual(self.commands(), [3])
        # A sequence checks again after each command.
        steps = tool.parse_sequence("START 100\ncmd stop\nSTART 100\n")
        pad = self.pad(self.status("running") + [self.response("done", "stop")]
                       + self.status("stopped"))
        with self.assertRaises(tool.Stopped), patch("sys.stdout", io.StringIO()):
            tool.run_sequence(pad, steps, 1)
        self.assertEqual(self.commands(), [3, 9, 3])
        self.assertEqual([decode(data)[6] for _, data in self.device.writes], [0, 8, 0, 0])

    def test_menu_and_reset(self):
        menu = [b"I (1) pcsx: Game state: stopped, frames=40\r\n",
                b"I (1) p4_nano: Menu open, page=Main item=Save State slot=3\r\n", self.response("done", "status")]
        # With the menu open, buttons for the stopped game go to the menu.
        pad = self.pad(menu)
        pad.check_running()
        self.assertEqual(self.commands(), [3])
        self.assertIn("Menu open", pad.menu)
        # A reset runs in the next frame: it needs a running game, also with
        # the menu open.
        for replies in (self.status("stopped"), menu):
            pad = self.pad(replies)
            with self.assertRaisesRegex(tool.Stopped, "a reset would wait for resume"):
                tool.reset_check(pad, False)
            self.assertEqual(self.commands(), [3])
        pad = self.pad(self.status("stopped") + [self.response("done", "resume")])
        with patch("sys.stderr", io.StringIO()):
            tool.reset_check(pad, True)
        self.assertEqual(self.commands(), [3, 10])
        pad = self.pad(self.status("running"))
        tool.reset_check(pad, False)
        self.assertIsNone(pad.menu)
        # A sequence checks before its reset.
        pad = self.pad(self.status("stopped"))
        with self.assertRaises(tool.Stopped), patch("sys.stdout", io.StringIO()):
            tool.run_sequence(pad, tool.parse_sequence("cmd reset\n"), 1)
        self.assertEqual(self.commands(), [3])

    def test_command_waits_for_completion(self):
        pad = self.pad([b"\x1b[0;32mI (5) p4_nano: SERIAL seq=99 command=save slot=3 result=queued",
                        b"\x1b[0m\r\n", self.response("queued", slot=3), b"",
                        b"I (9) pcsx_state: State saved: /sdcard/states/ps1/x.state\r\n"])
        line = pad.command("save", 3, timeout=5)
        self.assertEqual(line, "I (9) pcsx_state: State saved: /sdcard/states/ps1/x.state")
        fields = decode(self.device.writes[0][1])
        self.assertEqual((fields[6], fields[7]), (0, 0x0301))
        self.assertEqual(self.device.resets, 1)

        # The completion may come first.
        pad = self.pad([b"I (9) pcsx_state: State loaded: /x\r\n",
                        self.response("queued", "load", 9)])
        self.assertIn("State loaded", pad.command("load", 9, timeout=5))
        pad = self.pad([b"I (9) pcsx: Game reset at frame 120\r\n",
                        self.response("queued", "reset")])
        self.assertIn("Game reset", pad.command("reset", 4, timeout=5))
        self.assertEqual(decode(self.device.writes[0][1])[7], 11)

    def test_command_results(self):
        pad = self.pad([b"I (1) pcsx: Game state: running, frames=10\r\n",
                        self.response("done", "status")])
        self.assertEqual(pad.command("status"), "I (1) pcsx: Game state: running, frames=10")
        pad = self.pad([self.response("done", "stop")])
        self.assertIn("result=done", pad.command("stop"))
        for result in ("busy", "invalid", "unsupported", "failed"):
            pad = self.pad([self.response(result)])
            with self.assertRaisesRegex(RuntimeError, result):
                pad.command("save")
        pad = self.pad([self.response("queued", slot=2),
                        b"W (2) pcsx: State save slot 2 failed: ESP_ERR_NO_MEM\r\n"])
        with self.assertRaisesRegex(RuntimeError, "failed"):
            pad.command("save", 2)
        pad = self.pad([b"Guru Meditation Error\r\n"])
        with self.assertRaises(RuntimeError):
            pad.command("status")
        pad = self.pad([self.response("queued")])
        start = self.clock.now
        with self.assertRaises(TimeoutError):
            pad.command("save", timeout=1)
        self.assertLess(self.clock.now - start, 1.3)


class OpenTest(unittest.TestCase):
    def run_tool(self, module, argv, status=0):
        FakeSerial.opened = []
        environ = {k: v for k, v in os.environ.items() if k != "PCSX_P4_BAUD"}
        with patch.dict(sys.modules, {"serial": types.SimpleNamespace(Serial=FakeSerial)}), \
                patch.dict(os.environ, environ, clear=True), patch.object(sys, "argv", argv), \
                patch("sys.stderr", io.StringIO()):
            self.assertEqual(module.main(), status)
        return FakeSerial.opened

    def test_stopped_exit_status(self):
        FakeSerial.state = "stopped"
        try:
            self.run_tool(tool, ["p4-input.py", "PORT", "tap", "START"], tool.STOPPED)
            self.run_tool(tool, ["p4-input.py", "PORT", "cmd", "reset"], tool.STOPPED)
            self.run_tool(tool, ["p4-input.py", "PORT", "release"])
        finally:
            FakeSerial.state = "running"

    def test_open_keeps_the_board_running(self):
        # Both tools open the port the same way: only the port, rate and timeout.
        self.assertEqual(self.run_tool(tool, ["p4-input.py", "PORT", "release"]),
                         [(("PORT", 2000000), {"timeout": 0.1})])
        self.assertEqual(self.run_tool(tool, ["p4-input.py", "PORT", "--baud", "115200",
                                              "tap", "START", "--ms", "0"]),
                         [(("PORT", 115200), {"timeout": 0.1})])
        spec = importlib.util.spec_from_file_location("p4_state", REPO / "tools/p4-state.py")
        state = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(state)
        self.assertEqual(self.run_tool(state, ["p4-state.py", "PORT", "load", "1"]),
                         [(("PORT", 2000000), {"timeout": 0.5})])


if __name__ == "__main__":
    unittest.main()
