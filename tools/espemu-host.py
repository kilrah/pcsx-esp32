#!/usr/bin/env python3
# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

"""Read-only disc server and XRGB8888 browser viewer for ESP-EMU.

Wire format: little-endian PCX1, command, payload size, three uint32 arguments.
Replies contain an int32 result (negative errno) and uint32 payload size.
Commands: game=1, open=2, read=3, close=4, seek=5, size=6, video=7, input=8,
profile=9 (UTF-8 JSON, schema version 1).
Video arguments: width, height, libretro pixel format (1 = XRGB8888).
"""

import argparse
from collections import deque
import csv
import errno
import http.server
import io
import json
import os
from pathlib import Path
import socket
import socketserver
import struct
import threading
import time
import uuid
import zlib

REQUEST = struct.Struct("<4sIIIII")
RESPONSE = struct.Struct("<iI")
FRAME = struct.Struct("<III")
MAX_FRAME = 1024 * 512 * 4
PROFILE_PHASES = ("run", "core", "cpu", "gte", "gpu", "spu", "mdec", "cd", "vout", "hw",
                  "rcnt", "wait", "gpu_wait", "copy", "scale", "scale_wait",
                  "scale_submit", "video_rpc", "input_rpc", "disc_rpc", "report")
PROFILE_FIELDS = ("version", "sequence", "guest_us", "interval_us", "frames", "total_frames",
                  "video", "duplicates", "audio_frames", "read_calls", "read_bytes", "seek_calls",
                  "disc_errors", "width", "height", "fps_millihz", "sample_rate", "region",
                  "video_output", "cpu0", "cpu1", "sram_free", "sram_min", "sram_block",
                  "psram_free", "psram_min", "psram_total", "stack_free")
DERIVED_FIELDS = ("game", "session", "host_s", "wall_interval_s", "guest_fps", "wall_fps",
                  "guest_speed", "wall_speed", "received_video_fps")
CSV_FIELDS = DERIVED_FIELDS + PROFILE_FIELDS + tuple(
    f"{phase}_{field}" for phase in PROFILE_PHASES for field in ("count", "total_us", "max_us"))


def decode_profile(data):
    sample = json.loads(data)
    if not isinstance(sample, dict) or set(sample) != set(PROFILE_FIELDS + PROFILE_PHASES):
        raise ValueError("Invalid profile fields")
    for key in PROFILE_FIELDS:
        value = sample[key]
        limit = (1 << 64) if key == "guest_us" else (1 << 32)
        if type(value) is not int or not 0 <= value < limit:
            raise ValueError("Invalid profile counter")
    if (sample["version"] != 1 or not 0 < sample["fps_millihz"] <= 100000
            or sample["cpu0"] > 100 or sample["cpu1"] > 100
            or sample["region"] > 1 or sample["video_output"] > 1
            or sample["width"] > 1024 or sample["height"] > 512):
        raise ValueError("Invalid profile metadata")
    for phase in PROFILE_PHASES:
        values = sample[phase]
        if not isinstance(values, dict) or set(values) != {"count", "total_us", "max_us"}:
            raise ValueError("Invalid profile phase")
        if any(type(v) is not int or not 0 <= v < (1 << 64) for v in values.values()):
            raise ValueError("Invalid phase counter")
        if values["max_us"] > values["total_us"] or (not values["count"] and values["total_us"]):
            raise ValueError("Invalid phase duration")
    return sample


def profile_row(sample):
    row = {key: sample[key] for key in DERIVED_FIELDS + PROFILE_FIELDS}
    for phase in PROFILE_PHASES:
        row.update((f"{phase}_{key}", value) for key, value in sample[phase].items())
    return row


