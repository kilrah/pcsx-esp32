# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

import os
from pathlib import Path
import select
import shutil
import signal
import struct
import subprocess
import tempfile
import time
import unittest


REPO = Path(__file__).resolve().parents[2]
PAD = REPO / "tools/serial-pad"
MESSAGE = struct.Struct(">IHHIIQHH")


class Reader:
    """INPUT messages from the pty in order: (time read, buttons, command).
    Bytes of a message not yet whole and messages not yet taken stay for the
    next call, whatever the read sizes."""

    def __init__(self, fd):
        self.fd, self.data, self.queue = fd, b"", []

    def read(self, seconds):
        if select.select([self.fd], [], [], seconds)[0]:
            self.data += os.read(self.fd, 4096)
            now = time.monotonic()
            while len(self.data) >= MESSAGE.size:
                magic, version, kind, size, _, _, buttons, command = MESSAGE.unpack_from(self.data)
                assert (magic, version, kind, size) == (0x89505358, 1, 3, 4)
                self.queue.append((now, buttons, command))
                self.data = self.data[MESSAGE.size:]

    def take(self, count, seconds, skip_requests=False):
        """The next count messages, waiting at most seconds. With
        skip_requests, status requests before the first one taken are left
        out (they were sent before the app read a reply)."""
        out, end = [], time.monotonic() + seconds
        while len(out) < count:
            if self.queue:
                message = self.queue.pop(0)
                if not (skip_requests and not out and message[2] == 3):
                    out.append(message)
            elif time.monotonic() < end:
                self.read(min(0.05, max(0.0, end - time.monotonic())))
            else:
                break
        return out


def parse(data):
    """INPUT messages in data: (buttons, command). Messages are whole; only
    the last one may be cut, when the app quits with a full port."""
    whole = len(data) - len(data) % MESSAGE.size
    assert b"\x89PSX".startswith(data[whole:whole + 4]), data
    out = []
    for offset in range(0, whole, MESSAGE.size):
        magic, version, kind, size, _, _, buttons, command = MESSAGE.unpack_from(data, offset)
        assert (magic, version, kind, size) == (0x89505358, 1, 3, 4), data[offset:]
        out.append((buttons, command))
    return out


def sdl_flags(kind="--cflags"):
    """SDL2 compile (or link) flags, or None when SDL2 is not installed."""
    for command in (["sdl2-config", kind], ["pkg-config", kind, "sdl2"]):
        if shutil.which(command[0]):
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode == 0:
                return result.stdout.split()
    return None


def sdl_cflags():
    return sdl_flags()


