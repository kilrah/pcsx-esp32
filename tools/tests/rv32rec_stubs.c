/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdlib.h>

#include "r3000a.h"
#include "psxmem.h"
#include "psxhle.h"
#include "gte.h"
#include "misc.h"
#include "sio.h"
#include "ppf.h"
#include "cdrom-async.h"
#include "cdrom.h"
#include "mdec.h"
#include "psxcounters.h"
#include "psxdma.h"
#include "spu.h"
#include "new_dynarec/new_dynarec.h"

PcsxConfig Config;
R3000Acpu *psxCpu;
char CdromId[10];
unsigned char McdDisable[2];
unsigned char *sbi_sectors;
int sbi_len;
/* HLE ops call the test hook. */
void (*test_hle)(void);
static void hle_hook(void)
{
    if (!test_hle)
        abort();
    test_hle();
}
void (* const psxHLEt[hleop_count_])() = { [0 ... hleop_count_ - 1] = hle_hook };
struct PcsxSaveFuncs SaveFuncs;
#ifdef DRC_DISABLE
psxRegisters psxRegs;
Rcnt rcnts[4];
struct ndrc_globals ndrc_g;
#endif

/* Unexpected peripheral calls fail; each test supplies its event and read hooks. */
void SysPrintf(const char *fmt, ...) {}
/* Tests that run COP2 code link the real GTE instead. */
#ifndef RV32REC_TEST_GTE
u32 MFC2(psxCP2Regs *regs, int reg) { abort(); }
void MTC2(psxCP2Regs *regs, u32 value, int reg) { abort(); }
void CTC2(psxCP2Regs *regs, u32 value, int reg) { abort(); }
void gteCheckStall(u32 op) { abort(); }
void gteDispatch(psxCP2Regs *regs, u32 code) { abort(); }
gte_handler *gteGetHandler(u32 code) { abort(); }
const unsigned char gte_cycletab[64];
/* Weak: some tests link gte_divider.c */
__attribute__((weak)) const unsigned char gte_divider_tab[257];
#endif
void (*test_mem_isolate)(int enable);
void psxMemOnIsolate(int enable)
{
    if (!test_mem_isolate)
        abort();
    test_mem_isolate(enable);
}
int padToggleAnalog(unsigned int index) { abort(); }
int cdra_readSub(const unsigned char *time, void *buffer) { abort(); }

void cdrInterrupt(void) { abort(); }
void cdrPlayReadInterrupt(void) { abort(); }
void cdrDmaInterrupt(void) { abort(); }
void cdrLidSeekInterrupt(void) { abort(); }
void gpuInterrupt(void) { abort(); }
void mdec1Interrupt(void) { abort(); }
void spuInterrupt(void) { abort(); }
void mdec0Interrupt(void) { abort(); }
/* Set by tests that start DMA6 and let its event run */
int test_otc_ok;
void gpuotcInterrupt(void) { if (!test_otc_ok) abort(); }
void irq10Interrupt(void) { abort(); }
void spuUpdate(void) { abort(); }
void spuDelayedIrq(void) { abort(); }
/* The root counter update: a test model when set */
void (*test_rcnt)(void);
void psxRcntUpdate(void)
{
    if (!test_rcnt)
        abort();
    test_rcnt();
}
