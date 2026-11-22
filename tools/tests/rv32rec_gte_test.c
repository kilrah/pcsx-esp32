/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* rv32rec_gte.c against the core's GTE handlers: all 64 registers after
   each command, from random register files and values at the limits,
   with and without known ranges. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../components/pcsx/rv32rec/rv32rec.h"
#include "../../components/pcsx/rv32rec/rv32rec_gte.h"

#define KM(s)	RV32REC_GTE_MATRIX(s)
#define KV(s)	RV32REC_GTE_VECTOR(s)

psxRegisters psxRegs;

static u64 seed = 0x9e3779b97f4a7c15ull;

static u32 rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (u32)(seed >> 16);
}

static const s16 edges16[] = {
    0, 1, -1, 0x7fff, -0x8000, 0x3fff, -0x4000, 0x4000, -0x4001, 0x1000,
    -0x1000, 0xfff, 0x400, -0x400, 0x3ff, -0x401, 0x100, 0xff,
};

static u32 value16(void)
{
    switch (rnd() % 4) {
    case 0: return rnd() & 0xffff;
    case 1: return (u16)(edges16[rnd() % 18] + (s32)(rnd() % 3) - 1);
    case 2: return (u16)((s32)(rnd() << 16) >> (16 + rnd() % 16));
    default: return (u16)((s32)(rnd() << 18) >> 18);
    }
}

static const s32 edges32[] = {
    0, 1, -1, 0x3fffffff, -0x40000000, 0x40000000, -0x40000001, 0x7fffffff,
    INT32_MIN, 0x7ffff, -0x80000, 0x1000000, 0xa00000, 0x780000,
};

static u32 value32(void)
{
    switch (rnd() % 4) {
    case 0: return rnd();
    case 1: return (u32)edges32[rnd() % 14] + rnd() % 3 - 1;
    case 2: return (u32)((s32)rnd() >> (rnd() % 32));
    default: return value16() | value16() << 16;
    }
}

static void set_half(psxCP2Regs *r, int ctrl, int n, s16 v)
{
    u32 *w = (ctrl ? r->CP2C.r : r->CP2D.r) + n / 2;

    *w = n & 1 ? (*w & 0xffff) | (u32)(u16)v << 16 : (*w & ~0xffffu) | (u16)v;
}

/* Control registers as CTC2 stores them */
static void ctc2_forms(psxCP2Regs *r)
{
    static const int ext[] = { 4, 12, 20, 26, 27, 29, 30 };

    for (int i = 0; i < 7; i++)
        r->CP2C.r[ext[i]] = (s32)(s16)r->CP2C.r[ext[i]];
    r->CP2C.r[31] &= 0x7ffff000;
}

static void random_regs(psxCP2Regs *r)
{
    static const s16 big[] = { 0x7fff, -0x8000, 0x3fff, -0x4000 };

    for (int i = 0; i < 32; i++) {
        r->CP2D.r[i] = rnd() % 3 ? value16() | value16() << 16 : value32();
        r->CP2C.r[i] = rnd() % 3 ? value16() | value16() << 16 : value32();
    }
    if (rnd() % 4) {
        /* Matrices and translations in range */
        for (int m = 0; m < 24; m += 8)
            for (int e = 0; e < 9; e++)
                set_half(r, 1, 2 * m + e, (s16)((s32)(rnd() << 17) >> 17));
        for (int i = 0; i < 3; i++) {
            r->CP2C.r[5 + i] = (s32)rnd() >> (2 + rnd() % 30);
            r->CP2C.r[13 + i] = (s32)rnd() >> (2 + rnd() % 30);
        }
    }
    if (rnd() % 8 == 0) {
        /* Limits: row sums near 2^31 */
        int one = rnd() % 2;

        for (int m = 0; m < 24; m += 8) {
            int at = rnd() % 9;

            for (int e = 0; e < 9; e++)
                set_half(r, 1, 2 * m + e, one ? big[e == at ? rnd() % 2 : 2 + rnd() % 2]
                    : big[rnd() % 4]);
        }
        for (int n = 0; n < 24; n++)
            set_half(r, 0, n, big[rnd() % (rnd() % 2 ? 2 : 4)]);
        for (int i = 0; i < 3; i++)
            r->CP2C.r[5 + i] = r->CP2C.r[13 + i] = 0;
    }
    ctc2_forms(r);
}

static unsigned compared;

static void same(const psxCP2Regs *a, const psxCP2Regs *b, u32 code)
{
    if (memcmp(a, b, sizeof(*a))) {
        for (int i = 0; i < 64; i++)
            if (((const u32 *)a)[i] != ((const u32 *)b)[i])
                fprintf(stderr, "code %08x r%d: core %08x rv32rec %08x\n", code, i,
                    ((const u32 *)a)[i], ((const u32 *)b)[i]);
        abort();
    }
}

