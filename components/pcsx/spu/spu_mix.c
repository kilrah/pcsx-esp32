/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* SPU channel mixing with the P4 vector unit; see spu_mix.h. */

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if defined(CONFIG_PCSX_RV32REC) && CONFIG_PCSX_RV32REC
#include "../rv32rec/rv32rec_gte.h"
#define GTE_PIE_USED()	rv32rec_gte_pie_used()
#else
#define GTE_PIE_USED()	((void)0)
#endif
#include "spu_mix.h"

#include <stdint.h>
#include <string.h>

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "pie_cfg.h"
#include "sdkconfig.h"

#define TAG "spu"
#define MAX_COUNT 912
#define GUARD 8

void spu_mix_esp_pie(int *sum, const int *src, int count, int lv, int rv);

static int checked, failed;

int spu_mix(int *sum, const int *src, int count, int lv, int rv)
{
    if (!checked || (((uintptr_t)sum | (uintptr_t)src) & 15) || count <= 0 || (count & 7)
            || (unsigned)lv > 0x3fff || (unsigned)rv > 0x3fff)
        return 0;
    spu_mix_esp_pie(sum, src, count, lv, rv);
    GTE_PIE_USED();
    return 1;
}

/* mix_chan() of spu.c */
static void mix_c(int *sum, const int *src, int count, int lv, int rv)
{
    for (int i = 0; i < count; i++)
    {
        sum[2 * i] += (src[i] * lv) >> 14;
        sum[2 * i + 1] += (src[i] * rv) >> 14;
    }
}

static uint32_t seed;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 1;
}

static const int sample_ends[] = {-32768, 32767, 0, -1, 1, -32767, 16384, -16385};
static const int volume_ends[] = {0, 1, 0x3fff, 0x2000, 0x1fff};

/* Buffers of every sample end in every lane, one per pair of volume ends */
#define END_TESTS 25
#if CONFIG_PCSX_SPU_MIX_LONG_CHECK
/* Then every length, then random ones: about 10^6 samples */
#define TESTS (END_TESTS + 2300)
#define LENGTH(n) ((n) < MAX_COUNT / 8 ? 8 * ((n) + 1) : 0)
#else
/* Then the shortest, the longest and four random buffers */
#define TESTS (END_TESTS + 6)
#define LENGTH(n) ((n) == 0 ? 8 : (n) == 1 ? MAX_COUNT : 0)
#endif

static void make_test(unsigned n, int *src, int *count, int *lv, int *rv)
{
    if (n < END_TESTS)
    {
        *count = 64;
        *lv = volume_ends[n / 5];
        *rv = volume_ends[n % 5];
        for (int i = 0; i < *count; i++)
            src[i] = sample_ends[(i / 8 + i) % 8];
        return;
    }
    n -= END_TESTS;
    *count = LENGTH(n);
    if (!*count)
        *count = 8 * (1 + (int)(next() % (MAX_COUNT / 8)));
    *lv = n % 3 == 0 ? volume_ends[next() % 5] : (int)(next() % 0x4000);
    *rv = n % 3 == 1 ? volume_ends[next() % 5] : (int)(next() % 0x4000);
    for (int i = 0; i < *count; i++)
        src[i] = (n + i) % 4 == 0 ? sample_ends[next() % 8] : (int)(int16_t)next();
}

struct check_buffers
{
    int src[MAX_COUNT] __attribute__((aligned(16)));
    int copy[MAX_COUNT];
    int expect[2 * MAX_COUNT + GUARD];
    int got[2 * MAX_COUNT + GUARD] __attribute__((aligned(16)));
};

static int check_once(struct check_buffers *b)
{
    int *src = b->src, *copy = b->copy, *expect = b->expect, *got = b->got;
    uint64_t c_cycles = 0, fast_cycles = 0, samples = 0;
    int64_t start = esp_timer_get_time();
    uint32_t t;

    seed = 1;
    for (unsigned n = 0; n < TESTS; n++)
    {
        int count, lv, rv;

        make_test(n, src, &count, &lv, &rv);
        for (int i = 0; i < 2 * count + GUARD; i++)
            expect[i] = got[i] = (int)(next() % (1u << 28)) - (1 << 27);
        memcpy(copy, src, count * sizeof(src[0]));
        t = esp_cpu_get_cycle_count();
        mix_c(expect, src, count, lv, rv);
        c_cycles += esp_cpu_get_cycle_count() - t;
        /* Each rounding mode in turn: the kernel selects its own. */
        uint32_t cfg = pie_cfg_check_begin(n % 8);
        t = esp_cpu_get_cycle_count();
        spu_mix_esp_pie(got, src, count, lv, rv);
        fast_cycles += esp_cpu_get_cycle_count() - t;
        if (!pie_cfg_check_end(cfg, n % 8))
        {
            ESP_LOGE(TAG, "PIE check failed: test %u: CFG changed", n);
            return 0;
        }
        samples += count;
        if (memcmp(copy, src, count * sizeof(src[0])))
        {
            ESP_LOGE(TAG, "PIE check failed: test %u: the samples changed", n);
            return 0;
        }
        for (int i = 0; i < 2 * count + GUARD; i++)
            if (got[i] != expect[i])
            {
                ESP_LOGE(TAG, "PIE check failed: test %u count %d lv %d rv %d sum %d: %d, "
                        "expected %d (sample %d)", n, count, lv, rv, i, got[i], expect[i],
                        i < 2 * count ? src[i / 2] : 0);
                return 0;
            }
    }
    /* Declined: misaligned buffers, counts, volumes; nothing written */
    static const int bad[][4] = {{4, 0, 8, 0}, {0, 4, 8, 0}, {0, 0, 4, 0}, {0, 0, 0, 0},
        {0, 0, -8, 0}, {0, 0, 8, 1}};
    checked = 1;
    for (unsigned k = 0; k < sizeof(bad) / sizeof(bad[0]); k++)
    {
        int lv = bad[k][3] ? 0x4000 : 0x1000;

        memcpy(expect, got, sizeof(b->got));
        if (spu_mix((int *)((char *)got + bad[k][0]), (const int *)((char *)src + bad[k][1]),
                bad[k][2], lv, 0x1000) || memcmp(expect, got, sizeof(b->got)))
        {
            checked = 0;
            ESP_LOGE(TAG, "PIE check failed: case %u was mixed", k);
            return 0;
        }
    }
    checked = 0;
    ESP_LOGI(TAG, "PIE check passed: %u buffers, %u samples in %u us; cycles per sample "
            "C %u.%02u, PIE %u.%02u; 8 rounding modes, CFG restored", TESTS, (unsigned)samples,
            (unsigned)(esp_timer_get_time() - start), (unsigned)(c_cycles / samples),
            (unsigned)(c_cycles * 100 / samples % 100), (unsigned)(fast_cycles / samples),
            (unsigned)(fast_cycles * 100 / samples % 100));
    return 1;
}

int spu_mix_check(void)
{
    /* In PSRAM for the check only */
    struct check_buffers *b = heap_caps_aligned_alloc(16, sizeof(*b), MALLOC_CAP_SPIRAM);

    checked = 0;
    if (!b)
    {
        ESP_LOGE(TAG, "PIE check skipped: no memory");
        return 0;
    }
    if (!check_once(b))
        failed = 1;
    else if (failed)
        ESP_LOGE(TAG, "PIE stays off: an earlier check failed");
    heap_caps_free(b);
    GTE_PIE_USED();
    checked = !failed;
    return checked;
}
