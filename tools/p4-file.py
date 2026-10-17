#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later
"""List and copy files from the P4 Nano SD card through the console UART.

get holds the game between frames for the transfer (the SD card also holds
the disc image); it is refused inside a measured range. Each 64 KiB chunk has
a CRC32: damaged or missing chunks are requested again. Chunks come deflated
when that makes them smaller (--raw: as is). Uncompressed, a transfer takes
about 7 s per MB at 2000000 baud."""

import argparse
import base64
import binascii
from pathlib import Path
import re
import sys
import time
import zlib

# Next to this script; also found when Python runs with -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import p4_serial

ANSI = re.compile(r"\x1b\[[0-9;]*m")
BEGIN = re.compile(r"FILE_BEGIN size=(\d+) chunk=(\d+) chunks=(\d+) path=(.*)$")
CHUNK = re.compile(r"FILE_CHUNK index=(\d+) offset=(\d+) size=(\d+) crc=([0-9a-f]{8})"
                   r"(?: deflate=(\d+))?$")
END = re.compile(r"FILE_END(?: crc=([0-9a-f]{8}))?$")
ENTRY = re.compile(r"^FL (\d+|-) (.+)$")
FATAL = ("Guru Meditation", "abort()", "Rebooting")
# Bytes sent per file byte: base64 lines "FD " + 76 characters + CRLF per 57 bytes.
WIRE = (3 + 76 + 2) / 57


class Console:
    def __init__(self, device, clock=time.monotonic):
        self.device = device
        self.clock = clock
        self.pending = b""
        self.queue = []

    def command(self, text):
        self.device.reset_input_buffer()
        self.pending = b""
        self.queue = []
        data = b"\n" + text.encode() + b"\n"
        if self.device.write(data) != len(data):
            raise RuntimeError("Short serial write")
        self.device.flush()

    def line(self, timeout):
        """The next console line; TimeoutError after timeout seconds without one."""
        end = self.clock() + timeout
        while not self.queue:
            if self.clock() >= end:
                raise TimeoutError("No reply from the console (check the baud rate)")
            *lines, self.pending = (self.pending + self.device.read(4096)).split(b"\n")
            if len(self.pending) > 65536:
                raise RuntimeError("Unterminated console output")
            self.queue = [ANSI.sub("", raw.decode("utf-8", "replace")).strip() for raw in lines]
        line = self.queue.pop(0)
        if any(text in line for text in FATAL):
            raise RuntimeError(line)
        return line


def failed(line):
    """The reason of a FILE_ERROR line, else None."""
    start = line.find("FILE_ERROR ")
    return line[start + 11:] if start >= 0 else None


def list_dir(console, folder, timeout=10):
    """(size or None for a folder, name) of each entry. Only listing lines
    extend the timeout, not game log lines."""
    console.command(f"file ls {folder}")
    entries, started = [], False
    deadline = console.clock() + timeout
    while True:
        line = console.line(max(deadline - console.clock(), 0))
        if failed(line):
            raise RuntimeError(f"{folder}: {failed(line)}")
        if line.startswith("FILE_LS path="):
            started = True
        elif started and line.startswith("FILE_LS_END"):
            return entries
        elif started and ENTRY.match(line):
            size, name = ENTRY.match(line).groups()
            entries.append((None if size == "-" else int(size), name))
        else:
            continue
        deadline = console.clock() + timeout


