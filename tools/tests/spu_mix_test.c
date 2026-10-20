/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Check gating, buffer lifetime and failure handling with a model of the
   vector lane operations. Native PIE instructions are checked on the board. */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_mix.c"

static int broken, fail_alloc, allocs;
static char last_log[256];

/* CFG as the kernel leaves it. cfg_broken 1: the kernel keeps the caller's
   rounding mode and rounds up in modes 1-6; 2: it does not write CFG back. */
static uint32_t cfg = 0x103;
static int cfg_broken;

uint32_t pie_cfg_read(void)
{
    return cfg;
}

void pie_cfg_write(uint32_t v)
{
    cfg = v & PIE_CFG_WRITABLE;
}

void test_log(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, args);
    va_end(args);
}

void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    (void)caps;
    if (fail_alloc)
        return NULL;
    allocs++;
    return aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
}

void heap_caps_free(void *p)
{
    if (p)
        allocs--;
    free(p);
}

static int sat(long long v, long long lo, long long hi)
{
    return (int)(v < lo ? lo : v > hi ? hi : v);
}

/* The low halves of src, (s * v) >> 14 saturated to 16 bits, saturating
   32-bit adds; broken: the right sum of lane 7 takes the left volume. */
void spu_mix_esp_pie(int *sum, const int *src, int count, int lv, int rv)
{
    uint32_t entry = cfg;

    assert(!(((uintptr_t)sum | (uintptr_t)src) & 15) && count > 0 && !(count & 7));
    if (cfg_broken != 1)
        cfg &= ~PIE_CFG_VXRM;
    int up = (cfg & PIE_CFG_VXRM) && (cfg & PIE_CFG_VXRM) != 0x70 ? (1 << 14) - 1 : 0;
    for (int i = 0; i < count; i++)
    {
        int s = (int16_t)src[i];
        int v = broken && i % 8 == 7 ? lv : rv;

        sum[2 * i] = sat((long long)sum[2 * i] + sat((s * lv + up) >> 14, -32768, 32767),
                INT32_MIN, INT32_MAX);
        sum[2 * i + 1] = sat((long long)sum[2 * i + 1] + sat((s * v + up) >> 14, -32768,
                32767), INT32_MIN, INT32_MAX);
    }
    if (cfg_broken != 2)
        cfg = entry;
}

static int src[64] __attribute__((aligned(16)));
static int sum[2 * 64 + 8] __attribute__((aligned(16)));
static int expect[2 * 64 + 8];

static void declined(int *s, const int *from, int count, int lv, int rv)
{
    memcpy(expect, sum, sizeof(sum));
    assert(!spu_mix(s, from, count, lv, rv));
    assert(!memcmp(expect, sum, sizeof(sum)));
}

int main(void)
{
    for (int i = 0; i < 64; i++)
        src[i] = (i * 7919) % 65536 - 32768;

    /* Off before a check, and after a skipped one */
    declined(sum, src, 64, 0x1000, 0x2000);
    fail_alloc = 1;
    assert(!spu_mix_check() && strstr(last_log, "skipped"));
    fail_alloc = 0;
    declined(sum, src, 64, 0x1000, 0x2000);

    assert(spu_mix_check() && strstr(last_log, "PIE check passed"));
    assert(allocs == 0 && cfg == 0x103);
    unsigned buffers, samples;
    assert(sscanf(last_log, "PIE check passed: %u buffers, %u samples", &buffers, &samples) == 2);
    printf("%s\n", last_log);
#if CONFIG_PCSX_SPU_MIX_LONG_CHECK
    assert(buffers == 2325 && samples > 900000 && samples < 1200000);
#else
    assert(buffers == 31 && samples > 4000 && samples < 6000);
#endif

    /* Mixes as mix_c() when it accepts */
    memcpy(expect, sum, sizeof(sum));
    mix_c(expect, src, 64, 0x3fff, 7);
    assert(spu_mix(sum, src, 64, 0x3fff, 7) && !memcmp(expect, sum, sizeof(sum)));
    declined(sum + 1, src, 64, 0x1000, 0x1000);
    declined(sum, src + 1, 64, 0x1000, 0x1000);
    declined(sum, src, 0, 0x1000, 0x1000);
    declined(sum, src, -8, 0x1000, 0x1000);
    declined(sum, src, 12, 0x1000, 0x1000);
    declined(sum, src, 64, 0x4000, 0x1000);
    declined(sum, src, 64, 0x1000, 0x4000);
    declined(sum, src, 64, -1, 0x1000);

    /* The check calls the kernel in each rounding mode and restores CFG. */
    for (cfg_broken = 1; cfg_broken <= 2; cfg_broken++)
    {
        assert(!spu_mix_check());
        assert(strstr(last_log, cfg_broken == 1 ? "expected" : "CFG changed"));
        declined(sum, src, 64, 0x1000, 0x2000);
        assert(cfg == 0x103 && allocs == 0);
        failed = 0;
    }
    cfg_broken = 0;
    assert(spu_mix_check());

    /* A failed check turns it off for good */
    broken = 1;
    assert(!spu_mix_check() && strstr(last_log, "PIE check failed"));
    declined(sum, src, 64, 0x1000, 0x2000);
    broken = 0;
    assert(!spu_mix_check() && strstr(last_log, "stays off"));
    declined(sum, src, 64, 0x1000, 0x2000);
    assert(allocs == 0);
    printf("PASS\n");
    return 0;
}
