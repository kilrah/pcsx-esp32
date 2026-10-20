/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The WSOLA search's PIE dot product, checked against audio_dot on the core
   that will run it. */

#include "sdkconfig.h"

#if CONFIG_PCSX_P4_AUDIO

#include "p4_nano_audio_dot.h"
#include "p4_nano_audio_play.h"

#include <string.h>

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define TAPS AUDIO_WSOLA_OVERLAP
/* CFG bits 7:4: vxrm, the rounding mode; vxsat_en, vxrm, mis_ld and mis_st
   are writable */
#define CFG_VXRM 0xf0
#define CFG_MIS_LD 0x02
#define CFG_WRITABLE 0x1f3

static const char *TAG = "p4_nano_audio";

/* PIE instructions take x8-x15 only: constraint "cr" */
static inline uint32_t cfg_read(void)
{
    uint32_t v;

    __asm__ volatile("esp.movx.r.cfg %0" : "=cr"(v) : : "memory");
    return v;
}

static inline void cfg_write(uint32_t v)
{
    __asm__ volatile("esp.movx.w.cfg %0" : : "cr"(v) : "memory");
}

struct check_buffers
{
    int16_t a[TAPS] __attribute__((aligned(16)));
    /* b starts at any of the first 8 samples; then the kernel's padding */
    int16_t b[8 + TAPS + AUDIO_WSOLA_PAD] __attribute__((aligned(16)));
    int16_t copy[2][8 + TAPS + AUDIO_WSOLA_PAD];
};

static uint32_t seed;

static int16_t next12(void)
{
    seed = seed * 1103515245u + 12345u;
    return (int16_t)((int)((seed >> 8) % 4096) - 2048);
}

/* Pattern p: random 12-bit samples, then the largest positive and negative
   sums, then alternating signs. */
static void fill(struct check_buffers *c, unsigned p)
{
    for (unsigned i = 0; i < TAPS; i++)
        c->a[i] = p < 4 ? next12() : p == 4 ? -2048 : p == 5 ? 2047 : (i & 1 ? 2047 : -2048);
    for (unsigned i = 0; i < 8 + TAPS + AUDIO_WSOLA_PAD; i++)
        c->b[i] = p < 4 ? next12() : p == 4 ? -2048 : p == 5 ? -2048 : (i & 1 ? -2048 : 2047);
}

static bool check_once(struct check_buffers *c)
{
    static const unsigned lengths[] = {TAPS / AUDIO_WSOLA_COARSE, TAPS, 16};
    uint32_t cycles[2] = {0, 0};
    unsigned n = 0;

    seed = 1;
    for (unsigned p = 0; p < 7; p++)
    {
        fill(c, p);
        memcpy(c->copy[0], c->a, sizeof(c->a));
        memcpy(c->copy[1], c->b, sizeof(c->b));
        for (unsigned l = 0; l < 3; l++)
            for (unsigned off = 0; off < 8; off++, n++)
            {
                unsigned taps = lengths[l];
                /* Each rounding mode in turn, and both mis_ld values for each
                   length over the patterns: the kernel selects its own. */
                uint32_t set = (n % 8) << 4 | (n / 8 % 2 ? CFG_MIS_LD : 0);
                int32_t expect = audio_dot(c->a, c->b + off, taps);
                uint32_t cfg = cfg_read();

                set |= cfg & ~(CFG_VXRM | CFG_MIS_LD);
                cfg_write(set);
                uint32_t t = esp_cpu_get_cycle_count();
                int32_t got = audio_dot_esp_pie(c->a, c->b + off, taps);
                t = esp_cpu_get_cycle_count() - t;
                uint32_t now = cfg_read();
                cfg_write(cfg);
                if (l < 2 && off == 1)
                    cycles[l] = t;
                if ((now ^ set) & CFG_WRITABLE)
                {
                    ESP_LOGE(TAG, "WSOLA PIE check failed: test %u: CFG changed", n);
                    return false;
                }
                if (got != expect)
                {
                    ESP_LOGE(TAG, "WSOLA PIE check failed: test %u, %u taps at offset %u: "
                            "%ld, expected %ld", n, taps, off, (long)got, (long)expect);
                    return false;
                }
            }
        if (memcmp(c->copy[0], c->a, sizeof(c->a)) || memcmp(c->copy[1], c->b, sizeof(c->b)))
        {
            ESP_LOGE(TAG, "WSOLA PIE check failed: pattern %u: the samples changed", p);
            return false;
        }
    }
    ESP_LOGI(TAG, "WSOLA PIE check passed: %u tests, 8 rounding modes, CFG restored; "
            "%u taps %lu cycles, %u taps %lu cycles", n, lengths[0], (unsigned long)cycles[0],
            lengths[1], (unsigned long)cycles[1]);
    return true;
}

bool p4_nano_audio_dot_check(void)
{
    /* In PSRAM for the check only */
    struct check_buffers *c = heap_caps_aligned_alloc(16, sizeof(*c), MALLOC_CAP_SPIRAM);

    if (!c)
    {
        ESP_LOGE(TAG, "WSOLA PIE check skipped: no memory");
        return false;
    }
    bool passed = check_once(c);
    heap_caps_free(c);
    return passed;
}

#endif
