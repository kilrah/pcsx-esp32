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
void (* const psxHLEt[hleop_count_])();
struct PcsxSaveFuncs SaveFuncs;
#ifdef DRC_DISABLE
psxRegisters psxRegs;
struct ndrc_globals ndrc_g;
#endif

/* Unexpected peripheral calls fail; each test supplies its event and read hooks. */
void SysPrintf(const char *fmt, ...) {}
u32 MFC2(psxCP2Regs *regs, int reg) { abort(); }
void MTC2(psxCP2Regs *regs, u32 value, int reg) { abort(); }
void CTC2(psxCP2Regs *regs, u32 value, int reg) { abort(); }
void gteCheckStall(u32 op) { abort(); }
void gteDispatch(psxCP2Regs *regs, u32 code) { abort(); }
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
void gpuotcInterrupt(void) { abort(); }
void irq10Interrupt(void) { abort(); }
void spuUpdate(void) { abort(); }
void spuDelayedIrq(void) { abort(); }
void psxRcntUpdate(void) { abort(); }