class State:
    def __init__(self, game, metrics=None):
        self.game = game.resolve()
        self.root = self.game.parent
        self.lock = threading.Lock()
        self.guest_lock = threading.Lock()
        self.frame = None
        self.frames = 0
        self.read_bytes = 0
        self.buttons = 0
        self.input_time = 0
        self.connected = False
        self.session = None
        self.profile = None
        self.history = deque(maxlen=120)
        self.profile_time = None
        self.profile_video = 0
        self.metrics = metrics
        self.csv = csv.DictWriter(metrics, fieldnames=CSV_FIELDS) if metrics else None
        if self.csv:
            self.csv.writeheader()
            self.metrics.flush()

    def record_profile(self, data, now):
        sample = decode_profile(data)
        previous = self.profile
        if previous is None:
            if sample["sequence"] or sample["frames"] or sample["total_frames"] or sample["interval_us"]:
                raise ValueError("Missing profile baseline")
        elif (sample["sequence"] != previous["sequence"] + 1
              or sample["guest_us"] <= previous["guest_us"]
              or sample["interval_us"] != sample["guest_us"] - previous["guest_us"]
              or sample["frames"] != sample["total_frames"] - previous["total_frames"]):
            raise ValueError("Inconsistent profile interval")
        wall = now - self.profile_time if previous else 0
        guest = sample["interval_us"] / 1e6
        target = sample["fps_millihz"] / 1000
        sample.update(game=self.game.name, session=self.session, host_s=now, wall_interval_s=wall,
                      guest_fps=sample["frames"] / guest if guest else None,
                      wall_fps=sample["frames"] / wall if wall > 0 else None,
                      received_video_fps=(self.frames - self.profile_video) / wall if wall > 0 else None)
        sample["guest_speed"] = sample["guest_fps"] * 100 / target if guest else None
        sample["wall_speed"] = sample["wall_fps"] * 100 / target if wall > 0 else None
        self.profile = sample
        self.profile_time = now
        self.profile_video = self.frames
        self.history.append(sample)
        if self.csv:
            self.csv.writerow(profile_row(sample))
            self.metrics.flush()

    def resolve(self, name):
        path = (self.root / name.lstrip("/")).resolve()
        if not path.is_relative_to(self.root):
            raise PermissionError(errno.EACCES, "Path outside game directory")
        if not path.is_file():
            raise FileNotFoundError(errno.ENOENT, "File not found")
        if path.stat().st_size > 0x7fffffff:
            raise OSError(errno.EINVAL, "File exceeds 32-bit seek range")
        return path


def receive(sock, size):
    data = bytearray(size)
    view = memoryview(data)
    while view:
        count = sock.recv_into(view)
        if not count:
            raise EOFError
        view = view[count:]
    return data


class DiscHandler(socketserver.BaseRequestHandler):
    def handle(self):
        state = self.server.state
        if not state.guest_lock.acquire(blocking=False):
            return
        files = {}
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.request.settimeout(120)
        with state.lock:
            state.connected = True
            state.frame = None
            state.frames = 0
            state.read_bytes = 0
            state.buttons = 0
            state.session = uuid.uuid4().hex
            state.profile = state.profile_time = None
            state.profile_video = 0
            state.history.clear()
        print("ESP-EMU connected", flush=True)
        try:
            while True:
                magic, command, size, a, b, c = REQUEST.unpack(receive(self.request, REQUEST.size))
                if magic != b"PCX1" or size > MAX_FRAME or (command == 9 and size > 3072):
                    raise ValueError("Invalid request header")
                data = receive(self.request, size)
                result, reply = 0, b""
                try:
                    if command == 1:
                        reply = ("/host/" + state.game.name).encode("utf-8")
                        result = len(reply)
                    elif command == 2:
                        if len(files) >= 16:
                            raise OSError(errno.EMFILE, "Too many files")
                        path = state.resolve(data.decode("utf-8"))
                        result = next(fd for fd in range(16) if fd not in files)
                        files[result] = path.open("rb")
                        print(f"Open: {path.name} ({path.stat().st_size} bytes)", flush=True)
                    elif command == 3:
                        if b > 65536:
                            raise ValueError("Read too large")
                        reply = files[a].read(b)
                        result = len(reply)
                        with state.lock:
                            state.read_bytes += result
                    elif command == 4:
                        files.pop(a).close()
                    elif command == 5:
                        offset = b if b < 0x80000000 else b - 0x100000000
                        result = files[a].seek(offset, c)
                        if result > 0x7fffffff:
                            raise ValueError("Seek exceeds 32-bit range")
                    elif command == 6:
                        result = os.fstat(files[a].fileno()).st_size
                    elif command == 7:
                        if not (0 < a <= 1024 and 0 < b <= 512 and c == 1 and size == a * b * 4):
                            raise ValueError("Invalid XRGB8888 frame")
                        with state.lock:
                            state.frames += 1
                            state.frame = FRAME.pack(state.frames, a, b) + data
                            number = state.frames
                        if number == 1 or number % 60 == 0:
                            print(f"Video frame {number}: {a}x{b}", flush=True)
                    elif command == 8:
                        with state.lock:
                            result = state.buttons if time.monotonic() - state.input_time < 1 else 0
                    elif command == 9:
                        with state.lock:
                            state.record_profile(data, time.monotonic())
                    else:
                        raise ValueError("Unknown command")
                except FileNotFoundError:
                    result = -2
                except PermissionError:
                    result = -13
                except KeyError:
                    result = -9
                except (ValueError, UnicodeError):
                    result = -22
                except OSError:
                    result = -5
                self.request.sendall(RESPONSE.pack(result, len(reply)) + reply)
        except (EOFError, OSError, ValueError) as error:
            print(f"ESP-EMU disconnected: {error}", flush=True)
        finally:
            for stream in files.values():
                stream.close()
            with state.lock:
                state.connected = False
                state.buttons = 0
            state.guest_lock.release()