/* Runs code with both handlers from r, with the register file just
   written (no ranges known), then again with the ranges the first run
   found; returns the slow-path count of the first run. */
static u32 compare(const psxCP2Regs *r, u32 code)
{
    psxCP2Regs a = *r, b = *r, c = *r;
    gte_handler *h = rv32rec_gte_handler(code);
    u32 slow = rv32rec_gte_slow, checks = rv32rec_gte_checks, known;

    assert(h);
    gteGetHandler(code)(&a, code);
    rv32rec_gte_forget();
    h(&b, code);
    slow = rv32rec_gte_slow - slow;
    same(&a, &b, code);
    /* In range: recorded, and the second run checks nothing. */
    known = rv32rec_gte_known;
    assert(slow || (known && rv32rec_gte_checks == checks + 1));
    h(&c, code);
    same(&a, &c, code);
    assert(slow || rv32rec_gte_checks == checks + 1);
    assert(rv32rec_gte_known == known);
    /* The flagless form (G4a): every word but FLAG as gte.c, with the
       ranges unknown and known */
    if (rv32rec_gte_handler_nf(code)) {
        psxCP2Regs d = *r, e = *r;

        rv32rec_gte_forget();
        rv32rec_gte_handler_nf(code)(&d, code);
        rv32rec_gte_handler_nf(code)(&e, code);
        d.CP2C.r[31] = e.CP2C.r[31] = a.CP2C.r[31];
        same(&a, &d, code);
        same(&a, &e, code);
        rv32rec_gte_known = known;
    }
    compared++;
    return slow;
}

static u32 code_of(u32 op, u32 sf, u32 mx, u32 v, u32 cv, u32 lm)
{
    return op | sf << 19 | mx << 17 | v << 15 | cv << 13 | lm << 10;
}

/* Handlers exist for RTPS/RTPT/NCCS/NCCT with sf = 1 and MVMVA without
   mx = 3 or cv = 2; other fields do not matter. */
static void check_selection(void)
{
    for (u32 i = 0; i < 1u << 16; i++) {
        u32 code = (i & 0x3f) | (i >> 6 & 0x3ff) << 10 | (rnd() & 0x3c0) | 0x4a000000;
        u32 op = code & 0x3f, sf = code >> 19 & 1, mx = code >> 17 & 3, cv = code >> 13 & 3;
        int want = ((op == GTEOP_RTPS || op == GTEOP_RTPT || op == GTEOP_NCCS
                || op == GTEOP_NCCT) && sf)
            || (op == GTEOP_MVMVA && mx != 3 && cv != 2);

        assert(!rv32rec_gte_handler(code) == !want);
    }
}

/* Each kind of value at the guard limits takes the expected path. */
static void check_limits(void)
{
    psxCP2Regs r;
    u32 rtps = code_of(GTEOP_RTPS, 1, 0, 0, 0, 0), rtpt = code_of(GTEOP_RTPT, 1, 0, 0, 0, 1);

    for (int k = 0; k < 2000; k++) {
        u32 mx = rnd() % 3, cv = (u32[]){ 0, 1 }[rnd() % 2], m = mx * 8;
        u32 mv = code_of(GTEOP_MVMVA, rnd() % 2, mx, rnd() % 4, cv, rnd() % 2);
        u32 t = cv * 8 + 5;
        int e = rnd() % 9;

        random_regs(&r);
        for (int i = 0; i < 9; i++) {
            set_half(&r, 1, 2 * m + i, (s16)((s32)(rnd() << 18) >> 18));
            set_half(&r, 1, i, (s16)((s32)(rnd() << 18) >> 18));
        }
        for (int i = 0; i < 3; i++)
            r.CP2C.r[t + i] = r.CP2C.r[5 + i] = (s32)rnd() >> 3;
        ctc2_forms(&r);
        assert(compare(&r, rtps) == 0 && compare(&r, rtpt) == 0 && compare(&r, mv) == 0);

        /* Matrix entries: -2^14 fast, 2^14 and -2^14 - 1 slow */
        set_half(&r, 1, 2 * m + e, -0x4000);
        set_half(&r, 1, e, -0x4000);
        ctc2_forms(&r);
        assert(compare(&r, mv) == 0 && compare(&r, rtps) == 0);
        set_half(&r, 1, 2 * m + e, rnd() % 2 ? 0x4000 : -0x4001);
        set_half(&r, 1, e, rnd() % 2 ? 0x4000 : -0x4001);
        ctc2_forms(&r);
        assert(compare(&r, mv) == 1 && compare(&r, rtpt) == 1);
        set_half(&r, 1, 2 * m + e, 0x3fff);
        set_half(&r, 1, e, 0x3fff);
        ctc2_forms(&r);

        /* Translations: -2^30 and 2^30 - 1 fast, 2^30 and -2^30 - 1 slow */
        r.CP2C.r[t + rnd() % 3] = rnd() % 2 ? -0x40000000 : 0x3fffffff;
        r.CP2C.r[5 + rnd() % 3] = rnd() % 2 ? -0x40000000 : 0x3fffffff;
        assert(compare(&r, mv) == 0 && compare(&r, rtps) == 0);
        r.CP2C.r[t + rnd() % 3] = rnd() % 2 ? 0x40000000 : -0x40000001;
        r.CP2C.r[5 + rnd() % 3] = rnd() % 2 ? 0x40000000 : -0x40000001;
        assert(compare(&r, mv) == 1 && compare(&r, rtpt) == 1);
    }

    /* Without a translation, any translation register is fast. */
    random_regs(&r);
    for (int i = 0; i < 9; i++)
        set_half(&r, 1, i, 0x100);
    r.CP2C.r[5] = 0x7fffffff;
    ctc2_forms(&r);
    assert(compare(&r, code_of(GTEOP_MVMVA, 1, 0, 0, 3, 0)) == 0);
    assert(compare(&r, code_of(GTEOP_MVMVA, 1, 0, 0, 0, 0)) == 1);

    /* A row of 2^29 + 2^29 + 2^30 = 2^31 needs R33 checked. */
    random_regs(&r);
    for (int i = 0; i < 9; i++)
        set_half(&r, 1, i, 0x100);
    set_half(&r, 1, 6, -0x4000);
    set_half(&r, 1, 7, -0x4000);
    set_half(&r, 1, 8, -0x8000);
    for (int n = 0; n < 6; n++)
        set_half(&r, 0, n, -0x8000);
    r.CP2C.r[5] = r.CP2C.r[6] = r.CP2C.r[7] = 0;
    ctc2_forms(&r);
    assert(compare(&r, rtps) == 1);
}

