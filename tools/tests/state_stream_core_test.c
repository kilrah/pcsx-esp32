/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* main/pcsx_state.c over the core's SaveState(), LoadState() and libretro
   serialize code, taken from the core sources by test_state_core.py: a save
   streamed into the file is the state the core writes into one buffer, it
   loads back from checked chunks, and a state that the core reads past its
   size while restoring restarts the board before the core goes on. */

#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cdrom.h"
#include "gpu.h"
#include "libretro.h"
#include "mdec.h"
#include "misc.h"
#include "psxbios.h"
#include "psxevents.h"

#define REV "test"
#define LogErr(...) abort()

PcsxConfig Config;
psxRegisters psxRegs;
R3000Acpu *psxCpu;
int CdromFrontendId;
unsigned frame_counter;
static unsigned save_counter;
GPUfreeze GPU_freeze;
GPUreadStatus GPU_readStatus;
SPUfreeze SPU_freeze;
static unsigned disk_current_index = 2;
static unsigned live;

static uint8_t ram[0x200000], rom[0x80000], hw[0x10000], spu_part2[0x400];
static uint8_t sio[100], cdr[2000], hwx[300], rcnt[400], mdec[500], pad[600];
static uint16_t vram[1024 * 512], spuram[256 * 1024];

static bool disk_set_image_index(unsigned index) { (void)index; abort(); }
static void log_mem_usage(int only_if_oom) { (void)only_if_oom; }
void SysPrintf(const char *fmt, ...) { (void)fmt; }
const char *get_build_info(void) { return "test"; }
void psxBiosInit(void) { abort(); }
void psxBiosResetTables(void) { abort(); }
void psxBiosSetupStdio(void) {}
void psxBiosFreeze(int mode) { (void)mode; abort(); }
void psxBiosCheckExe(u32 a, u32 n, int state) { (void)a; (void)n; (void)state; abort(); }
void psxMemOnIsolate(int enable) { (void)enable; }
void events_restore(void) {}

/* As rv32rec's: no block list saved; on load, an optional one skipped. */
void ndrc_freeze(void *f, int mode)
{
    char header[8];
    int bytes;

    if (mode != 0)
        return;
    bytes = SaveFuncs.read(f, header, sizeof(header));
    if (bytes > 0)
        SaveFuncs.seek(f, -bytes, SEEK_CUR);
}

#define FREEZE(name, data) int name(void *f, int Mode) { gzfreeze(data, sizeof(data)); return 0; }
FREEZE(sioFreeze, sio)
FREEZE(cdrFreeze, cdr)
FREEZE(psxHwFreeze, hwx)
FREEZE(psxRcntFreeze, rcnt)
FREEZE(mdecFreeze, mdec)
FREEZE(padFreeze, pad)

static long gpu_freeze(uint32_t mode, GPUFreeze_t *hdr, uint16_t **p)
{
    (void)mode;
    (void)hdr;
    *p = vram;
    return 1;
}

static uint32_t gpu_status(void) { return 0x14802000; }

static long spu_freeze(int mode, SPUFreeze_t *hdr, unsigned short **p, void *part2,
        unsigned int cycles)
{
    (void)cycles;
    *p = spuram;
    if (mode == 1)
    {
        memset(hdr, 0, sizeof(*hdr));
        hdr->Size = sizeof(*hdr) + sizeof(spuram) + sizeof(spu_part2);
        memcpy(part2, spu_part2, sizeof(spu_part2));
    }
    else if (hdr)
        memcpy(spu_part2, part2, sizeof(spu_part2));
    return 1;
}

static void notify(enum R3000Anote note, void *data) { (void)note; (void)data; }
static R3000Acpu cpu = {.Notify = notify};

#include "core_state.inc"

static void *last_alloc;

void *heap_caps_malloc(size_t size, unsigned caps)
{
    (void)caps;
    live++;
    return last_alloc = malloc(size);
}

void heap_caps_free(void *p)
{
    if (p)
        live--;
    free(p);
}

void vTaskDelay(unsigned ticks) { (void)ticks; }
void pcsx_sleep_us(uint32_t us) { (void)us; }
void mock_log(const char *format, ...) { (void)format; }
/* The board restarts: the test goes on after the load. */
static jmp_buf restarted;
static unsigned restarts, card_commits, commits_at_restart;
/* The memory card is stored before each restore; a restart comes only
   after a store for that load. */
