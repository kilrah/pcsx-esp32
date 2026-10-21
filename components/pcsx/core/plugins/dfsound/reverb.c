/***************************************************************************
                          reverb.c  -  description
                             -------------------
    begin                : Wed May 15 2002
    copyright            : (C) 2002 by Pete Bernert
    email                : BlackDove@addcom.de

 Portions (C) Gražvydas "notaz" Ignotas, 2010-2011
 Portions (C) SPU2-X, gigaherz, Pcsx2 Development Team

 ***************************************************************************/
/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version. See also the license.txt file for *
 *   additional informations.                                              *
 *                                                                         *
 ***************************************************************************/

#include "stdafx.h"
#include "spu.h"
#include <assert.h>

#define _IN_REVERB

// will be included from spu.c
#ifdef _IN_SPU

////////////////////////////////////////////////////////////////////////
// START REVERB
////////////////////////////////////////////////////////////////////////

INLINE void StartREVERB(int ch)
{
 if(spu.s_chan[ch].bReverb && (spu.spuCtrl&0x80))      // reverb possible?
  {
   spu.s_chan[ch].bRVBActive=!!spu_config.iUseReverb;
  }
 else spu.s_chan[ch].bRVBActive=0;                     // else -> no reverb
}

////////////////////////////////////////////////////////////////////////

INLINE int rvb_wrap(int ofs, int space)
{
#if 0
 int mask = (0x3ffff - ofs) >> 31;
 ofs = ofs - (space & mask);
#else
 if (ofs >= 0x40000)
  ofs -= space;
#endif
 //assert(ofs >= 0x40000 - space);
 //assert(ofs < 0x40000);
 return ofs;
}

INLINE int rvb2ram_offs(int curr, int space, int ofs)
{
 ofs += curr;
 return rvb_wrap(ofs, space);
}

// get_buffer content helper: takes care about wraps
#define g_buffer(var) \
 ((int)(signed short)LE16TOH(spuMem[rvb2ram_offs(curr_addr, space, var)]))

// saturate iVal and store it as var
#define s_buffer_w(var, iVal) \
 ssat32_to_16(iVal); \
 spuMem[rvb2ram_offs(curr_addr, space, var)] = HTOLE16(iVal)

////////////////////////////////////////////////////////////////////////

#if 0
static void reverb_interpolate(sample_buf_rvb *sb, int curr_addr,
  int out0[2], int out1[2])
{
 int spos = (curr_addr - 3) & 3;
 int dpos = curr_addr & 3;
 int i;

 for (i = 0; i < 2; i++)
  sb->sample[i][dpos] = sb->sample[i][4 | dpos] = out0[i];

 // mednafen uses some 20 coefs here, we just reuse gauss [0] and [128]
 for (i = 0; i < 2; i++)
 {
  const int *s;
  s = &sb->sample[i][spos];
  out0[i] = (s[0] * 0x12c7 + s[1] * 0x59b3 + s[2] * 0x1307) >> 15;
  out1[i] = (s[0] * 0x019c + s[1] * 0x3def + s[2] * 0x3e4c + s[3] * 0x01a8) >> 15;
 }
}
#endif

// Buffer taps of MixREVERB, as offsets from the current address
enum {
 T_MLSAME_M2, T_MRSAME_M2, T_MLDIFF_M2, T_MRDIFF_M2,
 T_DLSAME, T_DRSAME, T_DLDIFF, T_DRDIFF,
 T_MLSAME, T_MRSAME, T_MLDIFF, T_MRDIFF,
 T_MLCOMB1, T_MLCOMB2, T_MLCOMB3, T_MLCOMB4,
 T_MRCOMB1, T_MRCOMB2, T_MRCOMB3, T_MRCOMB4,
 T_MLAPF1_D, T_MRAPF1_D, T_MLAPF1, T_MRAPF1,
 T_MLAPF2_D, T_MRAPF2_D, T_MLAPF2, T_MRAPF2,
 RVB_TAPS
};

// Tap t at sample i of a window; see MixREVERB
#define t_get(t) ((int)(signed short)LE16TOH(tap[t][i]))
#define t_set(t, iVal) \
 ssat32_to_16(iVal); \
 tap[t][i] = HTOLE16(iVal)

// The M2 taps of rvb_sample: in the fast form one below the M taps
#define t_get_m2(t, fast) \
 ((fast) ? (int)(signed short)LE16TOH(tap[(t) + T_MLSAME - T_MLSAME_M2][i - 1]) \
  : t_get(t))

