/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The 480-line field filter of the renderer. Random primitives (polygons,
   rectangles and sprites, lines and strips, fills; random drawing areas,
   offsets, mask bits, texture windows and blending) are drawn once with
   progressive and once with bob or weave on the same VRAM:
   - no feedback (texture page and CLUT outside the rows drawn): the kept
     rows equal progressive, the skipped rows keep the old VRAM;
   - feedback (15-bit raw sprites reading rows they draw): every row equals
     a reference that draws the kept rows top to bottom, left to right,
     reading the texels from the VRAM as it is at that moment;
   - weave with GP0(E1h) bit 10 set: all rows equal progressive;
   - the field the renderer reports: the phase after a command with kept
     rows, also when every store is masked; unchanged after a command
     clipped to no rows, a tile of width 0 and a tile left of the area.
   Prints a hash of the bob VRAM; builds with and without the fast paths
   and with VRAM_STRIDE 1024 and 1056 must print the same hash. */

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

int prim_try_simplify_quad_t(void *simplified, const void *prim)
{
    return 0;
}

int prim_try_simplify_quad_gt(void *simplified, const void *prim)
{
    return 0;
}

int renderer_do_cmd_list(uint32_t *list, int list_len, uint32_t *ex_regs,
        int *cycles_sum_out, int *cycles_last, int *last_cmd);

#define CASES 6000

#ifdef PCSX_VRAM_STRIDE
#define ROW PCSX_VRAM_STRIDE
#else
#define ROW 1024
#endif

/* aligned as gpulib's VRAM: dithering picks the column from the address;
   twice the size as gpulib allocates, so texture reads past row 511 stay inside */
static uint16_t mem[ROW * 1024] __attribute__((aligned(64)));
static uint16_t old[ROW * 512], prog[ROW * 512], ref[ROW * 512];
static uint32_t seed = 1;
static int bad;

#ifdef UNAI_STORE_HOOK
/* stores of the renderer's C++ paths (le16_t) while a filtered draw runs */
static int hook_on, hook_m, hook_p;
static unsigned hook_stores, hook_bad;

void unai_store_hook(const void *dst)
{
    ptrdiff_t off = (const uint16_t *)dst - mem;

    if (!hook_on || off < 0 || off >= ROW * 512)
        return;
    hook_stores++;
    if (((off / ROW) ^ hook_p) & hook_m)
        hook_bad++;
}
#define HOOK(on, m, p) (hook_on = (on), hook_m = (m), hook_p = (p))
#else
#define HOOK(on, m, p) ((void)0)
#endif

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

static uint32_t xy(int x, int y)
{
    return (uint32_t)(y & 0xffff) << 16 | (uint32_t)(x & 0xffff);
}

static void set_field(int mode, int src_y, int d, int reset)
{
    struct psx_gpu_screen screen;

    memset(&screen, 0, sizeof(screen));
    screen.src_y = (short)src_y;
    renderer_notify_screen_change(&screen);
    renderer_set_field(mode, 1, d, reset);
}

static void draw(uint32_t *list, int len)
{
    uint32_t ex[8] = {0};
    int sum = 0, last = 0, cmd = 0;

    renderer_do_cmd_list(list, len, ex, &sum, &last, &cmd);
}

/* draw settings: texture page, window, area, offset, mask bits */
static int settings(uint32_t *list, uint32_t tpage, int dfe, int top, int bot, int win, int mask)
{
    int len = 0, x0 = (int)(next() % 512), x1 = x0 + (int)(next() % 512);

    list[len++] = 0xe1000000 | (uint32_t)dfe << 10 | (next() & 1) << 9 | tpage;
    list[len++] = 0xe2000000 | (win ? next() & 0xfffff : 0);
    list[len++] = 0xe3000000 | (uint32_t)top << 10 | (uint32_t)x0;
    list[len++] = 0xe4000000 | (uint32_t)bot << 10 | (uint32_t)(x1 > 1023 ? 1023 : x1);
    list[len++] = 0xe5000000 | ((next() % 64 - 32) & 0x7ff) | ((next() % 64 - 32) & 0x7ff) << 11;
    list[len++] = 0xe6000000 | (uint32_t)mask;
    return len;
}

