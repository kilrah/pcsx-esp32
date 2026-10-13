#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""Save the P4 Nano panel picture as a PNG through the console UART."""

import argparse
import base64
import struct
import sys
import time
import zlib
from pathlib import Path


def rgb565_to_rgb(data, width, height):
    """Convert little-endian RGB565 to PNG scanlines with filter bytes."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for (pixel,) in struct.iter_unpack("<H", data[y * width * 2:(y + 1) * width * 2]):
            r, g, b = pixel >> 11, pixel >> 5 & 63, pixel & 31
            rows += bytes((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))
    return bytes(rows)


def png(width, height, scanlines):
    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body
                + struct.pack(">I", zlib.crc32(kind + body) & 0xffffffff))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(scanlines, 9)) + chunk(b"IEND", b""))


def parse(lines):
    """Return width, height, and pixels from one SCREENSHOT block."""
    width = height = size = crc = None
    payload = []
    for line in lines:
        if line.startswith("SCREENSHOT_BEGIN "):
            fields = line.split()
            if len(fields) != 6 or fields[3] != "RGB565LE":
                raise ValueError("Unknown screenshot header")
            width, height, size, crc = int(fields[1]), int(fields[2]), int(fields[4]), int(fields[5], 16)
            payload = []
        elif line.startswith("SS ") and width is not None:
            payload.append(line[3:].strip())
        elif line.startswith("SCREENSHOT_END") and width is not None:
            data = base64.b64decode("".join(payload), validate=True)
            if len(data) != size or size != width * height * 2 or zlib.crc32(data) != crc:
                raise ValueError("Screenshot data is damaged")
            return width, height, data
    raise ValueError("No complete screenshot")


def capture(port, timeout):
    import serial
    lines = []
    # The default open asserts DTR and RTS together, which keeps the board
    # running; changing either line alone resets it.
    with serial.Serial(port, 115200, timeout=0.5) as device:
        device.reset_input_buffer()
        device.write(b"\nscreenshot\n")
        end = time.monotonic() + timeout
        pending = b""
        while time.monotonic() < end:
            pending += device.read(4096)
            *complete, pending = pending.split(b"\n")
            for raw in complete:
                line = raw.decode("ascii", "replace").strip()
                lines.append(line)
                if line.startswith("SCREENSHOT_END"):
                    return lines
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="console serial port")
    parser.add_argument("output", type=Path, help="new PNG path")
    parser.add_argument("--timeout", type=float, default=60, help="seconds to wait")
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"{args.output} already exists")
    width, height, data = parse(capture(args.port, args.timeout))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(png(width, height, rgb565_to_rgb(data, width, height)))
    print(f"Saved {width}x{height} to {args.output}")


if __name__ == "__main__":
    sys.exit(main())