int pcsx_memcard_commit(void)
{
    card_commits++;
    return 0;
}
/* Saves here have no picture. */
size_t pcsx_board_deflate(const uint8_t *data, size_t size, uint8_t *out)
{
    abort();
}
void pcsx_png_rows(const uint8_t *rgb, uint8_t *raw)
{
    abort();
}
size_t pcsx_png_encode(const uint8_t *raw, const uint8_t *deflated, size_t deflated_size,
        uint32_t state_crc, uint8_t *out)
{
    abort();
}

void esp_restart(void)
{
    assert(card_commits > commits_at_restart);
    commits_at_restart = card_commits;
    restarts++;
    longjmp(restarted, 1);
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *p, uint32_t n)
{
    crc = ~crc;
    while (n--)
    {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

/* While restoring: one byte of the state changes at its second read (the
   second pass), at file offset change_at. */
static long change_at = -1;
static unsigned change_reads;
/* Or every byte that a read gets from the file a third time or more (the
   second pass reading again after a seek back, as ndrc_freeze and
   padFreeze do). */
static bool change_rereads;
static unsigned char seen[0x460000];

static size_t test_read(void *p, size_t size, size_t count, FILE *f)
{
    long at = ftell(f);
    size_t n = fread(p, size, count, f);

    if (change_at >= at && change_at < at + (long)(n * size) && ++change_reads == 2)
        ((uint8_t *)p)[change_at - at] ^= 1;
    for (size_t i = 0; i < n * size && at + (long)i < (long)sizeof(seen); i++)
        if (++seen[at + i] > 2 && change_rereads)
            ((uint8_t *)p)[i] ^= 1;
    return n;
}

#define fread test_read
#include "pcsx_state.inc"
#undef fread
static uint8_t flat[0x440000], file[HEADER_BYTES + 64 + sizeof(flat)];
static psxRegisters regs;

static void fill_bytes(void *p, size_t size, uint8_t seed)
{
    uint8_t *b = p;
    for (size_t i = 0; i < size; i++)
        b[i] = (uint8_t)((i * 0x9e3779b1u) >> 24) ^ seed;
}

/* A running game: everything the state holds, from seed. */
static void fill(uint8_t seed)
{
    fill_bytes(ram, sizeof(ram), seed);
    fill_bytes(rom, sizeof(rom), seed + 1);
    fill_bytes(hw, sizeof(hw), seed + 2);
    memset(hw + 0xf000, 0xff, sizeof(struct misc_save_data));
    fill_bytes(vram, sizeof(vram), seed + 3);
    fill_bytes(spuram, sizeof(spuram), seed + 4);
    fill_bytes(spu_part2, sizeof(spu_part2), seed + 5);
    fill_bytes(sio, sizeof(sio), seed + 6);
    fill_bytes(cdr, sizeof(cdr), seed + 7);
    fill_bytes(pad, sizeof(pad), seed + 8);
    memset(&psxRegs, 0, sizeof(psxRegs));
    for (unsigned i = 0; i < 32; i++)
        psxRegs.GPR.r[i] = 0x01010101u * (seed + i);
    psxRegs.pc = 0x80010000 + seed * 4;
    psxRegs.cycle = 0x1000000 + seed;
    psxRegs.ptrs.psxM = ram;
    psxRegs.ptrs.psxR = rom;
    psxRegs.ptrs.psxH = hw;
}

static bool same_as(uint8_t seed)
{
    static uint8_t a[sizeof(ram)];
    struct { void *p; size_t size; uint8_t seed; } parts[] = {
        {ram, sizeof(ram), seed}, {rom, sizeof(rom), seed + 1}, {vram, sizeof(vram), seed + 3},
        {spuram, sizeof(spuram), seed + 4}, {spu_part2, sizeof(spu_part2), seed + 5},
        {sio, sizeof(sio), seed + 6}, {cdr, sizeof(cdr), seed + 7}, {pad, sizeof(pad), seed + 8},
    };
    for (unsigned k = 0; k < sizeof(parts) / sizeof(parts[0]); k++)
    {
        fill_bytes(a, parts[k].size, parts[k].seed);
        if (memcmp(a, parts[k].p, parts[k].size))
            return false;
    }
    return !memcmp(regs.GPR.r, psxRegs.GPR.r, sizeof(regs.GPR.r)) && regs.pc == psxRegs.pc;
}

/* The slot file for the state in flat, as one buffer gives it */
static size_t slot_file(void)
{
    size_t name_size = strlen(game_path);

    memset(file, 0, HEADER_BYTES);
    memcpy(file, magic, sizeof(magic));
    put32(file + 8, 1);
    put32(file + 12, sizeof(flat));
    put32(file + 16, name_size);
    put32(file + 20, esp_rom_crc32_le(0, flat, sizeof(flat)));
    memcpy(file + HEADER_BYTES, game_path, name_size);
    memcpy(file + HEADER_BYTES + name_size, flat, sizeof(flat));
    return HEADER_BYTES + name_size + sizeof(flat);
}

static size_t read_file(const char *path, uint8_t *out, size_t size)
{
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(out, 1, size, f) : 0;

    if (f)
        fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    static uint8_t saved[sizeof(file) + 1];
    char path[PCSX_STATE_PATH_BYTES];
    const struct PcsxSaveFuncs core_funcs = SaveFuncs;
    const size_t spu_at = 32 + 4 + sizeof(boolean) + EX_SCREENPIC_SIZE + sizeof(ram)
            + sizeof(rom) + sizeof(hw) + offsetof(psxRegisters, gteBusyCycle)
            + sizeof(GPUFreeze_t) + sizeof(vram);

    assert(argc == 2);
    GPU_freeze = gpu_freeze;
    GPU_readStatus = gpu_status;
    SPU_freeze = spu_freeze;
    psxCpu = &cpu;
    snprintf(path, sizeof(path), "%s/states/T/T.state", argv[1]);
    assert(pcsx_state_init("/sdcard/roms/T/T.cue", path) == ESP_OK);

    /* A save streamed into the file: the bytes the core writes into one buffer. */
    fill(0x21);
    regs = psxRegs;
    save_counter = 7;
    assert(pcsx_state_save(0, NULL) == ESP_OK);
    assert(!memcmp(&SaveFuncs, &core_funcs, sizeof(SaveFuncs)) && !live);
    save_counter = 7;
    memset(flat, 0xee, sizeof(flat));
    assert(retro_serialize(flat, sizeof(flat)));
    size_t size = slot_file();
    assert(read_file(path, saved, sizeof(saved)) == size && !memcmp(saved, file, size));
    const size_t saved_size = size;
    printf("PASS save: equal to one buffer of the core\n");

    /* It loads back over another game. */
    fill(0x5a);
    assert(pcsx_state_load(0) == ESP_OK && same_as(0x21));
    assert(!memcmp(&SaveFuncs, &core_funcs, sizeof(SaveFuncs)) && !live);
    printf("PASS load: memory, registers and plugin data back\n");

    /* An intact file whose SPU size makes the core skip past the state size
       while it restores: the board restarts, the core does not go on. */
    uint32_t broken = 0x7fffffff;
    memcpy(flat + spu_at, &broken, sizeof(broken));
    size = slot_file();
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(file, 1, size, f) == size && fclose(f) == 0);
    fill(0x5a);
    assert(!pcsx_state_restarted());
    if (!setjmp(restarted))
    {
        pcsx_state_load(0);
        abort();
    }
    assert(restarts == 1 && ram[0] == 0x21 && psxRegs.pc == regs.pc);
    heap_caps_free(last_alloc);
    SaveFuncs = core_funcs;
    const char *why = pcsx_state_restarted();
    assert(why && !strcmp(why, "a read past the state size") && !pcsx_state_restarted());
    printf("PASS load past the state size: the board restarts, the core does not go on\n");

    /* An intact file whose bytes differ once at the second pass: that chunk
       is read again and the state loads as saved. */
    char slot2[sizeof(path) + 1];
    snprintf(slot2, sizeof(slot2), "%s2", path);
    f = fopen(slot2, "wb");
    assert(f && fwrite(saved, 1, saved_size, f) == saved_size && fclose(f) == 0);
    change_at = HEADER_BYTES + (long)strlen(game_path) + 32 + 4 + sizeof(boolean)
            + EX_SCREENPIC_SIZE + 1000;
    fill(0x5a);
    assert(pcsx_state_load(2) == ESP_OK && change_reads == 3 && same_as(0x21));
    assert(!live && restarts == 1);
    change_at = -1;
    printf("PASS load with a byte changed once at the second pass: read again, loads\n");

    /* Bytes the core reads again after a seek back come from the checked
       ones: a file that changes at such reads still loads as saved. */
    memset(seen, 0, sizeof(seen));
    change_rereads = true;
    fill(0x5a);
    assert(pcsx_state_load(2) == ESP_OK && same_as(0x21) && !live);
    change_rereads = false;
    printf("PASS load with the bytes read again changed in the file: loads as saved\n");

    return 0;
}