// The fast form applies when each M2 tap sits right below its M tap and no
// APF write hits an APF_D tap in this window: it then reads the same values.
static int rvb_fast(unsigned short *const *tap)
{
 int t;

 for (t = 0; t < 4; t++)
  if (tap[T_MLSAME_M2 + t] != tap[T_MLSAME + t] - 1)
   return 0;
 for (t = T_MLAPF1_D; t <= T_MLAPF2_D; t += T_MLAPF2_D - T_MLAPF1_D)
  if (tap[t + 2] == tap[t] || tap[t + 2] == tap[t + 1]
      || tap[t + 3] == tap[t] || tap[t + 3] == tap[t + 1])
   return 0;
 return 1;
}

// One sample at i; fast: the M2 taps through the M taps, APF_D taps read once
#define rvb_sample(fast) \
 do { \
     int Lin = RVB[ns]; \
     int Rin = RVB[ns+1]; \
     int mlsame_m2 = t_get_m2(T_MLSAME_M2, fast) << (15-1); \
     int mrsame_m2 = t_get_m2(T_MRSAME_M2, fast) << (15-1); \
     int mldiff_m2 = t_get_m2(T_MLDIFF_M2, fast) << (15-1); \
     int mrdiff_m2 = t_get_m2(T_MRDIFF_M2, fast) << (15-1); \
     int Lout, Rout, Lapf, Rapf, out0[2], out1[2]; \
 \
     ssat32_to_16(Lin); Lin *= vLIN; \
     ssat32_to_16(Rin); Rin *= vRIN; \
 \
     /* from nocash psx-spx */ \
     mlsame_m2 += ((Lin + t_get(T_DLSAME) * vWALL - mlsame_m2) >> 15) * vIIR; \
     mrsame_m2 += ((Rin + t_get(T_DRSAME) * vWALL - mrsame_m2) >> 15) * vIIR; \
     mldiff_m2 += ((Lin + t_get(T_DLDIFF) * vWALL - mldiff_m2) >> 15) * vIIR; \
     mrdiff_m2 += ((Rin + t_get(T_DRDIFF) * vWALL - mrdiff_m2) >> 15) * vIIR; \
     mlsame_m2 >>= (15-1); t_set(T_MLSAME, mlsame_m2); \
     mrsame_m2 >>= (15-1); t_set(T_MRSAME, mrsame_m2); \
     mldiff_m2 >>= (15-1); t_set(T_MLDIFF, mldiff_m2); \
     mrdiff_m2 >>= (15-1); t_set(T_MRDIFF, mrdiff_m2); \
 \
     Lout = vCOMB1 * t_get(T_MLCOMB1) + vCOMB2 * t_get(T_MLCOMB2) \
          + vCOMB3 * t_get(T_MLCOMB3) + vCOMB4 * t_get(T_MLCOMB4); \
     Rout = vCOMB1 * t_get(T_MRCOMB1) + vCOMB2 * t_get(T_MRCOMB2) \
          + vCOMB3 * t_get(T_MRCOMB3) + vCOMB4 * t_get(T_MRCOMB4); \
 \
     preload(SSumLR + ns + 64*2/4 - 4); \
 \
     Lapf = t_get(T_MLAPF1_D); Rapf = t_get(T_MRAPF1_D); \
     Lout -= vAPF1 * Lapf; Lout >>= (15-1); \
     Rout -= vAPF1 * Rapf; Rout >>= (15-1); \
     t_set(T_MLAPF1, Lout); \
     t_set(T_MRAPF1, Rout); \
     if (!(fast)) { Lapf = t_get(T_MLAPF1_D); Rapf = t_get(T_MRAPF1_D); } \
     Lout = Lout * vAPF1 + (Lapf << (15-1)); \
     Rout = Rout * vAPF1 + (Rapf << (15-1)); \
 \
     preload(RVB + ns + 64*2/4 - 4); \
 \
     Lapf = t_get(T_MLAPF2_D); Rapf = t_get(T_MRAPF2_D); \
     Lout -= vAPF2 * Lapf; Lout >>= (15-1); \
     Rout -= vAPF2 * Rapf; Rout >>= (15-1); \
     t_set(T_MLAPF2, Lout); \
     t_set(T_MRAPF2, Rout); \
     if (!(fast)) { Lapf = t_get(T_MLAPF2_D); Rapf = t_get(T_MRAPF2_D); } \
     Lout = Lout * vAPF2 + (Lapf << (15-1)); \
     Rout = Rout * vAPF2 + (Rapf << (15-1)); \
 \
     out0[0] = out1[0] = (Lout >> (15-1)) * rvb->VolLeft  >> 15; \
     out0[1] = out1[1] = (Rout >> (15-1)) * rvb->VolRight >> 15; \
     /*if (do_filter) \
      reverb_interpolate(sb, curr_addr, out0, out1);*/ \
 \
     SSumLR[ns++] += out0[0]; \
     SSumLR[ns++] += out0[1]; \
     SSumLR[ns++] += out1[0]; \
     SSumLR[ns++] += out1[1]; \
 } while (0)