@unittest.skipUnless(shutil.which("cc") and sdl_cflags() is not None, "cc and SDL2 required")
class SerialPadTest(unittest.TestCase):
    def test_keys_and_pad(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "serial_pad_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", *sdl_cflags(),
                "-I" + str(PAD / "src"), "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/serial_pad_test.c"), str(PAD / "src/pad.c"),
                str(PAD / "src/keys.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which("cmake") and hasattr(os, "openpty"), "CMake and pty required")
    def test_app_on_a_pty(self):
        """Builds the app and runs it on a pty with SDL's dummy video: status
        requests until a reply, then buttons (none without focus) every
        100 ms, and status 0 after SIGINT (serial_pad_session_test checks the
        last release). A busy host delays the app and the reads, so the
        checks wait for messages and bound only how soon they come: a message
        is read after it is sent, and the app sends no sooner than its period
        after the start or the reply."""
        with tempfile.TemporaryDirectory() as directory:
            for step in (["cmake", "-S", str(PAD), "-B", directory],
                         ["cmake", "--build", directory]):
                result = subprocess.run(step, capture_output=True, text=True, timeout=300)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            master, slave = os.openpty()
            start = time.monotonic()
            # A shell starts background jobs with SIGINT ignored, and SDL then
            # leaves SIGINT alone: give the app the default, as at a terminal.
            app = subprocess.Popen(
                [str(Path(directory) / "serial-pad"), os.ttyname(slave), "--baud", "115200"],
                env={**os.environ, "SDL_VIDEODRIVER": "dummy"},
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL))
            try:
                reader = Reader(master)
                # A status request every 500 ms: the third no sooner than 1 s in
                probes = reader.take(3, 30)
                self.assertEqual(len(probes), 3, probes)
                self.assertTrue(all(b == 0 and c == 3 for _, b, c in probes), probes)
                self.assertGreater(probes[2][0] - start, 2 * 0.49, probes)
                reply = time.monotonic()
                os.write(master, b"I (5) p4_nano_console: SERIAL seq=1 command=status slot=0 "
                         b"result=done\r\n")
                # Buttons every 100 ms (1 ms ticks); requests may still come
                # before the app reads the reply.
                sent = reader.take(10, 30, skip_requests=True)
                self.assertEqual(len(sent), 10, sent)
                self.assertTrue(all(b == 0 and c == 0 for _, b, c in sent), sent)
                self.assertGreater(sent[9][0] - reply, 9 * 0.099, (reply, sent))
                app.send_signal(signal.SIGINT)
                self.assertEqual(app.wait(timeout=30), 0)
            finally:
                if app.poll() is None:
                    app.kill()
                output = app.communicate()[0].decode(errors="replace")
                os.close(master)
                os.close(slave)
            self.assertIn("SERIAL seq=1 command=status", output)

    def test_session(self):
        """The app's serial loop and quit path on a scripted port: a message
        left unsent at a new boot is dropped, also half sent; a failed last
        release exits with status 1."""
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "serial_pad_session_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g",
                *sdl_cflags(), "-I" + str(PAD / "src"),
                "-I" + str(REPO / "components/pcsx_platform/include"),
                str(REPO / "tools/tests/serial_pad_session_test.c"), str(PAD / "src/pad.c"),
                str(PAD / "src/keys.c"), *sdl_flags("--libs"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30,
                                    env={**os.environ, "SDL_VIDEODRIVER": "dummy"})
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)
            self.assertEqual(result.stderr.count("Serial write failed"), 1, result.stderr)

    @unittest.skipUnless(hasattr(os, "openpty"), "pty required")
    def test_port_write_faults(self):
        """Runs the app on a pty with its port writes replaced: a full port
        does not hold quitting, a write error exits with status 1, and short
        writes still give whole messages."""
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "serial_pad_write_probe"
            flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", *sdl_cflags(),
                     "-I" + str(PAD / "src"),
                     "-I" + str(REPO / "components/pcsx_platform/include")]
            objects = []
            for source, define in (("main.c", "-Dmain=app_main"),
                                   ("serial.c", "-Dwrite=probe_write")):
                objects.append(str(Path(directory) / (source + ".o")))
                build = subprocess.run([shutil.which("cc"), *flags, define, "-c",
                                        str(PAD / "src" / source), "-o", objects[-1]],
                                       capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            build = subprocess.run([
                shutil.which("cc"), *flags, str(REPO / "tools/tests/serial_pad_write_probe.c"),
                str(PAD / "src/pad.c"), str(PAD / "src/keys.c"), *objects, *sdl_flags("--libs"),
                "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)

            # The reply goes out once a whole status request arrived: a reply
            # before the request (a slow start on a busy host) would let the app
            # start without one.
            def run(mode, quit, reply=False):
                master, slave = os.openpty()
                app = subprocess.Popen(
                    [str(binary), os.ttyname(slave), "--baud", "115200"],
                    env={**os.environ, "SDL_VIDEODRIVER": "dummy", "PROBE_WRITE": mode,
                         **quit},
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                data, start = b"", time.monotonic()
                try:
                    while app.poll() is None and time.monotonic() - start < 60:
                        if select.select([master], [], [], 0.05)[0]:
                            data += os.read(master, 4096)
                        if reply and any(c == 3 for _, c in parse(data)):
                            os.write(master, b"I (5) p4_nano_console: SERIAL seq=1 "
                                     b"command=status slot=0 result=done\r\n")
                            reply = False
                    code = app.poll()
                    while select.select([master], [], [], 0.05)[0]:
                        data += os.read(master, 4096)
                finally:
                    if app.poll() is None:
                        app.kill()
                    output = app.communicate()[0].decode(errors="replace")
                    os.close(master)
                    os.close(slave)
                self.assertIsNotNone(code, mode + " did not quit\n" + output)
                return code, parse(data), output

            after = lambda ms: {"PROBE_QUIT_MS": str(ms)}
            code, sent, output = run("normal", after(500))
            self.assertEqual((code, len(sent) > 0), (0, True), output)
            code, sent, output = run("full", after(500))
            self.assertEqual((code, sent), (0, []), output)
            # Full from the first whole button message on, while messages wait
            # and for the last release
            code, sent, output = run("stall", after(500), reply=True)
            self.assertEqual(code, 0, output)
            self.assertTrue(any(c == 0 for _, c in sent), sent)
            code, sent, output = run("error", after(500))
            self.assertEqual(code, 1, output)
            self.assertIn("Serial write failed", output)
            # Quits after six whole button messages, however long the writes
            # take and however many requests came first.
            code, sent, output = run("slow", {"PROBE_QUIT_BUTTONS": "6"}, reply=True)
            self.assertEqual(code, 0, output)
            self.assertTrue(any(c == 3 for _, c in sent), sent)
            self.assertGreaterEqual(len([1 for _, c in sent if c == 0]), 6, sent)


if __name__ == "__main__":
    unittest.main()