/* one random primitive in rows by .. by + 160 */
static int primitive(uint32_t *list, int len, int bx, int by, uint32_t clut, uint32_t tpage)
{
    uint32_t kind = next() % 6, op;
    int size = 4 + (int)(next() % 160);

    switch (kind) {
    case 0: case 1: {       /* polygon, any shading and texture */
        int tex = next() & 1, gouraud = next() & 1, quad = next() & 1;
        op = 0x20 | (gouraud ? 0x10 : 0) | (quad ? 8 : 0) | (tex ? 4 : 0) | (next() & 3);
        list[len++] = op << 24 | (next() & 0xffffff);
        for (int v = 0; v < (quad ? 4 : 3); v++) {
            if (gouraud && v)
                list[len++] = next() & 0xffffff;
            list[len++] = xy(bx + (int)(next() % size), by + (int)(next() % size));
            if (tex)
                list[len++] = (v == 0 ? clut << 16 : v == 1 ? tpage << 16 : 0) | (next() & 0xffff);
        }
        break;
    }
    case 2: {               /* rectangle or sprite, any size form */
        int tex = next() & 1, sz = (int)(next() % 4);
        op = 0x60 | (uint32_t)sz << 3 | (tex ? 4 : 0) | (next() & 3);
        list[len++] = op << 24 | (next() & 0xffffff);
        list[len++] = xy(bx + (int)(next() % 64), by + (int)(next() % 64));
        if (tex)
            list[len++] = clut << 16 | (next() & 0xffff);
        if (sz == 0)
            list[len++] = xy(1 + (int)(next() % 200), 1 + (int)(next() % 150));
        break;
    }
    case 3: {               /* line or strip, flat or Gouraud */
        int gouraud = next() & 1, strip = next() & 1, n = strip ? 2 + (int)(next() % 4) : 2;
        op = 0x40 | (gouraud ? 0x10 : 0) | (strip ? 8 : 0) | (next() & 2);
        list[len++] = op << 24 | (next() & 0xffffff);
        for (int v = 0; v < n; v++) {
            if (gouraud && v)
                list[len++] = next() & 0xffffff;
            list[len++] = xy(bx + (int)(next() % size), by + (int)(next() % size));
        }
        if (strip)
            list[len++] = 0x55555555;
        break;
    }
    case 4:                 /* fill: 16-pixel columns, rows as given */
        list[len++] = 0x02000000 | (next() & 0xffffff);
        list[len++] = xy((int)(next() % 1024), by + (int)(next() % 64));
        list[len++] = xy((int)(next() % 512), (int)(next() % 100));
        break;
    default:                /* sprite 8x8 or 16x16, textured */
        op = 0x74 | (next() & 1) << 3 | (next() & 3);
        list[len++] = op << 24 | (next() & 0xffffff);
        list[len++] = xy(bx + (int)(next() % 64), by + (int)(next() % 64));
        list[len++] = clut << 16 | (next() & 0xffff);
        break;
    }
    return len;
}

static void check_rows(const char *what, int n, int m, int p)
{
    for (int y = 0; y < 512; y++) {
        const uint16_t *want = ((y ^ p) & m) ? old : prog;
        if (memcmp(mem + y * ROW, want + y * ROW, 1024 * 2)) {
            if (bad++ < 10)
                printf("BAD %s case %d row %d (%s)\n", what, n, y, ((y ^ p) & m) ? "skipped" : "kept");
            return;
        }
    }
}

/* 15-bit raw sprite at (x, y), w x h, texels from texture page (tx, ty) + (u, v):
   kept rows top to bottom, texel 0 transparent, from the VRAM of that moment */
static void sprite_reference(uint16_t *v, int x, int y, int w, int h, int tx, int ty, int u, int vv,
        int top, int bot, int left, int right, int p)
{
    for (int r = 0; r < h; r++) {
        int dy = y + r;
        if (dy < top || dy > bot || ((dy ^ p) & 1))
            continue;
        for (int c = 0; c < w; c++) {
            int dx = x + c;
            if (dx < left || dx > right)
                continue;
            uint16_t t = v[(ty + ((vv + r) & 255)) * ROW + tx + ((u + c) & 255)];
            if (t)
                v[dy * ROW + dx] = t;
        }
    }
}