static void MixREVERB(int *SSumLR, int *RVB, int ns_to, int curr_addr,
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
 int offs[RVB_TAPS];
 unsigned short *tap[RVB_TAPS];
 int ns, i, n, t;

#if defined(USE_ASYNC_SPU) || defined(WANT_THREAD_CODE)
 // this is reusing sb_thread[] due to complications with spu_c64x
 //sb = (sample_buf_rvb *)&spu.sb_thread[MAXCHAN];
#endif
 if (mlsame_m2o >= space) mlsame_m2o -= space;
 if (mrsame_m2o >= space) mrsame_m2o -= space;
 if (mldiff_m2o >= space) mldiff_m2o -= space;
 if (mrdiff_m2o >= space) mrdiff_m2o -= space;

 offs[T_MLSAME_M2] = mlsame_m2o; offs[T_MRSAME_M2] = mrsame_m2o;
 offs[T_MLDIFF_M2] = mldiff_m2o; offs[T_MRDIFF_M2] = mrdiff_m2o;
 offs[T_DLSAME] = rvb->dLSAME; offs[T_DRSAME] = rvb->dRSAME;
 offs[T_DLDIFF] = rvb->dLDIFF; offs[T_DRDIFF] = rvb->dRDIFF;
 offs[T_MLSAME] = rvb->mLSAME; offs[T_MRSAME] = rvb->mRSAME;
 offs[T_MLDIFF] = rvb->mLDIFF; offs[T_MRDIFF] = rvb->mRDIFF;
 offs[T_MLCOMB1] = rvb->mLCOMB1; offs[T_MLCOMB2] = rvb->mLCOMB2;
 offs[T_MLCOMB3] = rvb->mLCOMB3; offs[T_MLCOMB4] = rvb->mLCOMB4;
 offs[T_MRCOMB1] = rvb->mRCOMB1; offs[T_MRCOMB2] = rvb->mRCOMB2;
 offs[T_MRCOMB3] = rvb->mRCOMB3; offs[T_MRCOMB4] = rvb->mRCOMB4;
 offs[T_MLAPF1_D] = rvb->mLAPF1_dAPF1; offs[T_MRAPF1_D] = rvb->mRAPF1_dAPF1;
 offs[T_MLAPF1] = rvb->mLAPF1; offs[T_MRAPF1] = rvb->mRAPF1;
 offs[T_MLAPF2_D] = rvb->mLAPF2_dAPF2; offs[T_MRAPF2_D] = rvb->mRAPF2_dAPF2;
 offs[T_MLAPF2] = rvb->mLAPF2; offs[T_MRAPF2] = rvb->mRAPF2;

 for (ns = 0; ns < ns_to * 2; )
  {
   // End the window before any tap or the current address wraps.
   n = 0x40000 - curr_addr;
   if (n > (ns_to * 2 - ns + 3) / 4)
    n = (ns_to * 2 - ns + 3) / 4;
   for (t = 0; t < RVB_TAPS; t++)
    {
     int a = curr_addr + offs[t];

     if (a >= 0x40000)
      a -= space;
     else if (0x40000 - a < n)
      n = 0x40000 - a;
     tap[t] = spuMem + a;
    }

   if (rvb_fast(tap))
    for (i = 0; i < n; i++)
     rvb_sample(1);
   else
    for (i = 0; i < n; i++)
     rvb_sample(0);

   curr_addr += n;
   curr_addr = rvb_wrap(curr_addr, space);
  }
}

#undef t_get
#undef t_set
#undef t_get_m2
#undef rvb_sample

