/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* GPU Approx Flat in the unai command loop (gpulib_if.cpp approx_flat),
   with gpulib's prim.c: random Gouraud polygons (0x30-0x3f: 3 and 4
   points, textured or not, blended or raw) with random state (texture
   page, window, area, offset, mask bits, dither; progressive or a Bob field
   of either phase) drawn with the Flat limit on, against:
   - the exact picture (the limit off): equal beyond the limit, for raw
     textures and with the limit off; within it the pixels more than 2 of
     31 off are counted and must stay under 0.1 % of the pixels changed;
   - within the limit, where the renderer takes the same path for it: the
     command with every vertex color set to the floor mean, drawn exactly
     (triangles and dithered quads; not undithered textured quads, whose
     quad to sprite test needs equal colors, nor dithered untextured ones,
     which the exact renderer draws flat only without dither);
   - two fixed cases of the review: a raw quad at x 1016-1032 with dither
     (the polygon range check, not a sprite) and a 16-pixel quad whose
     colors keep it from the sprite path (its texel column stays): equal to
     the exact picture.
   Prints the cases of each kind. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "plugin_lib.h"

struct psx_gpu gpu;
const unsigned char cmd_lengths[256] =
{
	0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	3, 3, 3, 3, 6, 6, 6, 6, 4, 4, 4, 4, 8, 8, 8, 8,
	5, 5, 5, 5, 8, 8, 8, 8, 7, 7, 7, 7, 11, 11, 11, 11,
	2, 2, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3,
	3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4,
	2, 2, 2, 2, 3, 3, 3, 3, 1, 1, 1, 1, 0, 0, 0, 0,
	1, 1, 1, 1, 2, 2, 2, 2, 1, 1, 1, 1, 2, 2, 2, 2,
	3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
	3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
	2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
	2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
	2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
	2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

#include "prim.c"

int renderer_do_cmd_list(uint32_t *list, int list_len, uint32_t *ex_regs,
        int *cycles_sum_out, int *cycles_last, int *last_cmd);

int pcsx_gpu_approx, pcsx_gpu_approx_light, pcsx_gpu_approx_flat;

#define CASES 4000
#define LIMIT 16

static uint16_t mem[1024 * 1024] __attribute__((aligned(64)));
static uint16_t old[1024 * 512], ref[1024 * 512], exact[1024 * 512];
static uint32_t seed = 7;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

static uint32_t xy(int x, int y)
{
    return (uint32_t)(y & 0xffff) << 16 | (uint32_t)(x & 0xffff);
}

static void set_field(int mode, int src_y, int d)
{
    struct psx_gpu_screen screen;

    memset(&screen, 0, sizeof(screen));
    screen.src_y = (short)src_y;
    renderer_notify_screen_change(&screen);
    renderer_set_field(mode, 1, d, 0);
}

static int channel_off(uint16_t a, uint16_t b)
{
    int worst = 0;
    for (int sh = 0; sh < 15; sh += 5) {
        int d = (int)(a >> sh & 31) - (int)(b >> sh & 31);
        d = d < 0 ? -d : d;
        worst = d > worst ? d : worst;
    }
    return worst;
}

static void draw(uint32_t *list, int len)
{
    uint32_t ex[8] = {0};
    int sum = 0, last = 0, cmd = 0;

    renderer_do_cmd_list(list, len, ex, &sum, &last, &cmd);
}

/* every vertex color set to the floor mean, as approx_flat() sets word 0 */
static void mean_of(const uint32_t *g, uint32_t *m, int glen)
{
    unsigned op = g[0] >> 24, nv = op & 8 ? 4 : 3, step = op & 4 ? 3 : 2;
    unsigned sum[3] = {0, 0, 0};

    memcpy(m, g, glen * 4);
    for (unsigned k = 0; k < nv; k++)
        for (int ch = 0; ch < 3; ch++)
            sum[ch] += g[k * step] >> (8 * ch) & 0xff;
    uint32_t c = sum[0] / nv | (sum[1] / nv) << 8 | (sum[2] / nv) << 16;
    for (unsigned k = 0; k < nv; k++)
        m[k * step] = (k ? 0 : op << 24) | c;
}

static uint32_t page_e1(unsigned dither)
{
    return 0xe1000000 | (2u << 7) | 10 | dither << 9;
}

/* the review's two cases: Off and Flat equal */
static int fixed_case(int which)
{
    const unsigned page = (2u << 7) | 10;
    const int raw = which == 0;
    const unsigned x = raw ? 1016 : 100, y = raw ? 12 : 100, u1 = raw ? 16 : 15;
    uint16_t pix[2];

    for (int pass = 0; pass < 2; pass++) {
        memset(mem, 0, sizeof(mem));
        for (unsigned yy = 0; yy <= 16; yy++)
            for (unsigned u = 0; u <= 16; u++)
                mem[yy * 1024 + 640 + u] = raw ? 0x001f : u == 7 ? 0 : 0x7fff;
        uint32_t list[] = {
            page_e1(raw), 0xe2000000, 0xe3000000, 0xe4000000 | (511 << 10) | 1023, 0xe5000000, 0xe6000000,
            (raw ? 0x3d808080u : 0x3c808080u), xy((int)x, (int)y), 0,
            0x808080, xy((int)x + 16, (int)y), page << 16 | u1,
            0x808080, xy((int)x, (int)y + 16), 16 << 8,
            raw ? 0x808080 : 0x909090, xy((int)x + 16, (int)y + 16), 16 << 8 | u1,
        };
        pcsx_gpu_approx_flat = pass ? LIMIT + 1 : 0;
        draw(list, sizeof(list) / 4);
        pix[pass] = mem[y * 1024 + x + (raw ? 0 : 8)];
        memcpy(pass ? ref : exact, mem, sizeof(ref));
    }
    if (memcmp(ref, exact, sizeof(ref))) {
        printf("BAD fixed case %d: off %04x flat %04x\n", which, pix[0], pix[1]);
        return 1;
    }
    printf("fixed case %d: %04x both\n", which, pix[0]);
    return 0;
}

int main(void)
{
    struct rearmed_cbs cbs;
    unsigned kinds[4] = {0, 0, 0, 0}, mean_checked = 0;
    unsigned long st_changed = 0, st_strong = 0, st_cases = 0;

    gpu.vram = mem;
    renderer_init();
    memset(&cbs, 0, sizeof(cbs));
    cbs.dithering = 1;
    cbs.gpu_unai.lighting = 1;
    cbs.gpu_unai.blending = 1;
    renderer_set_config(&cbs);
    set_field(GPU_ILACE_PROGRESSIVE, 0, 0);
    if (fixed_case(0) || fixed_case(1))
        return 1;
    for (int n = 0; n < CASES; n++) {
        uint32_t list[48], g[16], m[16];
        int len = 0, glen = 0;
        unsigned op = 0x30 | (next() & 0xf), tex = op & 4, nv = op & 8 ? 4 : 3;
        int near = (int)(next() % 4) != 0, off = !(next() % 8);
        uint32_t base = next() & 0xffffff;
        unsigned dither = next() & 1;

        for (int i = 0; i < 1024 * 512; i++)
            old[i] = (uint16_t)next();
        /* state: texture page in rows 256-511 (4, 8 or 15 bpp, semi mode), dither, window, area,
           offset, mask */
        list[len++] = 0xe1000000 | (8 + next() % 8) | 1 << 4 | (next() % 4) << 5 | (next() % 3) << 7
                | dither << 9;
        list[len++] = 0xe2000000 | (next() % 4 ? 0 : next() & 0xfffff);
        list[len++] = 0xe3000000 | (next() % 16) << 10 | next() % 32;
        list[len++] = 0xe4000000 | (200 + next() % 56) << 10 | (300 + next() % 200);
        list[len++] = 0xe5000000 | (next() % 16) << 11 | next() % 16;
        list[len++] = 0xe6000000 | next() % 4;
        /* quads with a texture box now and then (the sprite test) */
        int box = tex && nv == 4 && !(next() % 3);
        int bx = (int)(next() % 400), by = (int)(next() % 200), bw = 1 + (int)(next() % 60);
        int bh = 1 + (int)(next() % 40);
        uint32_t u0 = next() % 128, v0 = next() % 128;
        for (unsigned k = 0; k < nv; k++) {
            uint32_t c = base;
            if (k) {
                for (int ch = 0; ch < 3; ch++) {
                    int v = (int)(base >> (8 * ch) & 0xff) + (int)(next() % (near ? LIMIT + 1 : 80))
                            - (near ? LIMIT / 2 : 40);
                    v = v < 0 ? 0 : v > 255 ? 255 : v;
                    c = (c & ~(0xffu << (8 * ch))) | (uint32_t)v << (8 * ch);
                }
            }
            g[glen++] = (k ? 0 : op << 24) | c;
            if (box) {
                int kx = k & 1, ky = k >> 1;
                g[glen++] = xy(bx + kx * bw, by + ky * bh);
                g[glen++] = (k == 0 ? (uint32_t)(256 * 64 + 16) << 16 : k == 1 ? (uint32_t)(9 | 1 << 4) << 16 : 0)
                        | (v0 + (uint32_t)(ky * bh)) << 8 | (u0 + (uint32_t)(kx * bw));
                continue;
            }
            g[glen++] = xy((int)(next() % 500) - 20, (int)(next() % 260) - 20);
            if (tex)
                g[glen++] = (k == 0 ? (uint32_t)(256 * 64 + (next() % 4) * 16) << 16
                        : k == 1 ? (uint32_t)((8 + next() % 8) | 1 << 4) << 16 : 0) | (next() & 0xffff);
        }
        unsigned spread = 0;
        for (int ch = 0; ch < 3; ch++) {
            unsigned lo = 255, hi = 0;
            for (unsigned k = 0; k < nv; k++) {
                unsigned v = g[k * (tex ? 3 : 2)] >> (8 * ch) & 0xff;
                lo = v < lo ? v : lo;
                hi = v > hi ? v : hi;
            }
            spread = hi - lo > spread ? hi - lo : spread;
        }
        int raw = tex && (op & 1);
        /* colors equal in their 5-bit values: the renderer draws these flat with the first color
           already (textured, or untextured without dither), as with the limit off */
        uint32_t xr = 0;
        for (unsigned k = 1; k < nv; k++)
            xr |= g[0] ^ g[k * (tex ? 3 : 2)];
        int equal5 = !(xr & 0xf8f8f8) && (tex || !dither);
        int flat = !off && !raw && !equal5 && spread <= LIMIT;
        int field = (int)(next() % 3);
        if (field)
            set_field(GPU_ILACE_BOB, (int)(next() % 2), field - 1);
        else
            set_field(GPU_ILACE_PROGRESSIVE, 0, 0);

        /* the exact picture */
        pcsx_gpu_approx_flat = 0;
        memcpy(mem, old, sizeof(old));
        memcpy(list + len, g, glen * 4);
        draw(list, len + glen);
        memcpy(exact, mem, sizeof(exact));
        /* the same command with the limit on (or off) */
        pcsx_gpu_approx_flat = off ? 0 : LIMIT + 1;
        memcpy(mem, old, sizeof(old));
        draw(list, len + glen);
        /* the mean colors drawn exactly, where the renderer takes the same path */
        int same_path = tex ? !(nv == 4 && !dither) : !dither;
        if (flat && same_path) {
            memcpy(ref, mem, sizeof(ref));
            pcsx_gpu_approx_flat = 0;
            memcpy(mem, old, sizeof(old));
            mean_of(g, m, glen);
            memcpy(list + len, m, glen * 4);
            draw(list, len + glen);
            if (memcmp(mem, ref, sizeof(ref))) {
                printf("BAD case %d op %02x spread %u dither %u: not the mean colors drawn exactly\n",
                        n, op, spread, dither);
                return 1;
            }
            mean_checked++;
        }
        int worst = 0;
        unsigned strong = 0, changed = 0;
        for (int i = 0; i < 1024 * 512; i++) {
            int d = channel_off(flat && same_path ? ref[i] : mem[i], exact[i]);
            worst = d > worst ? d : worst;
            strong += d > 2;
            changed += exact[i] != old[i];
        }
        /* every bit, the mask bit too */
        if (!flat && memcmp(mem, exact, sizeof(exact))) {
            printf("BAD case %d op %02x spread %u raw %d off %d: not the exact picture\n", n, op, spread,
                    raw, off);
            return 1;
        }
        if (flat) {
            st_changed += changed;
            st_strong += strong;
            st_cases += strong != 0;
            if (strong)
                printf("off >2: case %d op %02x spread %u dither %u field %d box %d: %u px, max %d of 31\n",
                        n, op, spread, dither, field, box, strong, worst);
        }
        kinds[(tex ? 2 : 0) + flat]++;
    }
    printf("flat: %lu of %lu pixels changed more than 2 of 31 off the exact picture, in %lu cases\n",
            st_strong, st_changed, st_cases);
    if (st_strong * 1000 > st_changed) {
        printf("BAD: over 0.1 %%\n");
        return 1;
    }
    printf("unai_flat untextured gouraud %u flat %u, textured gouraud %u flat %u, mean checked %u\n",
            kinds[0], kinds[1], kinds[2], kinds[3], mean_checked);
    return 0;
}
