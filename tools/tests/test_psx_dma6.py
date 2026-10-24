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

typedef uint32_t u32;
#define SWAP32(x) (x)
#define WORDS 4096

static u32 ram[WORDS + 8];
static struct { struct { u32 *psxM; } ptrs; } psxRegs = { { ram } };

/* The loop before the upward writes */
static void reference(u32 *mem, u32 madr, u32 bcr)
{
    while (bcr-- && mem > (u32 *)psxRegs.ptrs.psxM) {
        *mem-- = SWAP32((madr - 4) & 0xffffff);
        madr -= 4;
    }
    *++mem = SWAP32(0xffffff);
}

static void current(u32 *mem, u32 madr, u32 bcr)
{
@CLEAR@
}

static u32 seed = 12345;

static u32 rnd(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

int main(void)
{
    static u32 a[WORDS + 8], b[WORDS + 8];
    unsigned cases = 0;

    for (int k = 0; k < 200000; k++, cases++)
    {
        /* Any start word, sizes from 0 past the start of RAM */
        u32 word = k < 64 ? (u32)k : rnd() % WORDS;
        u32 bcr = k % 7 == 0 ? 0 : k % 5 == 0 ? word + rnd() % 8 : rnd() % (WORDS + 16);
        u32 madr = word * 4 | (rnd() & 0xff000000u);

        for (int i = 0; i < WORDS + 8; i++)
            ram[i] = rnd();
        memcpy(b, ram, sizeof(ram));
        reference(ram + word, madr, bcr);
        memcpy(a, ram, sizeof(ram));
        memcpy(ram, b, sizeof(ram));
        current(ram + word, madr, bcr);
        assert(!memcmp(a, ram, sizeof(ram)));
    }
    printf("PASS %u\n", cases);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("cc"), "Host C compiler required")
class PsxDma6Test(unittest.TestCase):
    def test_ordering_table_clear(self):
        # The clear as psxdma.c has it, against the downward loop
        source = (REPO / "components/pcsx/core/libpcsxcore/psxdma.c").read_text()
        start = source.index("\t\t// the entries from madr down")
        end = source.index("\t\t// halted", start)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "dma6_test.c").write_text(HARNESS.replace("@CLEAR@", source[start:end]))
            binary = root / "dma6_test"
            build = subprocess.run([
                shutil.which("cc"), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                "-Wno-sign-compare", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-g", str(root / "dma6_test.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