static void MixREVERB_off(int *SSumLR, int ns_to, int curr_addr)
{
 const REVERBInfo *rvb = spu.rvb;
 unsigned short *spuMem = spu.spuMem;
 int space = 0x40000 - rvb->StartAddr;
 int vAPF1 = rvb->vAPF1 >> 1, vAPF2 = rvb->vAPF2 >> 1;
 int Lout, Rout, ns;

 if (vAPF1 || vAPF2)
 {
  for (ns = 0; ns < ns_to * 2; )
  {
   int lapf1 = g_buffer(rvb->mLAPF1_dAPF1);
   int rapf1 = g_buffer(rvb->mRAPF1_dAPF1);
   int lapf2 = g_buffer(rvb->mLAPF2_dAPF2);
   int rapf2 = g_buffer(rvb->mRAPF2_dAPF2);
   preload(SSumLR + ns + 64*2/4 - 4);

   Lout = Rout = 0; // but should be COMB?

   Lout -= vAPF1 * lapf1; Lout >>= (15-1);
   Rout -= vAPF1 * rapf1; Rout >>= (15-1);
   Lout = Lout * vAPF1 + (lapf1 << (15-1));
   Rout = Rout * vAPF1 + (rapf1 << (15-1));

   Lout -= vAPF2 * lapf2; Lout >>= (15-1);
   Rout -= vAPF2 * rapf2; Rout >>= (15-1);
   Lout = Lout * vAPF2 + (lapf2 << (15-1));
   Rout = Rout * vAPF2 + (rapf2 << (15-1));

   Lout = (Lout >> (15-1)) * rvb->VolLeft  >> 15;
   Rout = (Rout >> (15-1)) * rvb->VolRight >> 15;

   SSumLR[ns++] += Lout;
   SSumLR[ns++] += Rout;
   SSumLR[ns++] += Lout;
   SSumLR[ns++] += Rout;

   curr_addr++;
   if (curr_addr >= 0x40000) curr_addr = rvb->StartAddr;
  }
 }
 else
 {
  for (ns = 0; ns < ns_to * 2; )
  {
   preload(SSumLR + ns + 64*2/4 - 4);

   Lout = g_buffer(rvb->mLAPF2_dAPF2);
   Rout = g_buffer(rvb->mRAPF2_dAPF2);

   Lout = (Lout * rvb->VolLeft)  >> 15;
   Rout = (Rout * rvb->VolRight) >> 15;

   SSumLR[ns++] += Lout;
   SSumLR[ns++] += Rout;
   SSumLR[ns++] += Lout;
   SSumLR[ns++] += Rout;

   curr_addr++;
   if (curr_addr >= 0x40000) curr_addr = rvb->StartAddr;
  }
 }
}

static void REVERBPrep(void)
{
 REVERBInfo *rvb = spu.rvb;
 int space, t;

 t = regAreaGet(H_SPUReverbAddr);
 if (t == 0xFFFF || t <= 0x200)
  spu.rvb->StartAddr = spu.rvb->CurrAddr = 0;
 else if (spu.rvb->StartAddr != (t << 2))
  spu.rvb->StartAddr = spu.rvb->CurrAddr = t << 2;

 space = 0x40000 - rvb->StartAddr;

 #define prep_offs(v, r) \
   t = spu.regArea[(0x1c0 + r) >> 1] * 4; \
   while (t >= space) \
     t -= space; \
   rvb->v = t
 #define prep_offs2(d, r1, r2) \
   t = spu.regArea[(0x1c0 + r1) >> 1] * 4; \
   t -= spu.regArea[(0x1c0 + r2) >> 1] * 4; \
   while (t < 0) \
     t += space; \
   while (t >= space) \
     t -= space; \
   rvb->d = t

 prep_offs(mLSAME,  0x14);
 prep_offs(mRSAME,  0x16);
 prep_offs(mLCOMB1, 0x18);
 prep_offs(mRCOMB1, 0x1a);
 prep_offs(mLCOMB2, 0x1c);
 prep_offs(mRCOMB2, 0x1e);
 prep_offs(dLSAME,  0x20);
 prep_offs(dRSAME,  0x22);
 prep_offs(mLDIFF,  0x24);
 prep_offs(mRDIFF,  0x26);
 prep_offs(mLCOMB3, 0x28);
 prep_offs(mRCOMB3, 0x2a);
 prep_offs(mLCOMB4, 0x2c);
 prep_offs(mRCOMB4, 0x2e);
 prep_offs(dLDIFF,  0x30);
 prep_offs(dRDIFF,  0x32);
 prep_offs(mLAPF1,  0x34);
 prep_offs(mRAPF1,  0x36);
 prep_offs(mLAPF2,  0x38);
 prep_offs(mRAPF2,  0x3a);
 prep_offs2(mLAPF1_dAPF1, 0x34, 0);
 prep_offs2(mRAPF1_dAPF1, 0x36, 0);
 prep_offs2(mLAPF2_dAPF2, 0x38, 2);
 prep_offs2(mRAPF2_dAPF2, 0x3a, 2);

#undef prep_offs
#undef prep_offs2
 rvb->dirty = 0;
}

INLINE void REVERBDo(int *SSumLR, int *RVB, int ns_to, int curr_addr)
{
 if (spu.spuCtrl & 0x80)                               // -> reverb on? oki
 {
  MixREVERB(SSumLR, RVB, ns_to, curr_addr, 0); //spu.interpolation > 1);
 }
 else if (spu.rvb->VolLeft || spu.rvb->VolRight)
 {
  MixREVERB_off(SSumLR, ns_to, curr_addr);
 }
}

////////////////////////////////////////////////////////////////////////

#endif

// vim:shiftwidth=1:expandtab
