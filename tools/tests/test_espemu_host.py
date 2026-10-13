# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import importlib.util
import csv
import io
import json
from pathlib import Path
import socket
import struct
import tempfile
import threading
import time
import unittest
import zlib

spec = importlib.util.spec_from_file_location(
    "espemu_host", Path(__file__).resolve().parents[1] / "espemu-host.py")
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)


class HostTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name) / "game"
        root.mkdir()
        self.payload = bytes(range(256)) * 300
        game = root / "Disc name.bin"
        game.write_bytes(self.payload)
        outside = root.parent / "outside.bin"
        outside.write_bytes(b"outside")
        (root / "escape.bin").symlink_to(outside)
        self.state = host.State(game)
        self.server = host.DiscServer(("127.0.0.1", 0), host.DiscHandler)
        self.server.state = self.state
        self.addCleanup(self.server.server_close)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.shutdown)
        self.sock = socket.create_connection(self.server.server_address, timeout=2)
        self.addCleanup(self.sock.close)

    def call(self, command, a=0, b=0, c=0, data=b""):
        self.sock.sendall(host.REQUEST.pack(b"PCX1", command, len(data), a, b, c) + data)
        result, size = host.RESPONSE.unpack(host.receive(self.sock, 8))
        return result, bytes(host.receive(self.sock, size))

    def test_disc_seek_and_eof(self):
        path = b"/host/Disc name.bin"
        self.assertEqual(self.call(1), (len(path), path))
        fd, _ = self.call(2, data=b"/Disc name.bin")
        self.assertGreaterEqual(fd, 0)
        self.assertEqual(self.call(6, fd), (len(self.payload), b""))
        self.assertEqual(self.call(3, fd, 65536), (65536, self.payload[:65536]))
        self.assertEqual(self.call(5, fd, 0xffffffff, 2)[0], len(self.payload) - 1)
        self.assertEqual(self.call(3, fd, 10), (1, self.payload[-1:]))
        self.assertEqual(self.call(3, fd, 10), (0, b""))
        self.assertEqual(self.call(4, fd)[0], 0)
        self.assertEqual(self.call(3, fd, 1)[0], -9)

    def test_mount_boundary(self):
        for name in (b"/../outside.bin", b"/escape.bin"):
            self.assertEqual(self.call(2, data=name)[0], -13)
        self.assertEqual(self.call(2, data=b"/missing.bin")[0], -2)

    def test_video_colors_and_input_expiry(self):
        pixels = struct.pack("<III", 0x00ff0000, 0x0000ff00, 0x000000ff)
        self.assertEqual(self.call(7, 3, 1, 1, data=pixels)[0], 0)
        self.assertEqual(host.FRAME.unpack_from(self.state.frame), (1, 3, 1))
        png = host.frame_png(self.state.frame)
        offset = 8
        while offset < len(png):
            size, kind = struct.unpack_from(">I4s", png, offset)
            if kind == b"IDAT":
                raw = zlib.decompress(png[offset + 8:offset + 8 + size])
                self.assertEqual(raw, b"\x00\xff\x00\x00\x00\xff\x00\x00\x00\xff")
                break
            offset += size + 12
        else:
            self.fail("Missing PNG image data")
        # Mid-level channels catch accidental conversion through a 16-bit format.
        pixel = struct.pack("<I", 0x00123456)
        self.assertEqual(self.call(7, 1, 1, 1, data=pixel)[0], 0)
        self.assertEqual(self.state.frame[host.FRAME.size:], pixel)
        self.assertEqual(host.FRAME.unpack_from(self.state.frame), (2, 1, 1))
        self.assertEqual(self.call(7, 1025, 1, 1)[0], -22)
        self.assertEqual(self.call(7, 1, 1, 2, data=pixel)[0], -22)
        with self.state.lock:
            self.state.buttons = 8
            self.state.input_time = time.monotonic()
        self.assertEqual(self.call(8)[0], 8)
        with self.state.lock:
            self.state.input_time -= 2
        self.assertEqual(self.call(8)[0], 0)

    def test_profile_protocol_and_reconnect(self):
        baseline = profile_sample()
        self.assertEqual(self.call(9, data=json.dumps(baseline).encode())[0], 0)
        self.assertIsNone(self.state.profile["wall_fps"])
        bad = dict(baseline, version=2)
        self.assertEqual(self.call(9, data=json.dumps(bad).encode())[0], -22)
        self.assertEqual(self.call(9, data=b"[]")[0], -22)
        self.assertEqual(self.call(9, data=b"{broken")[0], -22)
        self.assertEqual(len(self.state.history), 1)
        sample = profile_sample(1, frames=12, interval_us=2000000, video=8, duplicates=4)
        self.assertEqual(self.call(9, data=json.dumps(sample).encode())[0], 0)
        self.assertEqual(self.state.profile["guest_fps"], 6)
        previous_session = self.state.session
        self.sock.close()
        deadline = time.monotonic() + 2
        while self.state.connected and time.monotonic() < deadline:
            time.sleep(0.01)
        self.sock = socket.create_connection(self.server.server_address, timeout=2)
        self.addCleanup(self.sock.close)
        self.assertEqual(self.call(9, data=json.dumps(baseline).encode())[0], 0)
        self.assertNotEqual(self.state.session, previous_session)
        self.assertIsNone(self.state.profile["wall_fps"])
        self.assertEqual(len(self.state.history), 1)

    def test_host_restart_creates_new_session(self):
        baseline = json.dumps(profile_sample()).encode()
        self.assertEqual(self.call(9, data=baseline)[0], 0)
        previous_session = self.state.session
        self.sock.close()
        deadline = time.monotonic() + 2
        while self.state.connected and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertFalse(self.state.connected)
        # A restarted host has fresh state but the browser retains its old ID.
        self.state = host.State(self.state.game)
        self.server.state = self.state
        self.sock = socket.create_connection(self.server.server_address, timeout=2)
        self.addCleanup(self.sock.close)
        self.assertEqual(self.call(9, data=baseline)[0], 0)
        self.assertNotEqual(self.state.session, previous_session)
        self.assertIsNone(self.state.profile["wall_fps"])
        self.assertEqual(len(self.state.history), 1)


