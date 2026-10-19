#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Send controller input and commands to the P4 Nano through the console UART.

Buttons reach only a running game or the open menu: tap, hold and seq check
the game state first (a sequence also after each command) and fail with exit
status 3 when it is stopped, or resume it with --resume. A reset needs a
running game too."""

import argparse
from pathlib import Path
import re
import struct
import sys
import time

# Next to this script; also found when Python runs with -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import p4_serial

# components/pcsx_platform/include/pcsx_serial_protocol.h
MAGIC = 0x89505358
VERSION = 1
TYPE_INPUT = 3
INPUT_SIZE = 4
HEADER = struct.Struct(">IHHIIQ")
INPUT = struct.Struct(">HH")
# Held buttons are sent again at this interval; the firmware releases them
# 500 ms after the last message.
RESEND = 0.1

BUTTONS = {"B": 0, "Y": 1, "SELECT": 2, "START": 3, "UP": 4, "DOWN": 5, "LEFT": 6,
           "RIGHT": 7, "A": 8, "X": 9, "L": 10, "R": 11, "L2": 12, "R2": 13, "L3": 14,
           "R3": 15}
# PlayStation names
ALIASES = {"CROSS": "B", "CIRCLE": "A", "SQUARE": "Y", "TRIANGLE": "X", "L1": "L", "R1": "R"}
COMMANDS = {"save": 1, "load": 2, "status": 3, "home": 7, "screenshot": 8, "stop": 9,
            "resume": 10, "reset": 11, "volume_down": 12, "volume_up": 13}

ANSI = re.compile(r"\x1b\[[0-9;]*m")
RESPONSE = re.compile(r"SERIAL seq=(\d+) command=(\S+) slot=(\d+) result=(\w+)")
FATAL = ("Guru Meditation", "abort()", "Rebooting")
# Exit status when buttons would go to a stopped game.
STOPPED = 3


class Stopped(RuntimeError):
    """The game reads no buttons until it resumes."""


def buttons(text):
    """Mask of names joined by '+'; 'none' or '-' is no button."""
    if text.lower() in ("none", "-"):
        return 0
    mask = 0
    for name in text.upper().split("+"):
        name = ALIASES.get(name, name)
        if name not in BUTTONS:
            raise ValueError(f"Unknown button: {name}")
        mask |= 1 << BUTTONS[name]
    return mask


def message(sequence, timestamp_us, mask, command=0):
    return (HEADER.pack(MAGIC, VERSION, TYPE_INPUT, INPUT_SIZE, sequence & 0xffffffff,
                        timestamp_us & 0xffffffffffffffff)
            + INPUT.pack(mask, command))


def parse_sequence(text):
    """Steps of a sequence file: ("press", mask, seconds) or ("cmd", name, slot)."""
    steps = []
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.split("#", 1)[0].split()
        if not line:
            continue
        try:
            if line[0].lower() == "cmd":
                if len(line) not in (2, 3) or line[1] not in COMMANDS:
                    raise ValueError("use cmd NAME [SLOT]")
                slot = int(line[2]) if len(line) == 3 else 0
                if not 0 <= slot <= 9:
                    raise ValueError("slot must be 0-9")
                steps.append(("cmd", line[1], slot))
            else:
                if len(line) != 2:
                    raise ValueError("use BUTTONS MS")
                ms = int(line[1])
                if ms < 0:
                    raise ValueError("negative time")
                steps.append(("press", buttons(line[0]), ms / 1000))
        except ValueError as error:
            raise ValueError(f"line {number}: {error}") from None
    return steps


class Pad:
    def __init__(self, device, clock=time.monotonic, sleep=time.sleep):
        self.device = device
        self.clock = clock
        self.sleep = sleep
        self.sequence = 0
        self.pending = b""
        # The menu line of the last status reply, or None.
        self.menu = None

    def send(self, mask, command=0):
        self.sequence = (self.sequence + 1) & 0xffffffff
        data = message(self.sequence, int(self.clock() * 1e6), mask, command)
        if self.device.write(data) != len(data):
            raise RuntimeError("Short serial write")
        self.device.flush()
        return self.sequence

    def press(self, mask, seconds):
        """Sends the buttons now and every RESEND until the time has passed."""
        start = self.clock()
        sent = 0
        while not sent or sent * RESEND < seconds:
            self.send(mask)
            sent += 1
            left = start + min(sent * RESEND, seconds) - self.clock()
            if left > 0:
                self.sleep(left)

    def release(self):
        self.send(0)

    def tap(self, mask, seconds):
        self.press(mask, seconds)
        self.release()

    def lines(self):
        data = self.device.read(4096)
        if not data:
            return []
        *lines, self.pending = (self.pending + data).split(b"\n")
        if len(self.pending) > 65536:
            raise RuntimeError("Unterminated console output")
        return [ANSI.sub("", raw.decode("utf-8", "replace")).strip() for raw in lines]

    def command(self, name, slot=0, timeout=60.0):
        """Sends a command and returns its result line. Save, load and reset
        wait for their completion line, which may precede the response."""
        slot = slot if name in ("save", "load") else 0
        self.device.reset_input_buffer()
        self.pending = b""
        sequence = self.send(0, COMMANDS[name] | slot << 8)
        done = {"save": "pcsx_state: State saved: ", "load": "pcsx_state: State loaded: ",
                "reset": "Game reset at frame "}.get(name)
        failed = f"State {name} slot {slot} failed:" if name in ("save", "load") else None
        result = completion = info = None
        if name == "status":
            self.menu = None
        end = self.clock() + timeout
        while self.clock() < end:
            for line in self.lines():
                if any(text in line for text in FATAL):
                    raise RuntimeError(line)
                match = RESPONSE.search(line)
                if match and int(match[1]) == sequence:
                    result = match[4]
                    if result not in ("done", "queued"):
                        raise RuntimeError(line)
                    if result == "done":
                        return info or line
                elif failed and failed in line:
                    raise RuntimeError(line)
                elif done and done in line:
                    completion = line
                elif name == "status" and "Game state: " in line:
                    info = line
                elif name == "status" and "Menu open" in line:
                    self.menu = line
            if result == "queued" and completion:
                return completion
        raise TimeoutError(f"No result for {name} (seq {sequence})")

    def check_running(self, resume=False, timeout=10.0, menu=True,
                      effect="buttons would be ignored"):
        """Allow a running game or, when requested, the open menu.
        Otherwise resume if permitted, or raise Stopped."""
        line = self.command("status", timeout=timeout)
        match = re.search(r"Game state: (\w+), frames=(\d+)", line)
        if not match:
            raise RuntimeError(f"No game state: {line}")
        if match[1] == "running" or (menu and self.menu):
            return
        if not resume:
            raise Stopped(f"The game is {match[1]} at frame {match[2]}; {effect} "
                          "(send cmd resume first, or use --resume)")
        self.command("resume", timeout=timeout)
        print(f"Resumed the game at frame {match[2]}", file=sys.stderr)


def reset_check(pad, resume):
    """Require a running game so reset can complete in its next frame."""
    pad.check_running(resume, menu=False, effect="a reset would wait for resume")


def run_sequence(pad, steps, timeout, resume=False):
    """Checks the game state before the first buttons and after each command."""
    checked = False
    for step in steps:
        if step[0] == "cmd":
            if step[1] == "reset":
                reset_check(pad, resume)
            print(pad.command(step[1], step[2], timeout))
            checked = False
        else:
            if not checked:
                pad.check_running(resume)
                checked = True
            pad.press(step[1], step[2])
    pad.release()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    actions = parser.add_subparsers(dest="action", required=True)
    running = argparse.ArgumentParser(add_help=False)
    running.add_argument("--resume", action="store_true",
                         help="resume a stopped game instead of failing (exit status 3)")
    tap = actions.add_parser("tap", parents=[running], help="press buttons, then release them")
    tap.add_argument("buttons", help="names joined by '+', such as START or A+RIGHT")
    tap.add_argument("--ms", type=int, default=100)
    hold = actions.add_parser("hold", parents=[running],
                              help="hold buttons for --ms, or until Ctrl-C")
    hold.add_argument("buttons")
    hold.add_argument("--ms", type=int)
    actions.add_parser("release", help="release all buttons")
    sequence = actions.add_parser("seq", parents=[running], help="run a sequence file")
    sequence.add_argument("file")
    sequence.add_argument("--timeout", type=float, default=60)
    command = actions.add_parser("cmd", help="send a command and wait for its result")
    command.add_argument("name", choices=COMMANDS)
    command.add_argument("slot", nargs="?", type=int, choices=range(10), default=0)
    command.add_argument("--timeout", type=float, default=60)
    command.add_argument("--resume", action="store_true",
                         help="with reset: resume a stopped game instead of failing "
                         "(exit status 3)")
    p4_serial.add_arguments(parser)
    args = parser.parse_args()

    try:
        steps = None
        if args.action == "seq":
            with open(args.file, encoding="utf-8") as file:
                steps = parse_sequence(file.read())
        mask = buttons(args.buttons) if args.action in ("tap", "hold") else 0
        baud = p4_serial.baud(args)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    if getattr(args, "ms", None) is not None and args.ms < 0:
        parser.error("--ms must not be negative")

    import serial
    try:
        # As with p4-state.py, leave DTR and RTS asserted together; changing
        # either line alone resets the board.
        with serial.Serial(args.port, baud, timeout=0.1) as device:
            pad = Pad(device)
            if args.action in ("tap", "hold"):
                pad.check_running(args.resume)
            if args.action == "tap":
                pad.tap(mask, args.ms / 1000)
            elif args.action == "hold":
                try:
                    pad.press(mask, args.ms / 1000 if args.ms is not None else float("inf"))
                except KeyboardInterrupt:
                    pass
                pad.release()
            elif args.action == "release":
                pad.release()
            elif args.action == "seq":
                run_sequence(pad, steps, args.timeout, args.resume)
            else:
                if args.name == "reset":
                    reset_check(pad, args.resume)
                print(pad.command(args.name, args.slot, args.timeout))
                if args.name == "status" and pad.menu:
                    print(pad.menu)
    except Stopped as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return STOPPED
    except (OSError, RuntimeError, TimeoutError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
