/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_core_time.h"
#include "pcsx_profile.h"

#include <stdint.h>
#include <string.h>

#include "esp_clk_tree.h"
#include "esp_cpu.h"
#include "plugin_lib.h"
#include "sdkconfig.h"

#if CONFIG_PCSX_PROFILE_SPLIT

/* Splits core time into units. Plugin calls are hooked through the core's
   function pointers; other units use linker wrapping. Nested calls are
   charged to the innermost unit.
   All timed calls must run on one frontend task pinned to one core. */

struct psxCP2Regs;
struct psxRegisters;
struct xa_decode;

enum unit
{
    UNIT_GTE,
    UNIT_GPU,
    UNIT_SPU,
    UNIT_MDEC,
    UNIT_CD,
    UNIT_VOUT,
    UNIT_HW,
    UNIT_RCNT,
    UNITS
};

static const enum pcsx_profile_phase phases[UNITS] = {
    PCSX_PROFILE_GTE, PCSX_PROFILE_GPU, PCSX_PROFILE_SPU,
    PCSX_PROFILE_MDEC, PCSX_PROFILE_CD, PCSX_PROFILE_VOUT,
    PCSX_PROFILE_HW, PCSX_PROFILE_RCNT
};

static uint32_t cycles[UNITS], mark, cycles_per_us;
/* Board I/O inside a unit, reported separately as I/O. */
static uint64_t io_us[UNITS];
static uint8_t stack[8];
static unsigned depth;

static inline void enter(enum unit unit)
{
    uint32_t now = esp_cpu_get_cycle_count();
    if (depth)
        cycles[stack[depth - 1]] += now - mark;
    stack[depth++] = unit;
    mark = now;
}

static inline void leave(void)
{
    uint32_t now = esp_cpu_get_cycle_count();
    cycles[stack[--depth]] += now - mark;
    mark = now;
}

