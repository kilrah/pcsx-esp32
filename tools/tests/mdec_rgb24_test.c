/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Checks mdec_rgb24() with a C model of mdec_rgb24_esp_pie against the
   core's yuv2rgb24(), extracted from mdec.c and built with -fwrapv. */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mdec_rgb24.h"
#include "pie_cfg.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

static struct { u32 reg0; } mdec;
static struct { int Mdec; } Config;
#define SWAP16(x) (x)

/* yuv2rgb24() with its hook, mdec_rgb24_core() and their helpers, from
   mdec.c, built with -fwrapv and PCSX_MDEC_RGB24. The oracle below does
   not depend on how signed overflow behaves. */
#include "mdec_core.inc"

/* The core arithmetic as the P4 code does it: 32-bit wrapping adds and
   arithmetic shifts. */
static u8 channel32(int32_t y, int32_t c)
{
    int32_t v = (int32_t)(((uint32_t)y << 10) + (uint32_t)c + (1u << 19));

    v = (v >> 20) + 128;
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void oracle(const int *blk, u8 *image)
{
    for (int py = 0; py < 16; py++)
        for (int px = 0; px < 16; px++)
        {
            int32_t y = blk[128 + ((py >> 3) * 2 + (px >> 3)) * 64 + (py & 7) * 8 + (px & 7)];
            int32_t cr = blk[(py >> 1) * 8 + (px >> 1)];
            int32_t cb = blk[64 + (py >> 1) * 8 + (px >> 1)];
            u8 *p = image + (py * 16 + px) * 3;

            p[0] = channel32(y, (int32_t)(1434u * (uint32_t)cr));
            p[1] = channel32(y, (int32_t)(0u - 351u * (uint32_t)cb - 728u * (uint32_t)cr));
            p[2] = channel32(y, (int32_t)(1807u * (uint32_t)cb));
        }
}

/* Makes the kernel write a wrong first byte, as a broken core would */
static int broken;

/* CFG as the kernel leaves it. CFG_BROKEN 1: the kernel keeps the caller's
   rounding mode and rounds up in modes 1-6; 2: it does not write CFG back
   after a conversion; 3: nor after a declined Y value. */
#ifndef CFG_BROKEN
#define CFG_BROKEN 0
#endif
static uint32_t cfg = 0x103;

uint32_t pie_cfg_read(void)
{
    return cfg;
}

void pie_cfg_write(uint32_t v)
{
    cfg = v & PIE_CFG_WRITABLE;
}

/* The kernel's steps: Y << 10 plus the chroma term, >> 20, saturated, then
   four RGBX words packed to three. No step may overflow when it returns 1. */
int mdec_rgb24_esp_pie(unsigned char *image, const int32_t *y, const int32_t *k)
{
    unsigned char *first = image;
    uint32_t entry = cfg;

    if (CFG_BROKEN != 1)
        cfg &= ~PIE_CFG_VXRM;
    int32_t up = (cfg & PIE_CFG_VXRM) && (cfg & PIE_CFG_VXRM) != 0x70 ? (1 << 20) - 1 : 0;
    int32_t max = y[0], min = y[0];

    for (int i = 0; i < 256; i++)
    {
        max = y[i] > max ? y[i] : max;
        min = y[i] < min ? y[i] : min;
    }
    if (max > 1 << 19 || min < -(1 << 19))
    {
        if (CFG_BROKEN != 3)
            cfg = entry;
        return 0;
    }
    for (int py = 0; py < 16; py++)
    {
        uint32_t rgbx[16];

        for (int px = 0; px < 16; px++)
        {
            int32_t yv = y[((py >> 3) * 2 + (px >> 3)) * 64 + (py & 7) * 8 + (px & 7)];
            int c = (py >> 1) * 8 + (px >> 1);

            rgbx[px] = 0;
            for (int ch = 0; ch < 3; ch++)
            {
                int64_t wide = (int64_t)yv * 1024 + k[ch * 64 + c];
                int32_t v = (int32_t)(((uint32_t)yv << 10) + (uint32_t)k[ch * 64 + c]);

                assert(wide == v);
                v = (int32_t)(((int64_t)v + up) >> 20);
                rgbx[px] |= (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v) << ch * 8;
            }
        }
        for (int g = 0; g < 16; g += 4)
        {
            uint32_t w[3] = {
                rgbx[g] | rgbx[g + 1] << 24,
                rgbx[g + 1] >> 8 | rgbx[g + 2] << 16,
                rgbx[g + 2] >> 16 | rgbx[g + 3] << 8,
            };

            memcpy(image, w, 12);
            image += 12;
        }
    }
    *first ^= broken;
    if (CFG_BROKEN != 2)
        cfg = entry;
    return 1;
}

static uint32_t seed = 1;

static int32_t rnd(int32_t lo, int32_t hi)
{
    seed = seed * 1103515245 + 12345;
    uint64_t r = ((uint64_t)seed << 16) ^ (seed >> 7) ^ ((uint64_t)rand() << 32);

    return lo + (int32_t)(r % ((uint64_t)hi - lo + 1));
}

static int blk[6 * 64] __attribute__((aligned(16)));
static u8 out[768 + 32] __attribute__((aligned(16)));

/* Runs mdec_rgb24() at image offset off and checks it against the core,
   or that it declined; bytes around the image stay. Returns the result. */
static int check(int off)
{
    u8 want[768], core[768];
    u8 *image = out + 16 + off;
    int done, copy[6 * 64];

    memset(out, 0xa5, sizeof(out));
    oracle(blk, want);
    mdec_rgb24_core(blk, core);
    assert(!memcmp(want, core, 768));
    memcpy(copy, blk, sizeof(copy));
    done = mdec_rgb24(blk, image);
    assert(!memcmp(copy, blk, sizeof(copy)));
    if (done)
        assert(!memcmp(image, want, 768));
    for (u8 *p = out; p < out + sizeof(out); p++)
        if (!done || p < image || p >= image + 768)
            assert(*p == 0xa5);
    return done;
}

static void fill(int32_t lo, int32_t hi)
{
    for (int i = 0; i < 6 * 64; i++)
        blk[i] = rnd(lo, hi);
}

int main(void)
{
    const int32_t limit = 1 << 19;
    unsigned done = 0;

    /* Nothing is converted before the check passes. */
    fill(-1000, 1000);
    assert(!check(0));
#if CFG_BROKEN
    /* The check calls the kernel in each rounding mode and restores CFG. */
    assert(!mdec_rgb24_check() && cfg == 0x103);
    assert(!check(0));
    puts("mdec_rgb24_test passed");
    return 0;
#endif
    assert(mdec_rgb24_check() && cfg == 0x103);

    /* Typical, full range and boundary values */
    for (int n = 0; n < 2000; n++)
    {
        fill(-300 * 1024, 300 * 1024);
        done += check(0);
    }
    assert(done == 2000);
    for (int n = 0; n < 2000; n++)
    {
        fill(-limit, limit);
        assert(check(0));
    }
    for (int n = 0; n < 200; n++)
    {
        for (int i = 0; i < 6 * 64; i++)
            blk[i] = rnd(0, 1) ? limit : -limit;
        assert(check(0));
    }

    /* Out of range: declined, for Y and for chroma */
    for (int i = 0; i < 6 * 64; i++)
    {
        fill(-1000, 1000);
        blk[i] = rnd(0, 1) ? limit + 1 : -limit - 1;
        assert(!check(0));
    }
    /* The last value alone, the range ends and the int32 ends */
    {
        static const int32_t values[] = {1 << 19, -(1 << 19), (1 << 19) + 1,
            -(1 << 19) - 1, INT32_MAX, INT32_MIN};

        for (unsigned v = 0; v < 6; v++)
            for (int i = 63; i < 6 * 64; i += 64)
            {
                fill(-1000, 1000);
                blk[i] = values[v];
                assert(check(0) == (v < 2));
            }
    }
    /* DC-only block of quant 255 and value 65 (Y = 2121600): the 32-bit core
       result is 0; declined */
    fill(0, 0);
    for (int i = 128; i < 192; i++)
        blk[i] = ((255 * 65536 * 65 + 256) >> 9);
    assert(blk[128] == 2121600 && !check(0));
    /* Large values where the core wraps */
    for (int n = 0; n < 200; n++)
    {
        fill(INT32_MIN / 2, INT32_MAX / 2);
        assert(!check(0));
    }

    /* Image alignment */
    fill(-1000, 1000);
    assert(check(4) && check(8) && check(12));
    assert(!check(1) && !check(2) && !check(3));
    /* blk alignment */
    {
        static int other[6 * 64 + 4] __attribute__((aligned(16)));

        assert(!mdec_rgb24(other + 1, out));
        assert(!mdec_rgb24(other + 2, out));
    }
    /* The hook in yuv2rgb24(): converted, or the C code for the DC block,
       counted; black and white mode stays in C without counting. */
    {
        u8 hooked[768], core[768];
        uint32_t fast0, fallback0, fast1, fallback1;

        mdec_rgb24_counts(&fast0, &fallback0);
        fill(-1000, 1000);
        yuv2rgb24(blk, hooked);
        mdec_rgb24_core(blk, core);
        assert(!memcmp(hooked, core, 768));
        fill(0, 0);
        for (int i = 128; i < 192; i++)
            blk[i] = 2121600;
        yuv2rgb24(blk, hooked);
        mdec_rgb24_core(blk, core);
        assert(!memcmp(hooked, core, 768) && hooked[0] == 0);
        mdec_rgb24_counts(&fast1, &fallback1);
        assert(fast1 == fast0 + 1 && fallback1 == fallback0 + 1);
        Config.Mdec = 1;
        fill(-1000, 1000);
        yuv2rgb24(blk, hooked);
        yuv2rgb24_c(blk, core);
        Config.Mdec = 0;
        assert(!memcmp(hooked, core, 768));
        mdec_rgb24_counts(&fast0, &fallback0);
        assert(fast0 == fast1 && fallback0 == fallback1);
    }
    /* A failed check turns the code off; a later passed one, as on the
       other task, does not turn it on again. */
    broken = 1;
    assert(!mdec_rgb24_check());
    fill(-1000, 1000);
    assert(!check(0));
    broken = 0;
    assert(!mdec_rgb24_check());
    assert(!check(0));
    puts("mdec_rgb24_test passed");
    return 0;
}
