/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "r3000a.h"
#include "psxmem.h"
#include "database.h"
#include "misc.h"

void psxException(u32 code, enum R3000Abdt bdt, psxCP0Regs *cp0) { abort(); }
void psxBranchTest(psxRegisters *regs) { abort(); }
void psxBiosJumpTest(psxRegisters *regs) { abort(); }
int psxBiosSoftcallEnded(void) { abort(); }
u8 psxMemRead8(psxRegisters *regs, u32 addr) { abort(); }
u16 psxMemRead16(psxRegisters *regs, u32 addr) { abort(); }
u32 psxMemRead32(psxRegisters *regs, u32 addr) { abort(); }
void psxMemWrite8(psxRegisters *regs, u32 addr, u32 value) { abort(); }
void psxMemWrite16(psxRegisters *regs, u32 addr, u32 value) { abort(); }
void psxMemWrite32(psxRegisters *regs, u32 addr, u32 value) { abort(); }
int rv32rec_exec_publish(void *code, size_t size) { abort(); }

static void check_cache(int cached)
{
    const u32 pc = 0x80000000;
    uintptr_t lut[1 << (32 - PSXM_SHIFT)];
    u32 ram[4] = { SWAP32(0x24020001), 0, 0, 0 };

    memset(lut, 0xff, sizeof(lut));
    lut[pc >> PSXM_SHIFT] = (uintptr_t)ram - pc;
    psxCpu->Notify(R3000ACPU_NOTIFY_CACHE_ISOLATED, NULL);
    assert(psxRegs.ptrs.intFetch(&psxRegs, lut, pc) == 0x24020001);
    ram[0] = SWAP32(0x24020002);
    assert(psxRegs.ptrs.intFetch(&psxRegs, lut, pc) ==
        (cached ? 0x24020001 : 0x24020002));

    psxCpu->Notify(R3000ACPU_NOTIFY_CACHE_ISOLATED, NULL);
    assert(psxRegs.ptrs.intFetch(&psxRegs, lut, pc) == 0x24020002);
}

static void check_timing(const char *id, int override)
{
    strcpy(CdromId, id);
    Config.cycle_multiplier = CYCLE_MULT_DEFAULT;
    Apply_Hacks_Cdrom();
    psxCpu->ApplyConfig();
    assert(Config.cycle_multiplier_override == override);
    assert(psxRegs.subCycleStep ==
        (u32)(0x10000 * (override ? override : CYCLE_MULT_DEFAULT) / 100));

    Config.cycle_multiplier = 100;
    psxCpu->ApplyConfig();
    assert(psxRegs.subCycleStep == 0x10000);
}

int main(void)
{
    int precise, cached = 1;

#ifdef DRC_DISABLE
    psxCpu = &psxInt;
#else
    psxCpu = &psxRec;
#ifndef RV32REC_INTERPRETER
    /* Mixed execution must not use the interpreter's private cache. */
    cached = 0;
#endif
#endif
    Config.cycle_multiplier = CYCLE_MULT_DEFAULT;
    Config.icache_emulation = 1;
    assert(psxCpu->Init() == 0);
    check_cache(cached);

    for (precise = 0; precise <= 1; precise++) {
        Config.PreciseExceptions = precise;
        Config.icache_emulation = 0;
        psxCpu->ApplyConfig();
        check_cache(0);
        Config.icache_emulation = 1;
        psxCpu->ApplyConfig();
        check_cache(cached);
    }

    check_timing("SLUS01042", 125); /* Parasite Eve II */
    check_timing("SLUS00165", 0);   /* Psychic Detective */
    check_timing("SLUS00726", 170); /* Brave Fencer Musashi */
    check_timing("SLUS01111", 0);   /* Mr. Driller */
    psxCpu->Shutdown();
    return 0;
}
