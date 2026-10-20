# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t fps_millihz = 59940;
@PROFILE@
int main(void)
{
    struct frame_times f;
    struct frame_cause plain = {16000, 0, 100, 0, 0}, slow = {29000, 2000, 5000, 900, 7};

    frames_begin(&f);
    assert(f.budget_us == 16683);
    /* 1000 frames of 16 ms, one of 30 ms at frame 500, three of 17 ms from 800 */
    for (uint32_t i = 1; i <= 1000; i++)
        frames_add(&f, i == 500 ? 30000 : i >= 800 && i < 803 ? 17000 : 16000, i,
                i == 500 ? &slow : &plain);
    frames_end(&f);
    assert(f.max_us == 30000 && f.max_frame == 500);
    assert(f.over == 4 && f.run == 3);
    assert(f.worst_us[0] == 30000 && f.worst_frame[0] == 500);
    assert(f.worst_us[1] == 17000 && f.worst_frame[1] == 800);
    /* Each worst frame keeps its own cause values. */
    assert(!memcmp(&f.worst_cause[0], &slow, sizeof(slow)));
    assert(!memcmp(&f.worst_cause[1], &plain, sizeof(plain)));
    /* 99 % of the frames are within 16-16.25 ms; 99.9 %: up to 17.25 ms */
    assert(f.p99_us == 16250 && f.p999_us == 17250);
    /* The worst 30 frames include the 30 ms frame */
    assert(f.worst_run_us == (29 * 16000 + 30000) / 30);
    assert(f.worst_run_frame >= 471 && f.worst_run_frame <= 500);
    /* Frames longer than the last bin count there; the share is the maximum. */
    frames_begin(&f);
    for (uint32_t i = 1; i <= 10; i++)
        frames_add(&f, 200000, i, &plain);
    frames_end(&f);
    assert(f.p99_us == 200000 && f.over == 10 && f.run == 10 && f.worst_run_us == 0);
    puts("PASS");
    return 0;
}
"""


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class ProfileFramesTest(unittest.TestCase):
    def test_frame_times(self):
        # The profile's own code, cut out by name
        source = (REPO / "components/pcsx_platform/pcsx_profile.c").read_text()
        start = source.index("#define FRAME_BIN_US")
        struct = source[start:source.index("/* Frame ranges from CONFIG_PCSX_PROFILE_FRAMES")]
        state = source[source.index("/* The active range's frame times so far */"):]
        state = state[:state.index("static int64_t frame_end_us;")]
        code = source[source.index("static void frames_begin(struct frame_times *f)"):]
        code = code[:code.index("/* Earlier output is sent first;")]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "frames_test.c").write_text(HARNESS.replace("@PROFILE@", struct + state + code))
            binary = root / "frames_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                "-D__ATOMIC_RELAXED=0", str(root / "frames_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
