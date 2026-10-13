/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>

#include "plugins.h"
#include "psxhw.h"
#include "gte.h"
#include "mdec.h"
#include "cdrom-async.h"

#include "pcsx_core_time.c"

/* Plugin declarations are checked by including plugins.h above. */
#define check_wrapped(name) \
    _Static_assert(__builtin_types_compatible_p(__typeof__(&name), \
        __typeof__(&__real_##name)), #name " wrapper prototype differs from core")

check_wrapped(psxHwRead8);
check_wrapped(psxHwRead16);
check_wrapped(psxHwRead32);
check_wrapped(psxHwWrite8);
check_wrapped(psxHwWrite16);
check_wrapped(psxHwWrite32);
check_wrapped(gteDispatch);
check_wrapped(psxDma0);
check_wrapped(psxDma1);
check_wrapped(cdra_readTrack);
check_wrapped(cdra_readCDDA);
check_wrapped(cdra_readSub);
check_wrapped(xa_decode_sector);
/* The core declares these with unspecified argument lists in C11;
   these checks cannot verify the argument counts. */
check_wrapped(psxRcntUpdate);
check_wrapped(mdec0Interrupt);
check_wrapped(mdec1Interrupt);
#undef check_wrapped

unsigned mock_cycle;
static uint64_t mock_io;
static uint32_t duration[PCSX_PROFILE_PHASES], samples[PCSX_PROFILE_PHASES];
static uint32_t disc_us, disc_io;
static unsigned flips;
struct rearmed_cbs pl_rearmed_cbs;

uint64_t pcsx_profile_io_time(void) { return mock_io; }
void pcsx_profile_record(enum pcsx_profile_phase p, uint32_t us)
{
    duration[p] += us;
    samples[p]++;
}

/* Stubs for core entry points used by the timing wrappers. */
void (*GPU_writeStatus)(uint32_t);
void (*GPU_writeData)(uint32_t);
void (*GPU_writeDataMem)(uint32_t *, int);
uint32_t (*GPU_readStatus)(void);
uint32_t (*GPU_readData)(void);
void (*GPU_readDataMem)(uint32_t *, int);
long (*GPU_dmaChain)(uint32_t *, uint32_t, uint32_t *, int32_t *);
void (*GPU_vBlank)(int, int);
void (*SPU_writeRegister)(unsigned long, unsigned short, unsigned int);
unsigned short (*SPU_readRegister)(unsigned long, unsigned int);
void (*SPU_writeDMAMem)(unsigned short *, int, unsigned int);
void (*SPU_readDMAMem)(unsigned short *, int, unsigned int);
void (*SPU_playADPCMchannel)(struct xa_decode *, unsigned int, int);
void (*SPU_async)(unsigned int, unsigned int);
int (*SPU_playCDDAchannel)(short *, int, unsigned int, int);

uint8_t __real_psxHwRead8(struct psxRegisters *p, uint32_t addr) { return 0; }
uint16_t __real_psxHwRead16(struct psxRegisters *p, uint32_t addr) { return 0; }
uint32_t __real_psxHwRead32(struct psxRegisters *p, uint32_t addr) { return 0; }
void __real_psxHwWrite8(struct psxRegisters *p, uint32_t addr, uint32_t value) {}
void __real_psxHwWrite16(struct psxRegisters *p, uint32_t addr, uint32_t value) {}
void __real_gteDispatch(struct psxCP2Regs *p, uint32_t opcode) {}
void __real_psxDma0(uint32_t madr, uint32_t bcr, uint32_t chcr) {}
void __real_psxDma1(uint32_t madr, uint32_t bcr, uint32_t chcr) {}
void __real_mdec0Interrupt(void) {}
void __real_mdec1Interrupt(void) {}
int32_t __real_xa_decode_sector(struct xa_decode *p, const unsigned char *sector, int first) { return 0; }

int __real_cdra_readTrack(const unsigned char *p)
{
    mock_cycle += disc_us * 400;
    mock_io += disc_io;
    return 17;
}
int __real_cdra_readCDDA(const unsigned char *p, void *b) { return 0; }
int __real_cdra_readSub(const unsigned char *p, void *b) { return 0; }

static void gpu_write(uint32_t data) { mock_cycle += 70 * 400; }
void __real_psxHwWrite32(struct psxRegisters *p, uint32_t a, uint32_t b)
{
    mock_cycle += 30 * 400;
    GPU_writeData(0);
    mock_cycle += 20 * 400;
}

static void video_mode(int w, int h, int raw_w, int raw_h, int bpp)
{
    assert(w == 320 && h == 240 && raw_w == 640 && raw_h == 480 && bpp == 24);
    mock_cycle += 100 * 400;
    mock_io += 80; /* Frame-buffer reuse waiting for the previous PPA read. */
}

static void video_flip(const void *vram, int offset, int bgr24,
        int x, int y, int w, int h, int dims_changed)
{
    assert(vram == &flips && offset == 1024 && bgr24 == 1);
    assert(x == 2 && y == 3 && w == 320 && h == 240 && dims_changed == 1);
    mock_cycle += 40 * 400;
    flips++;
}

static void video_flip_reloaded(const void *vram, int offset, int bgr24,
        int x, int y, int w, int h, int dims_changed)
{
    mock_cycle += 25 * 400;
    flips++;
}

static void gpu_vblank(int blank, int field)
{
    assert(blank == 1 && field == 0);
    mock_cycle += 30 * 400; /* Rendering flushed at vBlank. */
    pl_rearmed_cbs.pl_vout_set_mode(320, 240, 640, 480, 24);
    mock_cycle += 10 * 400;
    pl_rearmed_cbs.pl_vout_flip(&flips, 1024, 1, 2, 3, 320, 240, 1);
    mock_cycle += 20 * 400;
}

void __real_psxRcntUpdate(void)
{
    mock_cycle += 15 * 400;
    GPU_vBlank(1, 0);
    mock_cycle += 25 * 400;
}

static void reset(void)
{
    memset(cycles, 0, sizeof(cycles));
    memset(io_us, 0, sizeof(io_us));
    memset(duration, 0, sizeof(duration));
    memset(samples, 0, sizeof(samples));
    depth = mark = cycles_per_us = mock_cycle = flips = 0;
    mock_io = disc_us = disc_io = 0;
    GPU_writeData = gpu_write;
    GPU_vBlank = gpu_vblank;
    pl_rearmed_cbs.pl_vout_set_mode = video_mode;
    pl_rearmed_cbs.pl_vout_flip = video_flip;
}

static uint32_t sum(void)
{
    uint32_t result = duration[PCSX_PROFILE_CPU];
    for (unsigned i = 0; i < UNITS; i++)
        result += duration[phases[i]];
    return result;
}

int main(void)
{
    reset();
    disc_us = 10000;
    disc_io = 8000;
    assert(__wrap_cdra_readTrack(NULL) == 17);
    pcsx_core_time_hook();
    pcsx_core_time_frame(100);
    assert(duration[PCSX_PROFILE_CD] == 0 && duration[PCSX_PROFILE_CPU] == 100);
    assert(sum() == 100);

    reset();
    pcsx_core_time_hook();
    __wrap_psxHwWrite32(NULL, 0, 0);
    pcsx_core_time_frame(200);
    assert(duration[PCSX_PROFILE_HW] == 50 && duration[PCSX_PROFILE_GPU] == 70);
    assert(duration[PCSX_PROFILE_CPU] == 80 && sum() == 200 && depth == 0);

    reset();
    pcsx_core_time_hook();
    disc_us = 1000;
    disc_io = 800;
    __wrap_cdra_readTrack(NULL);
    pcsx_core_time_frame(200);
    assert(duration[PCSX_PROFILE_CD] == 200 && sum() == 200);

    reset();
    pcsx_core_time_hook();
    __wrap_psxRcntUpdate();
    pcsx_core_time_frame(210);
    assert(duration[PCSX_PROFILE_RCNT] == 40 && duration[PCSX_PROFILE_GPU] == 60);
    assert(duration[PCSX_PROFILE_VOUT] == 60 && duration[PCSX_PROFILE_CPU] == 50);
    assert(sum() == 210 && flips == 1 && depth == 0);

    reset();
    pcsx_core_time_hook();
    GPU_writeData(0);
    pl_rearmed_cbs.pl_vout_flip = video_flip_reloaded;
    pcsx_core_time_hook();
    pcsx_core_time_hook();
    pl_rearmed_cbs.pl_vout_flip(NULL, 0, 0, 0, 0, 0, 0, 0);
    GPU_writeData(0);
    pcsx_core_time_frame(100);
    assert(duration[PCSX_PROFILE_GPU] == 70 && duration[PCSX_PROFILE_VOUT] == 25);
    assert(duration[PCSX_PROFILE_CPU] == 5 && sum() == 100 && flips == 1);

    reset();
    pcsx_core_time_hook();
    mock_cycle = UINT32_MAX - 200;
    GPU_writeData(0);
    pcsx_core_time_frame(100);
    assert(duration[PCSX_PROFILE_GPU] == 70 && sum() == 100);

    reset();
    pcsx_core_time_hook();
    GPU_writeData(0);
    GPU_writeData(0);
    pcsx_core_time_frame(200);
    assert(samples[PCSX_PROFILE_GPU] == 1 && duration[PCSX_PROFILE_GPU] == 140);
    memset(duration, 0, sizeof(duration));
    memset(samples, 0, sizeof(samples));
    pcsx_core_time_frame(100);
    assert(samples[PCSX_PROFILE_GPU] == 1 && duration[PCSX_PROFILE_GPU] == 0);
    assert(duration[PCSX_PROFILE_CPU] == 100 && sum() == 100);
    puts("Core timing regression checks passed");
    return 0;
}