#define timed(unit, name, args, pargs) \
extern void (*name) args; \
static void (*o_##name) args; \
static void w_##name args \
{ \
    enter(unit); \
    o_##name pargs; \
    leave(); \
}

#define timed_ret(unit, retn, name, args, pargs) \
extern retn (*name) args; \
static retn (*o_##name) args; \
static retn w_##name args \
{ \
    enter(unit); \
    retn ret = o_##name pargs; \
    leave(); \
    return ret; \
}

#define wrapped(unit, name, args, pargs) \
void __real_##name args; \
void __wrap_##name args; \
void __wrap_##name args \
{ \
    enter(unit); \
    __real_##name pargs; \
    leave(); \
}

#define wrapped_ret(unit, retn, name, args, pargs) \
retn __real_##name args; \
retn __wrap_##name args; \
retn __wrap_##name args \
{ \
    enter(unit); \
    retn ret = __real_##name pargs; \
    leave(); \
    return ret; \
}

timed(UNIT_GPU, GPU_writeStatus, (uint32_t a0), (a0))
timed(UNIT_GPU, GPU_writeData, (uint32_t a0), (a0))
timed(UNIT_GPU, GPU_writeDataMem, (uint32_t *a0, int a1), (a0, a1))
timed_ret(UNIT_GPU, uint32_t, GPU_readStatus, (void), ())
timed_ret(UNIT_GPU, uint32_t, GPU_readData, (void), ())
timed(UNIT_GPU, GPU_readDataMem, (uint32_t *a0, int a1), (a0, a1))
timed_ret(UNIT_GPU, long, GPU_dmaChain, (uint32_t *a0, uint32_t a1, uint32_t *a2, int32_t *a3),
        (a0, a1, a2, a3))
/* vBlank can flush pending rendering commands. */
timed(UNIT_GPU, GPU_vBlank, (int a0, int a1), (a0, a1))

timed(UNIT_SPU, SPU_writeRegister, (unsigned long a0, unsigned short a1, unsigned int a2),
        (a0, a1, a2))
timed_ret(UNIT_SPU, unsigned short, SPU_readRegister, (unsigned long a0, unsigned int a1), (a0, a1))
timed(UNIT_SPU, SPU_writeDMAMem, (unsigned short *a0, int a1, unsigned int a2), (a0, a1, a2))
timed(UNIT_SPU, SPU_readDMAMem, (unsigned short *a0, int a1, unsigned int a2), (a0, a1, a2))
timed(UNIT_SPU, SPU_playADPCMchannel, (struct xa_decode *a0, unsigned int a1, int a2),
        (a0, a1, a2))
timed(UNIT_SPU, SPU_async, (unsigned int a0, unsigned int a1), (a0, a1))
timed_ret(UNIT_SPU, int, SPU_playCDDAchannel, (short *a0, int a1, unsigned int a2, int a3),
        (a0, a1, a2, a3))

static void (*o_vout_set_mode)(int, int, int, int, int);
static void (*o_vout_flip)(const void *, int, int, int, int, int, int, int);

static void w_vout_set_mode(int w, int h, int raw_w, int raw_h, int bpp)
{
    uint64_t io = pcsx_profile_io_time();
    enter(UNIT_VOUT);
    o_vout_set_mode(w, h, raw_w, raw_h, bpp);
    leave();
    io_us[UNIT_VOUT] += pcsx_profile_io_time() - io;
}

static void w_vout_flip(const void *vram, int offset, int bgr24,
        int x, int y, int w, int h, int dims_changed)
{
    enter(UNIT_VOUT);
    o_vout_flip(vram, offset, bgr24, x, y, w, h, dims_changed);
    leave();
}

/* Disc reads may wait for the host. */
#define wrapped_disc(name, args, pargs) \
int __real_##name args; \
int __wrap_##name args; \
int __wrap_##name args \
{ \
    uint64_t io = pcsx_profile_io_time(); \
    enter(UNIT_CD); \
    int ret = __real_##name pargs; \
    leave(); \
    io_us[UNIT_CD] += pcsx_profile_io_time() - io; \
    return ret; \
}

/* Hardware registers, without the units they reach. */
wrapped_ret(UNIT_HW, uint8_t, psxHwRead8, (struct psxRegisters *a0, uint32_t a1), (a0, a1))
wrapped_ret(UNIT_HW, uint16_t, psxHwRead16, (struct psxRegisters *a0, uint32_t a1), (a0, a1))
wrapped_ret(UNIT_HW, uint32_t, psxHwRead32, (struct psxRegisters *a0, uint32_t a1), (a0, a1))
wrapped(UNIT_HW, psxHwWrite8, (struct psxRegisters *a0, uint32_t a1, uint32_t a2), (a0, a1, a2))
wrapped(UNIT_HW, psxHwWrite16, (struct psxRegisters *a0, uint32_t a1, uint32_t a2), (a0, a1, a2))
wrapped(UNIT_HW, psxHwWrite32, (struct psxRegisters *a0, uint32_t a1, uint32_t a2), (a0, a1, a2))
/* Root counters and video timing, without vBlank. */
wrapped(UNIT_RCNT, psxRcntUpdate, (void), ())
wrapped(UNIT_GTE, gteDispatch, (struct psxCP2Regs *a0, uint32_t a1), (a0, a1))
wrapped(UNIT_MDEC, psxDma0, (uint32_t a0, uint32_t a1, uint32_t a2), (a0, a1, a2))
wrapped(UNIT_MDEC, psxDma1, (uint32_t a0, uint32_t a1, uint32_t a2), (a0, a1, a2))
wrapped(UNIT_MDEC, mdec0Interrupt, (void), ())
wrapped(UNIT_MDEC, mdec1Interrupt, (void), ())
wrapped_disc(cdra_readTrack, (const unsigned char *a0), (a0))
wrapped_disc(cdra_readCDDA, (const unsigned char *a0, void *a1), (a0, a1))
wrapped_disc(cdra_readSub, (const unsigned char *a0, void *a1), (a0, a1))
wrapped_ret(UNIT_CD, int32_t, xa_decode_sector, (struct xa_decode *a0, const unsigned char *a1, int a2),
        (a0, a1, a2))

#define hook(name) \
    if (name != w_##name) \
    { \
        o_##name = name; \
        name = w_##name; \
    }

void pcsx_core_time_hook(void)
{
    uint32_t hz = 0;
    esp_clk_tree_src_get_freq_hz(SOC_MOD_CLK_CPU, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &hz);
    cycles_per_us = hz / 1000000;

    hook(GPU_writeStatus);
    hook(GPU_writeData);
    hook(GPU_writeDataMem);
    hook(GPU_readStatus);
    hook(GPU_readData);
    hook(GPU_readDataMem);
    hook(GPU_dmaChain);
    hook(GPU_vBlank);
    hook(SPU_writeRegister);
    hook(SPU_readRegister);
    hook(SPU_writeDMAMem);
    hook(SPU_readDMAMem);
    hook(SPU_playADPCMchannel);
    hook(SPU_async);
    hook(SPU_playCDDAchannel);

    /* gpulib retains a pointer to this callback table. */
    if (pl_rearmed_cbs.pl_vout_set_mode != w_vout_set_mode)
    {
        o_vout_set_mode = pl_rearmed_cbs.pl_vout_set_mode;
        pl_rearmed_cbs.pl_vout_set_mode = w_vout_set_mode;
    }
    if (pl_rearmed_cbs.pl_vout_flip != w_vout_flip)
    {
        o_vout_flip = pl_rearmed_cbs.pl_vout_flip;
        pl_rearmed_cbs.pl_vout_flip = w_vout_flip;
    }

    /* Direct wrappers also run while loading the game. */
    memset(cycles, 0, sizeof(cycles));
    memset(io_us, 0, sizeof(io_us));
    depth = mark = 0;
}

void pcsx_core_time_frame(uint32_t core_us)
{
    uint32_t used = 0;

    for (unsigned i = 0; i < UNITS; i++)
    {
        uint32_t us = cycles_per_us ? cycles[i] / cycles_per_us : 0;
        us = io_us[i] < us ? us - io_us[i] : 0;
        pcsx_profile_record(phases[i], us);
        used += us;
        cycles[i] = io_us[i] = 0;
    }
    pcsx_profile_record(PCSX_PROFILE_CPU, used < core_us ? core_us - used : 0);
}

#else

void pcsx_core_time_hook(void)
{
}

/* Without unit timing, all core time is CPU time. */
void pcsx_core_time_frame(uint32_t core_us)
{
    pcsx_profile_record(PCSX_PROFILE_CPU, core_us);
}

#endif
