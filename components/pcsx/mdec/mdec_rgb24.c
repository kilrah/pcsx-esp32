/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* MDEC RGB24 output with ESP PIE. Within [-2^19, 2^19] no step of
   Y * 1024 + C + 2^19 overflows 32 bits, so the result equals the core's
   32-bit code whatever the vector adds do on overflow. */

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_PCSX_RV32REC) && CONFIG_PCSX_RV32REC
#include "../rv32rec/rv32rec_gte.h"
#define GTE_PIE_USED()	rv32rec_gte_pie_used()
#else
#define GTE_PIE_USED()	((void)0)
#endif
#include <stdint.h>
#include <string.h>

#include "mdec_rgb24.h"
#include "pie_cfg.h"
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

#ifdef ESP_PLATFORM
#include "esp_cpu.h"
#include "esp_log.h"
#define NOW() esp_cpu_get_cycle_count()
#define LOGI(...) ESP_LOGI("mdec_rgb24", __VA_ARGS__)
#define LOGE(...) ESP_LOGE("mdec_rgb24", __VA_ARGS__)
#else
#include <stdio.h>
#define NOW() 0u
#define LOGI(...) (printf(__VA_ARGS__), putchar('\n'))
#define LOGE LOGI
#endif

#define LIMIT (1 << 19)
/* Rounding and the +128 of clamp8(), in the >> 20 domain */
#define BIAS ((1 << 19) + (128 << 20))

/* Writes the 16x16 pixels from Y1-Y4 and k (R, G, B terms per chroma
   sample, 64 each). Returns 0, writing nothing, if a Y value is outside
   the limit. */
int mdec_rgb24_esp_pie(unsigned char *image, const int32_t *y, const int32_t *k);

/* failed stays set: a later passed check does not turn the code on. */
static int checked, failed;
static uint32_t fast, fallback;

#if CONFIG_PCSX_MDEC_RUN_SPLIT
/* Two tasks convert at the same time. */
#define COUNT(n) __atomic_fetch_add(&(n), 1, __ATOMIC_RELAXED)
#else
#define COUNT(n) ((n)++)
#endif

/* The R, G and B terms of the chroma samples; 0 if one is out of range */
static int terms(const int *blk, int32_t *k)
{
    for (int i = 0; i < 64; i++)
    {
        int32_t cr = blk[i], cb = blk[64 + i];

        if (cr < -LIMIT || cr > LIMIT || cb < -LIMIT || cb > LIMIT)
            return 0;
        k[i] = 1434 * cr + BIAS;
        k[64 + i] = -351 * cb - 728 * cr + BIAS;
        k[128 + i] = 1807 * cb + BIAS;
    }
    return 1;
}

static int convert(const int *blk, unsigned char *image)
{
    int32_t k[3 * 64] __attribute__((aligned(16)));

    if (((uintptr_t)blk & 15) || ((uintptr_t)image & 3) || !terms(blk, k))
        return 0;
    int r = mdec_rgb24_esp_pie(image, (const int32_t *)blk + 128, k);

    GTE_PIE_USED();
    return r;
}

int mdec_rgb24(const int *blk, unsigned char *image)
{
    if (!checked)
        return 0;
    if (convert(blk, image))
    {
        COUNT(fast);
        return 1;
    }
    COUNT(fallback);
    return 0;
}

void mdec_rgb24_counts(uint32_t *f, uint32_t *b)
{
    *f = fast;
    *b = fallback;
}

/* The core's putquadrgb24() channel with 32-bit wrapping adds and an
   arithmetic shift, as the P4 build runs it */
