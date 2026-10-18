/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Compare tap windows with per-sample addressing, including wrapping and
   overlapping taps. Stereo sums and all sound RAM must match. */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define _IN_SPU
#include "stdafx.h"
#include "externals.h"
#include "registers.h"
#include "spu_config.h"
#include "spu.h"

#define ssat32_to_16(v) do { \
  if (v < -32768) v = -32768; \
  else if (v > 32767) v = 32767; \
 } while (0)

SPUInfo spu;
SPUConfig spu_config;

#include "reverb.c"

#define r_get(var) \
 ((int)(signed short)LE16TOH(spuMem[rvb2ram_offs(curr_addr, space, var)]))
#define r_set(var, iVal) \
 ssat32_to_16(iVal); \
 spuMem[rvb2ram_offs(curr_addr, space, var)] = HTOLE16(iVal)

/* MixREVERB() before the tap windows */
static void MixREVERB_ref(int *SSumLR, int *RVB, int ns_to, int curr_addr,
  int do_filter)
{
 unsigned short *spuMem = spu.spuMem;
 const REVERBInfo *rvb = spu.rvb;
 //sample_buf_rvb *sb = &spu.sb_rvb;
 int space = 0x40000 - rvb->StartAddr;
 int mlsame_m2o = rvb->mLSAME + space - 1;
 int mrsame_m2o = rvb->mRSAME + space - 1;
 int mldiff_m2o = rvb->mLDIFF + space - 1;
 int mrdiff_m2o = rvb->mRDIFF + space - 1;
 int vCOMB1 = rvb->vCOMB1 >> 1, vCOMB2 = rvb->vCOMB2 >> 1;
 int vCOMB3 = rvb->vCOMB3 >> 1, vCOMB4 = rvb->vCOMB4 >> 1;
 int vAPF1 = rvb->vAPF1 >> 1, vAPF2 = rvb->vAPF2 >> 1;
 int vLIN = rvb->vLIN >> 1, vRIN = rvb->vRIN >> 1;
 int vWALL = rvb->vWALL >> 1;
 int vIIR = rvb->vIIR;
 int ns;

#if defined(USE_ASYNC_SPU) || defined(WANT_THREAD_CODE)
 // this is reusing sb_thread[] due to complications with spu_c64x
 //sb = (sample_buf_rvb *)&spu.sb_thread[MAXCHAN];
#endif
 if (mlsame_m2o >= space) mlsame_m2o -= space;
 if (mrsame_m2o >= space) mrsame_m2o -= space;
 if (mldiff_m2o >= space) mldiff_m2o -= space;
 if (mrdiff_m2o >= space) mrdiff_m2o -= space;

 for (ns = 0; ns < ns_to * 2; )
  {
   int Lin = RVB[ns];
   int Rin = RVB[ns+1];
   int mlsame_m2 = r_get(mlsame_m2o) << (15-1);
   int mrsame_m2 = r_get(mrsame_m2o) << (15-1);
   int mldiff_m2 = r_get(mldiff_m2o) << (15-1);
   int mrdiff_m2 = r_get(mrdiff_m2o) << (15-1);
   int Lout, Rout, out0[2], out1[2];

   ssat32_to_16(Lin); Lin *= vLIN;
   ssat32_to_16(Rin); Rin *= vRIN;

   // from nocash psx-spx
   mlsame_m2 += ((Lin + r_get(rvb->dLSAME) * vWALL - mlsame_m2) >> 15) * vIIR;
   mrsame_m2 += ((Rin + r_get(rvb->dRSAME) * vWALL - mrsame_m2) >> 15) * vIIR;
   mldiff_m2 += ((Lin + r_get(rvb->dLDIFF) * vWALL - mldiff_m2) >> 15) * vIIR;
   mrdiff_m2 += ((Rin + r_get(rvb->dRDIFF) * vWALL - mrdiff_m2) >> 15) * vIIR;
   mlsame_m2 >>= (15-1); r_set(rvb->mLSAME, mlsame_m2);
   mrsame_m2 >>= (15-1); r_set(rvb->mRSAME, mrsame_m2);
   mldiff_m2 >>= (15-1); r_set(rvb->mLDIFF, mldiff_m2);
   mrdiff_m2 >>= (15-1); r_set(rvb->mRDIFF, mrdiff_m2);

   Lout = vCOMB1 * r_get(rvb->mLCOMB1) + vCOMB2 * r_get(rvb->mLCOMB2)
        + vCOMB3 * r_get(rvb->mLCOMB3) + vCOMB4 * r_get(rvb->mLCOMB4);
   Rout = vCOMB1 * r_get(rvb->mRCOMB1) + vCOMB2 * r_get(rvb->mRCOMB2)
        + vCOMB3 * r_get(rvb->mRCOMB3) + vCOMB4 * r_get(rvb->mRCOMB4);

   preload(SSumLR + ns + 64*2/4 - 4);

   Lout -= vAPF1 * r_get(rvb->mLAPF1_dAPF1); Lout >>= (15-1);
   Rout -= vAPF1 * r_get(rvb->mRAPF1_dAPF1); Rout >>= (15-1);
   r_set(rvb->mLAPF1, Lout);
   r_set(rvb->mRAPF1, Rout);
   Lout = Lout * vAPF1 + (r_get(rvb->mLAPF1_dAPF1) << (15-1));
   Rout = Rout * vAPF1 + (r_get(rvb->mRAPF1_dAPF1) << (15-1));

   preload(RVB + ns + 64*2/4 - 4);

   Lout -= vAPF2 * r_get(rvb->mLAPF2_dAPF2); Lout >>= (15-1);
   Rout -= vAPF2 * r_get(rvb->mRAPF2_dAPF2); Rout >>= (15-1);
   r_set(rvb->mLAPF2, Lout);
   r_set(rvb->mRAPF2, Rout);
   Lout = Lout * vAPF2 + (r_get(rvb->mLAPF2_dAPF2) << (15-1));
   Rout = Rout * vAPF2 + (r_get(rvb->mRAPF2_dAPF2) << (15-1));

   out0[0] = out1[0] = (Lout >> (15-1)) * rvb->VolLeft  >> 15;
   out0[1] = out1[1] = (Rout >> (15-1)) * rvb->VolRight >> 15;
   //if (do_filter)
   // reverb_interpolate(sb, curr_addr, out0, out1);

   SSumLR[ns++] += out0[0];
   SSumLR[ns++] += out0[1];
   SSumLR[ns++] += out1[0];
   SSumLR[ns++] += out1[1];

   curr_addr++;
   curr_addr = rvb_wrap(curr_addr, space);
  }
}

