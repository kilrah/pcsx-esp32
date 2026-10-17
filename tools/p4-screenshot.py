#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Save the P4 Nano panel picture as a PNG through the console UART.

The picture comes deflated when that makes it smaller (--raw: as is)."""

import argparse
import base64
import re
import struct
import sys
import time
import zlib
from pathlib import Path

# Also find the adjacent module when Python runs with -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import p4_serial
import p4_shots

# Rows between the status bars (P4_NANO_OSD_ROWS, P4_NANO_OSD_BOTTOM).
GAME_ROWS = (15, 225)
# Requests per picture; the header CRC shows a damaged transfer.
ATTEMPTS = 3
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def rgb565_to_rgb(data, width, height):
    """Convert little-endian RGB565 to PNG scanlines with filter bytes."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for (pixel,) in struct.iter_unpack("<H", data[y * width * 2:(y + 1) * width * 2]):
            r, g, b = pixel >> 11, pixel >> 5 & 63, pixel & 31
            rows += bytes((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))
    return bytes(rows)


def game_crc(data, width, height):
    """CRC32 of the 8-bit RGB rows between the status bars, as the
    screencrc command reports it."""
    rows = rgb565_to_rgb(data, width, height)
    stride = 1 + 3 * width
    return zlib.crc32(b"".join(rows[y * stride + 1:(y + 1) * stride]
                               for y in range(*GAME_ROWS)))


def png(width, height, scanlines):
    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body) & 0xffffffff))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(scanlines, 9)) + chunk(b"IEND", b""))


def parse(lines):
    """Return width, height, and pixels from one SCREENSHOT block. A last
    header field deflate=N gives the size of the raw deflate stream sent."""
    width = height = size = crc = None
    payload = []
    for line in lines:
        if line.startswith("SCREENSHOT_BEGIN "):
            fields = line.split()
            packed = None
            if len(fields) == 7 and fields[6].startswith("deflate="):
                packed = fields.pop()
            if len(fields) != 6 or fields[3] != "RGB565LE":
                raise ValueError("Unknown screenshot header")
            width, height, size, crc = int(fields[1]), int(fields[2]), int(fields[4]), int(fields[5], 16)
            packed = int(packed[8:]) if packed else None
            payload = []
        elif line.startswith("SS ") and width is not None:
            payload.append(line[3:].strip())
        elif line.startswith("SCREENSHOT_END") and width is not None:
            data = base64.b64decode("".join(payload), validate=True)
            if packed is not None:
                data = p4_serial.inflate(data, size) if len(data) == packed else None
            if (data is None or len(data) != size or size != width * height * 2
                    or zlib.crc32(data) != crc):
                raise ValueError("Screenshot data is damaged")
            return width, height, data
    raise ValueError("No complete screenshot (check the baud rate)")


def receive(request, attempts=ATTEMPTS, failed=None):
    """Parse request() lines, retrying damaged or incomplete pictures.
    Pass each failed attempt number and error to failed, if provided."""
    for attempt in range(1, attempts + 1):
        try:
            return parse(request())
        except (ValueError, TimeoutError) as error:
            if failed:
                failed(attempt, error)
            if attempt == attempts:
                raise


def capture(port, timeout, baud, command=b"screenshot",
            done=lambda line: line.startswith("SCREENSHOT_END")):
    """Sends the command and returns the lines up to the one done accepts."""
    import serial
    lines = []
    # The default open asserts DTR and RTS together, which keeps the board
    # running; changing either line alone resets it.
    with serial.Serial(port, baud, timeout=0.5) as device:
        device.reset_input_buffer()
        device.write(b"\n" + command + b"\n")
        end = time.monotonic() + timeout
        pending = b""
        while time.monotonic() < end:
            pending += device.read(4096)
            *complete, pending = pending.split(b"\n")
            for raw in complete:
                line = raw.decode("ascii", "replace").strip()
                lines.append(line)
                if done(line):
                    return lines
    return lines


def screen_done(line):
    return "SCREENCRC " in line or "Screen CRC failed" in line


def screen_crc(lines):
    """The SCREENCRC fields, from the log line of the screencrc command."""
    for line in lines:
        line = ANSI.sub("", line)
        if "Screen CRC failed" in line:
            raise ValueError(line)
        start = line.find("SCREENCRC ")
        if start >= 0:
            fields = dict(item.split("=", 1) for item in line[start:].split()[1:] if "=" in item)
            if {"lcd", "game"} <= fields.keys():
                return fields
    raise ValueError("No screen CRC received (check the baud rate)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="console serial port")
    parser.add_argument("output", type=Path, nargs="?", help="new PNG path")
    parser.add_argument("--crc", action="store_true",
                        help="print the screen CRCs instead of saving a picture")
    parser.add_argument("--timeout", type=float, default=60, help="seconds to wait")
    parser.add_argument("--raw", action="store_true", help="picture as is, not deflated")
    p4_serial.add_arguments(parser)
    p4_shots.add_arguments(parser)
    args = parser.parse_args()
    if args.crc == (args.output is not None):
        parser.error("give either OUTPUT or --crc")
    if args.output and args.output.exists():
        parser.error(f"{args.output} already exists")
    try:
        baud = p4_serial.baud(args)
        timeline = p4_shots.folder(args)
        if args.tag:
            p4_shots.clean_tag(args.tag)
    except ValueError as error:
        parser.error(str(error))
    if args.crc and args.tag:
        parser.error("--tag needs a picture")
    if args.crc:
        fields = screen_crc(capture(args.port, args.timeout, baud, b"screencrc", screen_done))
        print(f"lcd={fields['lcd']} game={fields['game']}")
        return 0
    try:
        width, height, data = receive(
            lambda: capture(args.port, args.timeout, baud,
                            b"screenshot raw" if args.raw else b"screenshot"),
            failed=lambda attempt, error: print(f"Attempt {attempt}: {error}", file=sys.stderr))
    except ValueError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(png(width, height, rgb565_to_rgb(data, width, height)))
    print(f"Saved {width}x{height} to {args.output}; lcd={zlib.crc32(data):08x} "
          f"game={game_crc(data, width, height):08x}")
    if timeline:
        name = p4_shots.archive(args.output, args.tag, timeline)
        print(f"Timeline: {name}" if name else "Timeline: same picture already listed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
