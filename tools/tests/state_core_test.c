/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Rejected states in the core's LoadState() and retro_unserialize(), taken from
   the core sources by test_state_core.py: registers, memory and config stay. */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cdrom.h"
#include "gpu.h"
#include "mdec.h"
#include "misc.h"
#include "psxbios.h"
#include "psxevents.h"

#define REV "test"
#define LogErr(...) ((void)0)

PcsxConfig Config;
psxRegisters psxRegs;
R3000Acpu *psxCpu;
int CdromFrontendId;
unsigned frame_counter;
static unsigned save_counter;
GPUfreeze GPU_freeze;
GPUreadStatus GPU_readStatus;
SPUfreeze SPU_freeze;
static unsigned disk_current_index = 3;

static bool disk_set_image_index(unsigned index) { (void)index; abort(); }
void SysPrintf(const char *fmt, ...) { (void)fmt; }
void psxBiosInit(void) { abort(); }
void psxBiosResetTables(void) { abort(); }
void psxBiosSetupStdio(void) { abort(); }
void psxBiosFreeze(int mode) { (void)mode; abort(); }
void psxBiosCheckExe(u32 a, u32 n, int state) { (void)a; (void)n; (void)state; abort(); }
void psxMemOnIsolate(int enable) { (void)enable; abort(); }
void ndrc_freeze(void *f, int mode) { (void)f; (void)mode; abort(); }
void events_restore(void) { abort(); }

#define FREEZE(name) int name(void *f, int mode) { (void)f; (void)mode; abort(); }
FREEZE(sioFreeze)
FREEZE(cdrFreeze)
FREEZE(psxHwFreeze)
FREEZE(psxRcntFreeze)
FREEZE(mdecFreeze)
FREEZE(padFreeze)

static unsigned malloc_calls;
static bool fail_open;

static void *test_malloc(size_t size)
{
    malloc_calls++;
    return fail_open ? NULL : malloc(size);
}

#define malloc test_malloc
#include "core_state.inc"
#undef malloc

static unsigned char state[0x440000], ram[0x200000], rom[0x80000], hw[0x10000];
static unsigned char ram_copy[sizeof(ram)], rom_copy[sizeof(rom)], hw_copy[sizeof(hw)];

int main(void)
{
    static const char *const cases[] = {"bad header", "bad version", "RASTATE, bad header",
        "RASTATE, bad version", "stream allocation failed"};

    for (unsigned k = 0; k < 5; k++)
    {
        unsigned offset = k == 2 || k == 3 ? 16 : 0;

        memset(state, 0, sizeof(state));
        if (offset)
            memcpy(state, "RASTATE", 7);
        memcpy(state + offset, PcsxHeader, 32);
        memcpy(state + offset + 32, &SaveVersion, 4);
        if (k == 0 || k == 2)
            state[offset] = 'X';
        if (k == 1 || k == 3)
            state[offset + 32] ^= 1;
        fail_open = k == 4;
        malloc_calls = 0;

        memset(&psxRegs, 0, sizeof(psxRegs));
        memset(&Config, 0, sizeof(Config));
        memset(ram, 0x34, sizeof(ram));
        memset(rom, 0x56, sizeof(rom));
        memset(hw, 0x78, sizeof(hw));
        /* psxHwReset() leaves the misc save area at 0xff. */
        memset(hw + 0xf000, 0xff, sizeof(struct misc_save_data));
        psxRegs.ptrs.psxM = ram;
        psxRegs.ptrs.psxR = rom;
        psxRegs.ptrs.psxH = hw;
        psxRegs.pc = 0x80012340;
        psxRegs.cycle = 0x23456789;
        psxRegs.dloadReg[0] = 8;
        psxRegs.dloadVal[0] = 0xabcdef;
        psxRegs.dloadReg[1] = 9;
        psxRegs.dloadVal[1] = 0x123456;
        Config.HLE = 1;
        CdromFrontendId = 3;
        psxRegisters regs = psxRegs;
        PcsxConfig config = Config;
        memcpy(ram_copy, ram, sizeof(ram));
        memcpy(rom_copy, rom, sizeof(rom));
        memcpy(hw_copy, hw, sizeof(hw));

        assert(!retro_unserialize(state, sizeof(state)));
        assert(malloc_calls == 1);
        assert(!memcmp(&regs, &psxRegs, sizeof(regs)));
        assert(!memcmp(&config, &Config, sizeof(config)));
        assert(!memcmp(ram_copy, ram, sizeof(ram)) && !memcmp(rom_copy, rom, sizeof(rom))
                && !memcmp(hw_copy, hw, sizeof(hw)));
        assert(CdromFrontendId == -1 && disk_current_index == 3);
        printf("PASS %s: registers, memory and config unchanged\n", cases[k]);
    }
    return 0;
}