/* A known matrix does not stand for its vector: after MVMVA without a
   translation records the rotation matrix, RTPS still checks TR. */
static void check_partial_known(void)
{
    psxCP2Regs r;

    for (int k = 0; k < 200; k++) {
        random_regs(&r);
        for (int i = 0; i < 9; i++)
            set_half(&r, 1, i, (s16)((s32)(rnd() << 18) >> 18));
        r.CP2C.r[5 + rnd() % 3] = rnd() % 2 ? 0x7fffffff : INT32_MIN;
        ctc2_forms(&r);
        rv32rec_gte_forget();

        psxCP2Regs a = r, b = r, c = r, d = r;
        u32 mv = code_of(GTEOP_MVMVA, 1, 0, rnd() % 4, 3, rnd() % 2);
        u32 rtps = code_of(GTEOP_RTPS, 1, 0, 0, 0, rnd() % 2);
        u32 slow = rv32rec_gte_slow;

        gteGetHandler(mv)(&a, mv);
        rv32rec_gte_handler(mv)(&b, mv);
        same(&a, &b, mv);
        assert(rv32rec_gte_known == KM(0) && rv32rec_gte_slow == slow);
        gteGetHandler(rtps)(&c, rtps);
        rv32rec_gte_handler(rtps)(&d, rtps);
        same(&c, &d, rtps);
        assert(rv32rec_gte_slow == slow + 1 && rv32rec_gte_known == KM(0));
        compared += 2;
    }
}

/* NCCS/NCCT need the light and colour matrices and BK: one of them out
   of range runs gte.c even when the others are known, and a check
   records only those three. */