def receive(console, command, timeout, progress=None):
    """Sends a get or part command. Returns the FILE_BEGIN fields, the chunks
    whose index, offset, size and CRC match, their payload sizes, and
    the CRC of FILE_END (None without one). Only file lines extend the
    timeout: once the game runs again, its log lines do not."""
    console.command(command)
    deadline = console.clock() + timeout
    while True:
        line = console.line(max(deadline - console.clock(), 0))
        if failed(line):
            raise RuntimeError(f"{command}: {failed(line)}")
        begin = BEGIN.search(line)
        if begin:
            break
    info = {"size": int(begin[1]), "chunk": int(begin[2]), "chunks": int(begin[3]),
            "path": begin[4]}
    if not info["chunk"] or info["chunks"] != -(-info["size"] // info["chunk"]):
        raise RuntimeError(f"{command}: inconsistent {line}")
    if progress:
        progress(info, None)
    chunks, sent, header, payload, end_crc = {}, {}, None, [], None

    def close():
        if header is None:
            return
        index, _, size, crc, packed = header
        try:
            data = base64.b64decode("".join(payload), validate=True)
        except (binascii.Error, ValueError):
            return
        wire = len(data)
        if packed is not None:
            data = p4_serial.inflate(data, size) if wire == packed else None
        if data is not None and len(data) == size and zlib.crc32(data) == crc:
            chunks[index], sent[index] = data, wire
            if progress:
                progress(info, index)

    deadline = console.clock() + timeout
    while True:
        try:
            line = console.line(max(deadline - console.clock(), 0))
        except TimeoutError:
            # The end line was lost: the chunks so far still count.
            break
        if failed(line):
            raise RuntimeError(f"{command}: {failed(line)}")
        chunk, end = CHUNK.search(line), END.search(line)
        if chunk:
            close()
            index, offset, size = int(chunk[1]), int(chunk[2]), int(chunk[3])
            packed = int(chunk[5]) if chunk[5] else None
            expected = min(info["chunk"], info["size"] - index * info["chunk"])
            # A header that does not fit the file drops its data lines.
            ok = index < info["chunks"] and offset == index * info["chunk"] and size == expected
            header = (index, offset, size, int(chunk[4], 16), packed) if ok else None
            payload = []
        elif line.startswith("FD ") and header is not None:
            payload.append(line[3:])
        elif end:
            end_crc = int(end[1], 16) if end[1] else None
            break
        else:
            continue
        deadline = console.clock() + timeout
    close()
    return info, chunks, sent, end_crc


def seconds(size, baud):
    return size * WIRE * 10 / baud


def get(console, path, attempts=3, timeout=10, baud=p4_serial.DEFAULT_BAUD, log=None,
        raw=False):
    """The file at path; damaged or missing chunks are requested again up to
    attempts times each. raw asks for chunks as they are, not deflated."""
    log = log or (lambda text: None)
    start = time.monotonic()
    prefix = "file raw" if raw else "file"

    def progress(info, index):
        if index is None:
            log(f"{info['path']}: {info['size']} bytes in {info['chunks']} chunks, "
                f"about {seconds(info['size'], baud):.0f} s{'' if raw else ' uncompressed'}")
        else:
            done = min((index + 1) * info["chunk"], info["size"])
            rate = done / 1024 / max(time.monotonic() - start, 1e-3)
            log(f"chunk {index + 1}/{info['chunks']}, {rate:.0f} KiB/s")

    info, chunks, sent, end_crc = receive(console, f"{prefix} get {path}", timeout, progress)
    for attempt in range(attempts):
        missing = [i for i in range(info["chunks"]) if i not in chunks]
        if not missing:
            break
        log(f"requesting {len(missing)} chunks again: {missing}")
        for index in missing:
            again, more, wire, _ = receive(console, f"{prefix} part {index} 1 {path}", timeout)
            if again != info:
                raise RuntimeError(f"{path} changed: {again} after {info}")
            if index in more:
                chunks[index], sent[index] = more[index], wire[index]
    missing = [i for i in range(info["chunks"]) if i not in chunks]
    if missing:
        raise RuntimeError(f"Chunks {missing} still damaged after {attempts} attempts")
    data = b"".join(chunks[i] for i in range(info["chunks"]))
    if len(data) != info["size"]:
        raise RuntimeError(f"Received {len(data)} bytes, expected {info['size']}")
    if end_crc is not None and zlib.crc32(data) != end_crc:
        raise RuntimeError(f"File CRC {zlib.crc32(data):08x}, expected {end_crc:08x}")
    if end_crc is None:
        log("no FILE_END line: the file CRC rests on the chunk CRCs")
    if not raw and data:
        log(f"{sum(sent.values())} payload bytes in the accepted chunks "
            f"({sum(sent.values()) / len(data):.0%}), "
            f"{len(data) / 1024 / max(time.monotonic() - start, 1e-3):.0f} KiB/s")
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    actions = parser.add_subparsers(dest="action", required=True)
    listing = actions.add_parser("ls", help="list a folder under /sdcard")
    listing.add_argument("folder", nargs="?", default="/sdcard")
    copy = actions.add_parser("get", help="copy a file from /sdcard")
    copy.add_argument("path")
    copy.add_argument("output", type=Path, help="new local file")
    copy.add_argument("--attempts", type=int, default=3,
                      help="requests per damaged chunk (default 3)")
    copy.add_argument("--raw", action="store_true", help="chunks as they are, not deflated")
    parser.add_argument("--timeout", type=float, default=10,
                        help="seconds without listing or file progress before giving up")
    p4_serial.add_arguments(parser)
    args = parser.parse_args()
    try:
        baud = p4_serial.baud(args)
    except ValueError as error:
        parser.error(str(error))
    if args.action == "get" and args.output.exists():
        parser.error(f"{args.output} already exists")

    import serial
    try:
        # As with p4-state.py, leave DTR and RTS asserted together.
        with serial.Serial(args.port, baud, timeout=0.1) as device:
            console = Console(device)
            if args.action == "ls":
                for size, name in list_dir(console, args.folder, args.timeout):
                    print(f"{'-' if size is None else size:>10} {name}")
                return 0
            data = get(console, args.path, args.attempts, args.timeout, baud,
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