static uint8_t channel(int32_t y, uint32_t c)
{
    int32_t v = (int32_t)(((uint32_t)y << 10) + c + (1u << 19));

    v = (v >> 20) + 128;
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void model(const int *blk, uint8_t *image)
{
    for (int py = 0; py < 16; py++)
        for (int px = 0; px < 16; px++)
        {
            int32_t y = blk[128 + ((py >> 3) * 2 + (px >> 3)) * 64 + (py & 7) * 8 + (px & 7)];
            uint32_t cr = blk[(py >> 1) * 8 + (px >> 1)];
            uint32_t cb = blk[64 + (py >> 1) * 8 + (px >> 1)];

            *image++ = channel(y, 1434u * cr);
            *image++ = channel(y, 0u - 351u * cb - 728u * cr);
            *image++ = channel(y, 1807u * cb);
        }
}

/* Y values at the edges with zero chroma: the clamp to 0 (0, 0, 1), the
   clamp to 255 (254, 255, 255) and the rounding step (127, 128, 128, 129,
   129). */
static const int32_t edges[] = {-131585, -131584, -130560, 129535, 130047, 130048,
    -513, -512, 511, 512, 513};
#define EDGES (sizeof(edges) / sizeof(edges[0]))

static uint32_t seed;

static uint32_t next(void)
{
    seed = seed * 1664525 + 1013904223;
    return seed;
}

static int32_t random_in(int32_t range)
{
    return (int32_t)((uint64_t)(next() >> 1) * (2 * (uint64_t)range + 1) >> 31) - range;
}

/* Test block n of the check; see mdec_rgb24_check(). */
static void make(int *blk, unsigned n)
{
    for (int i = 0; i < 6 * 64; i++)
    {
        switch (n % 8)
        {
        case 0:     /* each Y unique by position, chroma ramps */
            blk[i] = i < 128 ? (i - 64) * 4001 : (i - 256) * 1013;
            break;
        case 1:     /* clamp edges, zero chroma */
            blk[i] = i < 128 ? 0 : edges[(i + n / 8) % EDGES];
            break;
        case 2:     /* range ends */
            blk[i] = next() >> 31 ? LIMIT : -LIMIT;
            break;
        case 3:     /* full range */
            blk[i] = random_in(LIMIT);
            break;
        default:    /* typical video values */
            blk[i] = random_in(300 << 10);
            break;
        }
    }
}

static int check_once(void)
{
    static int blk[6 * 64] __attribute__((aligned(16)));
    static int copy[6 * 64];
    static uint8_t core[768], expect[768];
    static uint8_t got[768 + 64] __attribute__((aligned(16)));
    static const int32_t outside[] = {LIMIT + 1, -LIMIT - 1, INT32_MAX, INT32_MIN};
    const unsigned blocks = 320;
    uint32_t core_cycles = 0, fast_cycles = 0, t;

    seed = 1;
    for (unsigned n = 0; n < blocks; n++)
    {
        unsigned off = 16 + (n & 3) * 4;

        make(blk, n);
        memcpy(copy, blk, sizeof(copy));
        t = NOW();
        mdec_rgb24_core(blk, core);
        core_cycles += NOW() - t;
        model(blk, expect);
        memset(got, 0xa5, sizeof(got));
        /* Each rounding mode in turn: the kernel selects its own. */
        uint32_t cfg = pie_cfg_check_begin(n % 8);
        t = NOW();
        int done = convert(blk, got + off);
        fast_cycles += NOW() - t;
        if (!pie_cfg_check_end(cfg, n % 8))
        {
            LOGE("PIE check failed: block %u: CFG changed", n);
            return 0;
        }
        if (memcmp(copy, blk, sizeof(copy)))
        {
            LOGE("PIE check failed: block %u: the input changed", n);
            return 0;
        }
        if (memcmp(core, expect, sizeof(core)))
        {
            LOGE("PIE check failed: block %u: the C model differs from the core", n);
            return 0;
        }
        for (unsigned i = 0; i < sizeof(got); i++)
        {
            int inside = i >= off && i < off + 768;

            if (!done || (inside ? got[i] != core[i - off] : got[i] != 0xa5))
            {
                const uint8_t *g = got + off;

                LOGE("PIE check failed: block %u byte %d: %d, expected %d; done %d, "
                        "pixels 0-1 %u %u %u %u %u %u, expected %u %u %u %u %u %u", n,
                        (int)i - (int)off, got[i], inside ? core[i - off] : 0xa5, done,
                        g[0], g[1], g[2], g[3], g[4], g[5],
                        core[0], core[1], core[2], core[3], core[4], core[5]);
                return 0;
            }
        }
    }
    /* Out of range at the first, a middle and the last value of Cr, Cb and
       Y: declined with nothing written; a rounding mode other than FLOOR. */
    for (unsigned v = 0; v < sizeof(outside) / sizeof(outside[0]); v++)
        for (int k = 0; k < 6 * 3; k++)
        {
            int i = k / 3 * 64 + (k % 3 == 0 ? 0 : k % 3 == 1 ? 31 : 63);
            unsigned m = 1 + (v * 18 + k) % 7;

            make(blk, 4);
            blk[i] = outside[v];
            memcpy(copy, blk, sizeof(copy));
            memset(got, 0xa5, sizeof(got));
            uint32_t cfg = pie_cfg_check_begin(m);
            int done = convert(blk, got + 16);
            if (!pie_cfg_check_end(cfg, m))
            {
                LOGE("PIE check failed: value %ld at %d: CFG changed", (long)outside[v], i);
                return 0;
            }
            if (done || got[16] != 0xa5 || memcmp(got, got + 1, sizeof(got) - 1)
                    || memcmp(copy, blk, sizeof(copy)))
            {
                LOGE("PIE check failed: value %ld at %d was converted",
                        (long)outside[v], i);
                return 0;
            }
        }
    /* convert() without the checked gate and counters of mdec_rgb24() */
    LOGI("PIE check passed: %u blocks; cycles per block core C %u, PIE convert %u; "
            "8 rounding modes, CFG restored", blocks,
            (unsigned)(core_cycles / blocks), (unsigned)(fast_cycles / blocks));
    return 1;
}

int mdec_rgb24_check(void)
{
    checked = 0;
    if (!check_once())
        failed = 1;
    else if (failed)
        LOGE("PIE stays off: an earlier check failed");
    checked = !failed;
    return checked;
}