def frame_png(frame):
    _, width, height = FRAME.unpack_from(frame)
    rows = bytearray()
    pixels = memoryview(frame)[FRAME.size:]
    for y in range(height):
        rows.append(0)
        for x in range(width):
            offset = (y * width + x) * 4
            rows.extend((pixels[offset + 2], pixels[offset + 1], pixels[offset]))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


class ViewerHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def respond(self, status, mime, data=b""):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        state = self.server.state
        if self.path == "/":
            self.respond(200, "text/html; charset=utf-8", Path(__file__).with_name("espemu-viewer.html").read_bytes())
        elif self.path in ("/frame", "/frame.png"):
            with state.lock:
                frame = state.frame
            if frame is None:
                self.respond(204, "application/octet-stream")
            elif self.path == "/frame.png":
                self.respond(200, "image/png", frame_png(frame))
            else:
                self.respond(200, "application/octet-stream", frame)
        elif self.path == "/status":
            with state.lock:
                data = dict(game=state.game.name, connected=state.connected,
                            session=state.session, frames=state.frames, read_bytes=state.read_bytes,
                            profile=state.profile, history=list(state.history),
                            profile_age_s=time.monotonic() - state.profile_time
                            if state.profile_time is not None else None)
            self.respond(200, "application/json", json.dumps(data).encode())
        elif self.path == "/metrics.csv":
            with state.lock:
                samples = list(state.history)
            stream = io.StringIO(newline="")
            writer = csv.DictWriter(stream, fieldnames=CSV_FIELDS)
            writer.writeheader()
            writer.writerows(profile_row(sample) for sample in samples)
            self.respond(200, "text/csv; charset=utf-8", stream.getvalue().encode())
        else:
            self.respond(404, "text/plain", b"Not found")

    def do_POST(self):
        if self.path != "/input":
            self.respond(404, "text/plain")
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 5:
                raise ValueError
            buttons = int(self.rfile.read(length))
            if not 0 <= buttons <= 65535:
                raise ValueError
        except ValueError:
            self.respond(400, "text/plain")
            return
        with self.server.state.lock:
            self.server.state.buttons = buttons
            self.server.state.input_time = time.monotonic()
        self.respond(204, "text/plain")


class DiscServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path, help="Game CUE, BIN, or other supported image")
    parser.add_argument("--port", type=int, default=24681)
    parser.add_argument("--http-port", type=int, default=8765)
    parser.add_argument("--metrics", type=Path, help="Write profile samples to a new CSV file")
    args = parser.parse_args()
    game = args.game.expanduser().resolve()
    if not game.is_file():
        parser.error(f"Game file not found: {game}")
    metrics = None
    if args.metrics:
        args.metrics.parent.mkdir(parents=True, exist_ok=True)
        metrics = args.metrics.open("x", newline="")
    state = State(game, metrics)
    with DiscServer(("127.0.0.1", args.port), DiscHandler) as disc:
        with http.server.ThreadingHTTPServer(("127.0.0.1", args.http_port), ViewerHandler) as viewer:
            disc.state = viewer.state = state
            threading.Thread(target=disc.serve_forever, daemon=True).start()
            print(f"Game: {game}\nDisc server: 127.0.0.1:{args.port}\n"
                  f"Viewer: http://127.0.0.1:{args.http_port}", flush=True)
            try:
                viewer.serve_forever()
            except KeyboardInterrupt:
                pass
            finally:
                disc.shutdown()
                if metrics:
                    metrics.close()


if __name__ == "__main__":
    main()