static void check_ncc_ranges(void)
{
    psxCP2Regs r;

    for (int k = 0; k < 400; k++) {
        u32 lm = rnd() % 2, ncc = code_of(rnd() % 2 ? GTEOP_NCCT : GTEOP_NCCS, 1, 0, 0, 0, lm);
        u32 mv = code_of(GTEOP_MVMVA, 1, 1, rnd() % 4, 1, lm);
        int bad = k % 4;
        u32 slow;

        random_regs(&r);
        /* Rotation out of range; light and colour in range */
        set_half(&r, 1, 0, 0x7fff);
        for (int i = 0; i < 9; i++) {
            set_half(&r, 1, 16 + i, (s16)((s32)(rnd() << 18) >> 18));
            set_half(&r, 1, 32 + i, (s16)((s32)(rnd() << 18) >> 18));
        }
        for (int i = 0; i < 3; i++)
            r.CP2C.r[13 + i] = (s32)rnd() >> (3 + rnd() % 29);
        if (bad == 1)
            set_half(&r, 1, 32 + rnd() % 9, rnd() % 2 ? 0x7fff : -0x8000);
        else if (bad == 2)
            r.CP2C.r[13 + rnd() % 3] = rnd() % 2 ? 0x7fffffff - (s32)(rnd() % 4096) : INT32_MIN;
        else if (bad == 3) {
            /* Light rows of +-2^15 with full-size vectors pass 2^31 */
            for (int i = 0; i < 9; i++)
                set_half(&r, 1, 16 + i, rnd() % 2 ? 0x7fff : -0x8000);
            for (int n = 0; n < 6; n++)
                set_half(&r, 0, n, rnd() % 2 ? 0x7fff : -0x8000);
        }
        ctc2_forms(&r);

        psxCP2Regs a = r, b = r, c = r, d = r;

        /* MVMVA with the light matrix and BK records those two only */
        rv32rec_gte_forget();
        gteGetHandler(mv)(&a, mv);
        rv32rec_gte_handler(mv)(&b, mv);
        same(&a, &b, mv);
        assert(rv32rec_gte_known == (bad >= 2 ? 0u : KM(1) | KV(1)));
        slow = rv32rec_gte_slow;
        gteGetHandler(ncc)(&c, ncc);
        rv32rec_gte_handler(ncc)(&d, ncc);
        same(&c, &d, ncc);
        assert(rv32rec_gte_slow == slow + (bad != 0));
        assert(rv32rec_gte_known == (bad == 0 ? KM(1) | KM(2) | KV(1)
                                     : bad == 1 ? KM(1) | KV(1) : 0u));
        compared += 2;
    }
}

/* Random register files for every handled command */
static void check_random(unsigned rounds)
{
    psxCP2Regs r;
    u32 slow = 0, fast = 0;

    for (unsigned k = 0; k < rounds; k++)
        for (u32 lm = 0; lm < 2; lm++) {
            u32 n;

            random_regs(&r);
            n = compare(&r, code_of(GTEOP_RTPS, 1, 0, 0, 0, lm));
            slow += n, fast += !n;
            random_regs(&r);
            n = compare(&r, code_of(GTEOP_RTPT, 1, 0, 0, 0, lm));
            slow += n, fast += !n;
            random_regs(&r);
            n = compare(&r, code_of(GTEOP_NCCS, 1, 0, 0, 0, lm));
            slow += n, fast += !n;
            random_regs(&r);
            n = compare(&r, code_of(GTEOP_NCCT, 1, 0, 0, 0, lm));
            slow += n, fast += !n;
            for (u32 sf = 0; sf < 2; sf++)
                for (u32 mx = 0; mx < 3; mx++)
                    for (u32 v = 0; v < 4; v++)
                        for (u32 cv = 0; cv < 4; cv++) {
                            if (cv == 2)
                                continue;
                            random_regs(&r);
                            n = compare(&r, code_of(GTEOP_MVMVA, sf, mx, v, cv, lm));
                            slow += n, fast += !n;
                        }
        }
    assert(slow > rounds && fast > rounds);
}

/* The CTC2 hook clears the known ranges of the register's group: byte 0
   for registers 0-7, 24, 25, 27 and 28, byte 1 for 8-23, none for 26 and
   29-31. */
static void check_ctc2_hook(void)
{
    for (int reg = 0; reg < 32; reg++) {
        int g0 = reg < 8 || reg == 24 || reg == 25 || reg == 27 || reg == 28;
        int g1 = reg >= 8 && reg < 24;

        rv32rec_gte_known = 0xffff;
        rv32rec_gte_ctc2(reg);
        assert(rv32rec_gte_known == (g0 ? 0xff00u : g1 ? 0x00ffu : 0xffffu));
    }
}

/* A PIE function clears the rows bit only in the task that runs generated
   code, on CPU0; in another task (its own PIE registers) or on CPU1 the
   known word stays. */
static void check_pie_used_task(void)
{
    static int emu, other;

    rv32rec_gte_task = &emu;
    rv32rec_gte_self = &other;
    rv32rec_gte_known = 0xffff;
    rv32rec_gte_pie_used();
    assert(rv32rec_gte_known == 0xffff);
    rv32rec_gte_self = &emu;
    rv32rec_gte_core = 1;
    rv32rec_gte_pie_used();
    assert(rv32rec_gte_known == 0xffff);
    rv32rec_gte_core = 0;
    rv32rec_gte_pie_used();
    assert(rv32rec_gte_known == (0xffff & ~RV32REC_GTE_Q));
    rv32rec_gte_task = rv32rec_gte_self = NULL;
    rv32rec_gte_forget();
}

int main(int argc, char **argv)
{
    unsigned rounds = argc > 1 ? strtoul(argv[1], NULL, 0) : 3000;

    check_selection();
    check_ctc2_hook();
    check_pie_used_task();
    check_limits();
    check_partial_known();
    check_ncc_ranges();
    check_random(rounds);
    printf("rv32rec gte: %u commands compared\n", compared);
    return 0;
}