static uint32_t seed = 1;

static uint32_t next(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 1;
}

static int pick(int space)
{
    switch (next() % 8)
    {
    case 0: return 0;
    case 1: return space - 1;
    case 2: return next() % 64;
    case 3: return space - 1 - next() % 64;
    default: return next() % space;
    }
}

#define WORDS 0x40000
#define MAX_NS 1000

static unsigned short mem_a[WORDS], mem_b[WORDS];
static int sum_a[MAX_NS * 2 + 8], sum_b[MAX_NS * 2 + 8], rvb_in[MAX_NS * 2 + 8];

int main(void)
{
    static REVERBInfo info;
    unsigned calls = 0;

    spu.rvb = &info;
    for (unsigned trial = 0; trial < 400; trial++)
    {
        int start = (0x804 + next() % 0x3e000) & ~3;
        int space = 0x40000 - start;
        int *o[] = {&info.mLSAME, &info.mRSAME, &info.mLCOMB1, &info.mRCOMB1, &info.mLCOMB2,
            &info.mRCOMB2, &info.dLSAME, &info.dRSAME, &info.mLDIFF, &info.mRDIFF,
            &info.mLCOMB3, &info.mRCOMB3, &info.mLCOMB4, &info.mRCOMB4, &info.dLDIFF,
            &info.dRDIFF, &info.mLAPF1, &info.mRAPF1, &info.mLAPF2, &info.mRAPF2,
            &info.mLAPF1_dAPF1, &info.mRAPF1_dAPF1, &info.mLAPF2_dAPF2, &info.mRAPF2_dAPF2};
        int *v[] = {&info.vCOMB1, &info.vCOMB2, &info.vCOMB3, &info.vCOMB4, &info.vAPF1,
            &info.vAPF2, &info.vLIN, &info.vRIN, &info.vWALL, &info.vIIR, &info.VolLeft,
            &info.VolRight};

        info.StartAddr = start;
        for (unsigned k = 0; k < sizeof(o) / sizeof(o[0]); k++)
            *o[k] = pick(space);
        /* A read at the address written just before it */
        if (trial & 1)
            info.mLAPF1_dAPF1 = info.mLAPF1;
        for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++)
            *v[k] = (int)(short)next();
        for (unsigned i = 0; i < WORDS; i++)
            mem_a[i] = mem_b[i] = next();
        int curr = start + (int)(next() % space);
        if (trial % 4 == 1)
            curr = 0x40000 - 1 - (int)(next() % 40);
        /* Every tap already wrapped: only the current address ends a window */
        if (trial % 8 == 3)
        {
            curr = 0x40000 - 1 - (int)(next() % 40);
            for (unsigned k = 0; k < sizeof(o) / sizeof(o[0]); k++)
                *o[k] = space - 1 - (int)(next() % 64);
            info.mLAPF1_dAPF1 = info.mLAPF1;
        }
        /* Consecutive calls as do_samples makes them */
        for (unsigned call = 0; call < 6; call++)
        {
            int ns_to = 1 + next() % MAX_NS;

            for (int i = 0; i < ns_to * 2 + 8; i++)
            {
                sum_a[i] = sum_b[i] = (int)(next() % 200001) - 100000;
                rvb_in[i] = (int)(next() % 140001) - 70000;
            }
            spu.spuMem = mem_a;
            MixREVERB_ref(sum_a, rvb_in, ns_to, curr, 0);
            spu.spuMem = mem_b;
            MixREVERB(sum_b, rvb_in, ns_to, curr, 0);
            if (memcmp(sum_a, sum_b, sizeof(sum_a)) || memcmp(mem_a, mem_b, sizeof(mem_a)))
            {
                printf("FAIL trial %u call %u start %x curr %x ns_to %d\n", trial, call, start,
                        curr, ns_to);
                return 1;
            }
            calls++;
            curr += ns_to / 2;
            while (curr >= 0x40000)
                curr -= space;
        }
    }
    printf("PASS spu reverb (%u calls)\n", calls);
    return 0;
}