int main(void)
{
    struct rearmed_cbs cbs;
    uint32_t h = 2166136261u;
    int feedback = 0, crop = 0, weave_all = 0;

    gpu.vram = mem;
    renderer_init();
    memset(&cbs, 0, sizeof(cbs));
    cbs.dithering = 1;
    cbs.gpu_unai.lighting = 1;
    cbs.gpu_unai.blending = 1;
    renderer_set_config(&cbs);
    for (int n = 0; n < CASES; n++) {
        uint32_t list[40];
        int src_y = (int)(next() % 512), d = (int)(next() & 1), p = (src_y ^ d ^ 1) & 1;
        int weave = !(next() % 4), dfe = weave && !(next() % 2), mode = weave ? GPU_ILACE_WEAVE : GPU_ILACE_BOB;
        int mask = (int)(next() % 4), len;

        /* padding columns constant: padded and unpadded builds see the same values */
        for (int i = 0; i < ROW * 512; i++)
            old[i] = i % ROW < 1024 ? (uint16_t)next() & (next() % 3 ? 0x7fff : 0xffff) : 0x5aa5;

        if (n % 8 == 7) {
            /* feedback: a 15-bit raw sprite whose texels are rows it draws */
            int x = (int)(next() % 700), y = (int)(next() % 200), w = 1 + (int)(next() % 200);
            int ht = 1 + (int)(next() % 120), tx = (int)(next() % 8) * 64, ty = (int)(next() % 2) * 256;
            int u = (int)(next() % 256), vv = (y - ty + (int)(next() % 8) - 4) & 255;
            int top = (int)(next() % 64), bot = 300 + (int)(next() % 200), left = (int)(next() % 64), right = 1023;
            uint32_t tpage = (uint32_t)(tx / 64) | (uint32_t)(ty / 256) << 4 | 2 << 7;

            len = 0;
            list[len++] = 0xe1000000 | tpage;
            list[len++] = 0xe2000000;
            list[len++] = 0xe3000000 | (uint32_t)top << 10 | (uint32_t)left;
            list[len++] = 0xe4000000 | (uint32_t)bot << 10 | (uint32_t)right;
            list[len++] = 0xe5000000;
            list[len++] = 0xe6000000;
            list[len++] = 0x65808080;
            list[len++] = xy(x, y);
            list[len++] = (uint32_t)(vv << 8 | u);
            list[len++] = xy(w, ht);
            memcpy(ref, old, sizeof(ref));
            sprite_reference(ref, x, y, w, ht, tx, ty, u, vv, top, bot, left, right, p);
            memcpy(mem, old, sizeof(old));
            set_field(GPU_ILACE_BOB, src_y, d, 0);
            HOOK(1, 1, p);
            draw(list, len);
            HOOK(0, 0, 0);
            if (memcmp(mem, ref, sizeof(old)) && bad++ < 10)
                printf("BAD feedback case %d\n", n);
            feedback++;
        } else {
            /* no feedback: texture page and CLUT in rows 256..511, drawing in rows 0..255 */
            uint32_t tmode = next() % 3, tpage = (next() % 16) | 1 << 4 | (next() & 3) << 5 | tmode << 7;
            uint32_t clut = (256 + next() % 256) << 6 | (next() % 64);
            int bot = 64 + (int)(next() % 192), top = (int)(next() % 64);

            int start;

            len = settings(list, tpage, dfe, top, bot, !(next() % 4), mask);
            start = len;
            len = primitive(list, len, -20 + (int)(next() % 900), top - 20 + (int)(next() % 80), clut, tpage);
            if (list[start] >> 24 == 0x02) {
                /* fills ignore the drawing area: rows below 256 */
                list[start + 1] = (list[start + 1] & 0xffff) | (list[start + 1] >> 16 & 127) << 16;
                list[start + 2] = (list[start + 2] & 0xffff) | (list[start + 2] >> 16 & 127) << 16;
            }
            memcpy(mem, old, sizeof(old));
            set_field(GPU_ILACE_PROGRESSIVE, src_y, d, 0);
            draw(list, len);
            if (renderer_ilace_rows() != -1 && bad++ < 10)
                printf("BAD progressive case %d: rows %d\n", n, renderer_ilace_rows());
            memcpy(prog, mem, sizeof(prog));
            memcpy(mem, old, sizeof(old));
            set_field(mode, src_y, d, 0);
            HOOK(1, weave && dfe ? 0 : 1, p);
            draw(list, len);
            HOOK(0, 0, 0);
            check_rows(weave ? "weave" : "bob", n, weave && dfe ? 0 : 1, p);
            /* the rows the GPU thread lets draw during conversion: the
               kept parity, none without the filter */
            if (renderer_ilace_rows() != (weave && dfe ? -1 : p) && bad++ < 10)
                printf("BAD %s case %d: rows %d, kept parity %d\n", weave ? "weave" : "bob", n,
                        renderer_ilace_rows(), weave && dfe ? -1 : p);
            crop++;
            weave_all += weave && dfe;
        }
        for (int y = 0; y < 512; y++)
            for (int x = 0; x < 1024; x++)
                h = (h ^ mem[y * ROW + x]) * 16777619u;
    }

    /* the reported field: a tile with every store masked, then one clipped away */
    {
        uint32_t list[16];
        int len = 0;
        for (int i = 0; i < ROW * 512; i++)
            mem[i] = 0x8000;
        set_field(GPU_ILACE_BOB, 0, 0, 1);          /* phase 1, last 0 */
        list[len++] = 0xe3000000;
        list[len++] = 0xe4000000 | 511 << 10 | 1023;
        list[len++] = 0xe5000000;
        list[len++] = 0xe6000002;                   /* check mask: no store */
        list[len++] = 0x60123456;
        list[len++] = xy(10, 10);
        list[len++] = xy(20, 20);
        draw(list, len);
        if (renderer_get_field() != 1 && bad++ < 10)
            printf("BAD masked tile: field %d, want 1\n", renderer_get_field());
        set_field(GPU_ILACE_BOB, 1, 0, 1);          /* phase 0, last 0 */
        set_field(GPU_ILACE_BOB, 0, 0, 0);          /* phase 1, last kept */
        len = 0;
        list[len++] = 0xe3000000 | 100 << 10;
        list[len++] = 0xe4000000 | 200 << 10 | 1023;
        list[len++] = 0x60123456;
        list[len++] = xy(10, 10);
        list[len++] = xy(20, 20);                    /* rows 10..29: outside 100..200 */
        draw(list, len);
        if (renderer_get_field() != 0 && bad++ < 10)
            printf("BAD clipped tile: field %d, want 0\n", renderer_get_field());
        len = 0;
        list[len++] = 0xe3000000 | 100;             /* columns 100.. */
        list[len++] = 0xe4000000 | 511 << 10 | 1023;
        list[len++] = 0x60123456;
        list[len++] = xy(10, 10);
        list[len++] = xy(0, 20);                     /* width 0 */
        list[len++] = 0x60123456;
        list[len++] = xy(10, 10);
        list[len++] = xy(50, 20);                    /* columns 10..59: left of 100 */
        draw(list, len);
        if (renderer_get_field() != 0 && bad++ < 10)
            printf("BAD empty tiles: field %d, want 0\n", renderer_get_field());
    }
#ifdef UNAI_STORE_HOOK
    printf("store hook: %u stores of filtered draws, %u on skipped rows\n", hook_stores, hook_bad);
    if (hook_bad || !hook_stores)
        bad++;
#endif
    printf("cases: crop %d (weave with bit 10 %d), feedback %d\n", crop, weave_all, feedback);
    printf("unai ilace hash %08x\n", (unsigned)h);
    printf(bad ? "ILACE ORACLE FAIL %d\n" : "ILACE ORACLE OK\n", bad);
    return bad != 0;
}
