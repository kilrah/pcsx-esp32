#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Save, load or copy a P4 Nano state slot through the console UART.

pull copies the slot of the game in /sdcard/roms/GAME from the SD card to a
local file with p4-file.py (the game is held during the transfer; --raw
sends it uncompressed)."""

import argparse
import importlib.util
from pathlib import Path
import re
import sys
import time
import zlib

# Next to this script; also found when Python runs with -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import p4_serial


ANSI = re.compile(r"\x1b\[[0-9;]*m")


def request(device, operation, slot, timeout):
    device.reset_input_buffer()
    command = f"\n{operation} {slot}\n".encode("ascii")
    if device.write(command) != len(command):
        raise RuntimeError("Short serial write")
    device.flush()
    success = f"pcsx_state: State {'saved' if operation == 'save' else 'loaded'}: "
    failure = f"State {operation} slot {slot} failed:"
    end = time.monotonic() + timeout
    pending = b""
    while time.monotonic() < end:
        pending += device.read(4096)
        *lines, pending = pending.split(b"\n")
        for raw in lines:
            line = ANSI.sub("", raw.decode("utf-8", "replace")).strip()
            if failure in line or "State request busy" in line:
                raise RuntimeError(line)
            if any(s in line for s in ("Guru Meditation", "abort()", "Rebooting")):
                raise RuntimeError(line)
            if success in line:
                return line
        if len(pending) > 65536:
            raise RuntimeError("Unterminated console output")
    raise TimeoutError("No state result received; the request is not retried "
                       "(check the baud rate)")


def file_tool():
    spec = importlib.util.spec_from_file_location(
        "p4_file", Path(__file__).resolve().parent / "p4-file.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def pull(console, file, game, slot, baud=p4_serial.DEFAULT_BAUD, log=None, raw=False):
    """The state file of slot in /sdcard/states/ps1/GAME: the one name that
    ends in .state (slot 0) or .stateN."""
    folder = f"/sdcard/states/ps1/{game}"
    suffix = ".state" if slot == 0 else f".state{slot}"
    names = [name for size, name in file.list_dir(console, folder)
             if size is not None and name.endswith(suffix)]
    if len(names) != 1:
        raise RuntimeError(f"{folder}: {len(names)} files end in {suffix}")
    return file.get(console, f"{folder}/{names[0]}", baud=baud, log=log, raw=raw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("operation", choices=("save", "load", "pull"))
    parser.add_argument("slot", nargs="?", type=int, choices=range(10), default=0)
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--game", help="pull: the game folder in /sdcard/roms")
    parser.add_argument("--output", type=Path, help="pull: new local file")
    parser.add_argument("--raw", action="store_true", help="pull: not deflated")
    p4_serial.add_arguments(parser)
    args = parser.parse_args()
    if not 0 < args.timeout <= 3600:
        parser.error("timeout must be between 0 and 3600 seconds")
    if args.operation == "pull" and (not args.game or not args.output):
        parser.error("pull needs --game and --output")
    if args.output and args.output.exists():
        parser.error(f"{args.output} already exists")
    try:
        baud = p4_serial.baud(args)
    except ValueError as error:
        parser.error(str(error))
    import serial
    try:
        # As with p4-screenshot.py, leave DTR and RTS asserted together.
        with serial.Serial(args.port, baud, timeout=0.5) as device:
            if args.operation != "pull":
                print(request(device, args.operation, args.slot, args.timeout))
                return 0
            file = file_tool()
            data = pull(file.Console(device), file, args.game, args.slot, baud,
                        lambda text: print(text, file=sys.stderr, flush=True), args.raw)
    except (OSError, RuntimeError, TimeoutError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(data)
    print(f"Saved {len(data)} bytes to {args.output}; crc32={zlib.crc32(data):08x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