def profile_sample(sequence=0, **values):
    sample = dict.fromkeys(host.PROFILE_FIELDS, 0)
    sample.update(version=1, sequence=sequence, guest_us=1000000 + sequence * 2000000,
                  fps_millihz=60000, sample_rate=44100, video_output=1)
    sample.update(values)
    sample["total_frames"] = sample["frames"]
    sample.update({phase: dict(count=0, total_us=0, max_us=0) for phase in host.PROFILE_PHASES})
    return sample


class ProfileTest(unittest.TestCase):
    def test_guest_and_wall_rates_and_csv(self):
        stream = io.StringIO()
        state = host.State(Path("disc.bin"), stream)
        state.record_profile(json.dumps(profile_sample()), 100)
        state.frames = 8
        sample = profile_sample(1, frames=12, interval_us=2000000, video=8, duplicates=4)
        sample["run"] = dict(count=12, total_us=1800000, max_us=200000)
        state.record_profile(json.dumps(sample), 110)
        self.assertEqual(state.profile["guest_fps"], 6)
        self.assertEqual(state.profile["wall_fps"], 1.2)
        self.assertEqual(state.profile["guest_speed"], 10)
        self.assertEqual(state.profile["wall_speed"], 2)
        self.assertEqual(state.profile["received_video_fps"], 0.8)
        rows = list(csv.DictReader(io.StringIO(stream.getvalue())))
        self.assertEqual(len(rows), 2)
        self.assertEqual(rows[1]["run_max_us"], "200000")
        self.assertEqual(rows[1]["run_total_us"], "1800000")
        self.assertEqual(rows[1]["duplicates"], "4")

    def test_pal_and_video_output_disabled(self):
        state = host.State(Path("disc.bin"))
        baseline = profile_sample(region=1, fps_millihz=50000, video_output=0)
        state.record_profile(json.dumps(baseline), 0)
        sample = profile_sample(1, frames=100, interval_us=2000000, video=100,
                                region=1, fps_millihz=50000, video_output=0)
        state.record_profile(json.dumps(sample), 4)
        self.assertEqual(state.profile["guest_speed"], 100)
        self.assertEqual(state.profile["wall_speed"], 50)
        self.assertEqual(state.profile["received_video_fps"], 0)

    def test_invalid_intervals_and_counters(self):
        state = host.State(Path("disc.bin"))
        baseline = profile_sample()
        state.record_profile(json.dumps(baseline), 0)
        for update in ({"guest_us": 0}, {"frames": 1}, {"sequence": 2}, {"interval_us": 123}):
            sample = profile_sample(1, interval_us=2000000)
            sample.update(update)
            with self.assertRaises(ValueError):
                state.record_profile(json.dumps(sample), 4)
        for value in (-1, 1.2, True, None):
            with self.assertRaises(ValueError):
                host.decode_profile(json.dumps(dict(baseline, frames=value)))
        baseline["copy"]["max_us"] = 1
        with self.assertRaises(ValueError):
            host.decode_profile(json.dumps(baseline))


if __name__ == "__main__":
    unittest.main()
