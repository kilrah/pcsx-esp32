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

@MACROS@

/* The formula before the one-multiply form */
static int reference(const short *cur, int spos)
{
    return (cur[-2] * (0x10000 - spos) + cur[-1] * spos) >> 16;
}

static int simple(const short *cur, int spos)
{
    interp_simple_start;
    return interp_simple_get(cur, 0, spos);
}

/* After the source position moves, as make_do_samples() does */
static int simple_moved(const short *from, const short *cur, int spos)
{
    interp_simple_start;
    (void)sa;
    cur = from;
    interp_simple_update;
    return interp_simple_get(cur, 0, spos);
}

static uint64_t seed = 0x9e3779b97f4a7c15ull;

static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)(seed >> 16);
}

int main(void)
{
    static const short edges[] = {
        -32768, -32767, -16385, -16384, -2, -1, 0, 1, 2, 16383, 16384, 32766, 32767,
    };
    enum { EDGES = sizeof(edges) / sizeof(edges[0]) };
    unsigned long checked = 0;
    short buf[4];

    /* Every edge pair at every fraction */
    for (int i = 0; i < EDGES; i++)
        for (int j = 0; j < EDGES; j++)
        {
            buf[0] = edges[i];
            buf[1] = edges[j];
            for (int spos = 0; spos < 0x10000; spos++, checked++)
                assert(simple(buf + 2, spos) == reference(buf + 2, spos));
        }
    /* Random pairs and fractions, also after a move */
    for (int k = 0; k < 20000000; k++, checked++)
    {
        int spos = rnd() & 0xffff;

        buf[0] = (short)rnd();
        buf[1] = (short)rnd();
        buf[2] = (short)rnd();
        buf[3] = (short)rnd();
        assert(simple(buf + 2, spos) == reference(buf + 2, spos));
        assert(simple_moved(buf + 4, buf + 2, spos) == reference(buf + 4, spos));
    }
    printf("PASS %lu\n", checked);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class SpuInterpTest(unittest.TestCase):
    def test_simple_interpolation(self):
        # The macros as spu.c defines them, against the two-multiply formula
        source = (REPO / "components/pcsx/core/plugins/dfsound/spu.c").read_text()
        start = source.index("#define interp_simple_start")
        end = source.index("make_do_samples(do_samples_nointerp")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "interp_test.c").write_text(HARNESS.replace("@MACROS@", source[start:end]))
            binary = root / "interp_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
                str(root / "interp_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
