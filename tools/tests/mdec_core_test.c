/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Runs mdec.c's DMA paths on a fixed script and prints the guest-visible
   state after each step: RAM, cycles, events, DMA and IRQ registers, the
   RGB24 counts, and finally the MDEC state. Builds that place decoding
   differently must print the same lines. */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "psxcommon.h"
#include "r3000a.h"
#include "psxhw.h"
#include "psxevents.h"
#include "mdec.h"
#include "mdec_rgb24.h"
#include "mdec_run.h"
#ifdef PCSX_MDEC_SPLIT
#include "mdec_split.h"
#endif

extern int mock_caller_core;
psxRegisters psxRegs;
PcsxConfig Config;

/* Freeze writes go to a buffer for the final dump. */
static uint8_t frozen[8192];
static uint32_t frozen_len;

static int save_write(void *file, const void *buf, u32 len)
{
    assert(frozen_len + len <= sizeof(frozen));
    memcpy(frozen + frozen_len, buf, len);
    frozen_len += len;
    return len;
}

struct PcsxSaveFuncs SaveFuncs = {.write = save_write};

/* CFG per thread, as per core on the chip; the kernel below leaves it. */
static _Thread_local uint32_t cfg;

uint32_t pie_cfg_read(void)
{
    return cfg;
}

void pie_cfg_write(uint32_t v)
{
    cfg = v;
}

/* The RGB24 kernel as C, for builds without PIE; see mdec_rgb24_test.c. */
int mdec_rgb24_esp_pie(unsigned char *image, const int32_t *y, const int32_t *k)
{
#ifdef PCSX_MDEC_SPLIT
    /* Slower blocks, so that the worker thread wakes in time to take some */
    usleep(20);
#endif
    for (int i = 0; i < 256; i++)
        if (y[i] > 1 << 19 || y[i] < -(1 << 19))
            return 0;
    for (int py = 0; py < 16; py++)
        for (int px = 0; px < 16; px++)
        {
            int32_t yv = y[((py >> 3) * 2 + (px >> 3)) * 64 + (py & 7) * 8 + (px & 7)];
            int c = (py >> 1) * 8 + (px >> 1);

            for (int ch = 0; ch < 3; ch++)
            {
                int32_t v = (int32_t)((uint32_t)yv * 1024u + (uint32_t)k[ch * 64 + c]) >> 20;

                *image++ = v < 0 ? 0 : v > 255 ? 255 : v;
            }
        }
    return 1;
}

static uint32_t fnv(const void *p, size_t n, uint32_t h)
{
    const uint8_t *b = p;

    while (n--)
        h = (h ^ *b++) * 16777619u;
    return h;
}

static unsigned step;

static void dump(const char *what)
{
    uint32_t fast, fallback;

    mdec_rgb24_counts(&fast, &fallback);
    printf("%03u %-12s ram %08x cycle %u int %08x mdec_ev %u ch0 %08x ch1 %08x icr %08x "
            "istat %08x rgb24 %u/%u\n", step++, what,
            fnv(psxRegs.ptrs.psxM, 0x200000, 2166136261u), psxRegs.cycle,
            psxRegs.interrupt, psxRegs.event_cycles[PSXINT_MDECOUTDMA],
            HW_DMA0_CHCR, HW_DMA1_CHCR, HW_DMA_ICR, psxHu32(0x1070), fast, fallback);
}

static uint32_t seed = 12345;

static uint32_t rnd(uint32_t n)
{
    seed = seed * 1103515245 + 12345;
    return (seed >> 8) % n;
}

#define QUANT 0x8000
/* Guest RAM and zeros after it, read by a stream that runs past its end */
#define RAM 0x200000
#define PAD 0x8000

/* pending_at: the pending DMA1's address when not 0 */
static uint32_t rl_at = 0x10000, out_at = 0x100000, pending_at;
static unsigned cases;

/* Run-level streams: random codes, sometimes a DC word equal to the end
   code, or each block a DC word and the end code (24 bytes a macroblock) */
enum { RL_RANDOM, RL_DC_END, RL_SHORT };

/* Writes n macroblocks of run-level codes at rl_at and returns the words.
   big makes large DC values, which the vector code leaves to C. */
static uint32_t make_rl(unsigned n, int big, int kind)
{
    uint16_t *p = (uint16_t *)(psxRegs.ptrs.psxM + rl_at), *start = p;

    for (unsigned b = 0; b < n * 6; b++)
    {
        int k = 0;

        if (kind == RL_SHORT)
        {
            *p++ = 1 << 10 | (1 + rnd(100));
            *p++ = 0xfe00;
            continue;
        }
        if (kind == RL_DC_END && !rnd(4))
            *p++ = 0xfe00;
        else
            *p++ = (rnd(big ? 64 : 4) << 10) | ((big ? 400 + rnd(100) : 1 + rnd(100)) & 0x3ff);
        for (unsigned c = rnd(12); c--;)
        {
            unsigned run = rnd(10);

            k += run + 1;
            *p++ = run << 10 | ((big ? rnd(512) - 256 : rnd(64) - 32) & 0x3ff) | 1;
            /* Sometimes past 63: the decoder stops the block there. */
            if (k > 63)
                break;
        }
        if (k <= 63)
            *p++ = 0xfe00;
    }
    *p++ = 0xfe00;
    *p++ = 0xfe00;
    return ((p - start) + 1) / 2;
}

static void set_quant(int value)
{
    for (int i = 0; i < 128; i++)
        psxRegs.ptrs.psxM[QUANT + i] = value ? value : 1 + rnd(8);
    mdecWrite0(0x40000001);
    psxDma0(QUANT, 32 << 16 | 1, 0x01000201);
}

static void quant(int value)
{
    set_quant(value);
    dump("quant");
}

static void dma1(uint32_t words, const char *what)
{
    psxDma1(out_at, words ? (words << 16 | 1) : 0, 0x01000200);
    dump(what);
    mdec1Interrupt();
    dump("irq1");
}

/* Decodes n macroblocks: a pending DMA1 of first words, then DMA1s of
   random sizes up to blocks macroblocks. whole 1: sizes in whole
   macroblocks after the first; 2: blocks macroblocks each. A DMA never
   ends inside the partial block left before it, which psxDma1() does not
   support (its TODO). */
static void decode_n(int rgb15, int stp, int bw, int big, unsigned n, uint32_t first,
        unsigned blocks, int kind, int whole)
{
    uint32_t rl_words, block = rgb15 ? 128 : 192, total = n * block, done = first;

    Config.Mdec = bw;
    rl_words = make_rl(n, big, kind);
    /* DMA0 stays in guest RAM; the decoder reads on */
    if (rl_at + rl_words * 4 > RAM)
        rl_words = (RAM - rl_at) / 4;
    /* A new stream starts from a reset, as games do. */
    mdecWrite1(0x80000000);
    mdecWrite0(0x30000000 | (rgb15 ? 0x08000000 : 0) | (stp ? 0x02000000 : 0));
    /* DMA1 first: pending until DMA0 */
    psxDma1(pending_at ? pending_at : out_at, first ? (first << 16 | 1) : 0, 0x01000200);
    dump("pending");
    psxDma0(rl_at, rl_words << 16 | 1, 0x01000201);
    dump("dma0");
    mdec1Interrupt();
    dump("irq1");
    psxDma1(out_at, 4 << 16 | 1, 0x01000201);
    dump("bad chcr");
    while (done < total)
    {
        uint32_t partial = (block - done % block) % block;
        uint32_t w = whole == 2 ? partial + block * blocks
            : whole ? partial + block * (1 + rnd(blocks)) : partial + rnd(blocks * block + 24);

        if (w > total - done)
            w = total - done;
        dma1(w, "dma1");
        done += w;
    }
#ifdef PCSX_MDEC_SPLIT
    struct mdec_split_stats st;

    /* Calls by result so far, per case */
    mdec_split_stats(&st);
    fprintf(stderr, "case %u", ++cases);
    for (int i = 0; i < MDEC_SPLIT_REASONS; i++)
        fprintf(stderr, " %u", st.calls[i]);
    fputc('\n', stderr);
#endif
}

static void decode(int rgb15, int stp, int bw, int big, unsigned n, uint32_t first)
{
    decode_n(rgb15, stp, bw, big, n, first, 1, 0, 0);
}

#ifdef PCSX_MDEC_SPLIT
/* mdec_split_block() alone writes exactly its block: 64 guard bytes before
   and after stay, for RGB24 by the vector code and by the C code, RGB15 and
   black and white, at word offsets 0-12. A call with output not word
   aligned writes nothing. Runs after the script; prints to stderr. */
static void edges(void)
{
    static uint8_t buf[64 + 16 + 768 + 64] __attribute__((aligned(64)));
    const uint16_t *rl = (const uint16_t *)(psxRegs.ptrs.psxM + 0x20000);
    struct mdec_split_stats before, after;
    uint32_t fast0, fallback0, fast1, fallback1;
    unsigned checked = 0;

    for (int kind = 0; kind < 5; kind++)
    {
        /* RGB24 vector, RGB24 C (large values), RGB15, BW24, BW15 */
        int rgb15 = kind == 2 || kind == 4, bw = kind >= 3, big = kind == 1;
        uint32_t size = rgb15 ? 512 : 768;

        set_quant(big ? 255 : 0);
        rl_at = 0x20000;
        make_rl(4, big, RL_RANDOM);
        Config.Mdec = bw;
        mdecWrite0(0x30000000 | (rgb15 ? 0x08000000 : 0));
        mdec_rgb24_counts(&fast0, &fallback0);
        for (uint32_t off = 0; off < 16; off += 4)
        {
            unsigned changed = 0;

            memset(buf, 0xa5, sizeof(buf));
            mdec_split_block(rl, buf + 64 + off);
            for (uint32_t i = 0; i < sizeof(buf); i++)
            {
                int inside = i >= 64 + off && i < 64 + off + size;

                if (!inside && buf[i] != 0xa5)
                {
                    fprintf(stderr, "edge kind %d off %u byte %u written\n", kind, off, i);
                    exit(1);
                }
                changed += inside && buf[i] != 0xa5;
            }
            assert(changed > size / 2);
            checked++;
        }
        mdec_rgb24_counts(&fast1, &fallback1);
        if (kind == 0)
            assert(fast1 == fast0 + 4 && fallback1 == fallback0);
        if (kind == 1)
            assert(fallback1 > fallback0);
    }
    /* Output 2 bytes off a word: the align fallback before any write, or the
       core fallback first when the worker shares the caller's core */
    memset(buf, 0xa5, sizeof(buf));
    mdec_split_stats(&before);
    rl = (const uint16_t *)(psxRegs.ptrs.psxM + 0x20000);
    assert(!mdec_split(&rl, buf + 66, 4, 768));
    assert(rl == (const uint16_t *)(psxRegs.ptrs.psxM + 0x20000));
    for (uint32_t i = 0; i < sizeof(buf); i++)
        assert(buf[i] == 0xa5);
    mdec_split_stats(&after);
    assert(after.calls[mdec_run_can_fork() ? MDEC_SPLIT_ALIGN : MDEC_SPLIT_CORE]
           == before.calls[mdec_run_can_fork() ? MDEC_SPLIT_ALIGN : MDEC_SPLIT_CORE] + 1);
    fprintf(stderr, "edges %u ok, unaligned %s\n", checked,
            mdec_run_can_fork() ? "align" : "core");
}
#endif

static void check(void *unused)
{
    mdec_rgb24_check();
}

int main(void)
{
    psxRegs.ptrs.psxM = calloc(1, RAM + PAD);
    psxRegs.ptrs.psxH = calloc(1, 0x10000);
    HW_DMA_ICR = SWAP32(0x00830000);
    mdecInit();
#ifdef CALLER_CORE
    mock_caller_core = CALLER_CORE;
#endif
    mdec_run_init();
    mdec_run(check, NULL);
#ifdef PCSX_MDEC_SPLIT
    /* As the frontend: the worker checks too, after the caller. */
    if (mdec_run_can_fork())
    {
        mdec_run_fork(check, NULL);
        mdec_run_join();
    }
#endif
    dump("start");
    quant(0);
    decode(0, 0, 0, 0, 12, 37);     /* RGB24 */
    decode(1, 0, 0, 0, 9, 0);       /* RGB15, empty pending DMA */
    decode(1, 1, 0, 0, 9, 200);     /* RGB15 with STP */
    decode(0, 0, 1, 0, 7, 192);     /* black and white, 24 bits */
    decode(1, 1, 1, 0, 7, 50);      /* black and white, 15 bits with STP */
    quant(255);
    decode(0, 0, 0, 1, 6, 100);     /* RGB24 values beyond the vector range */
    decode(0, 0, 0, 0, 6, 192);
    /* DMAs of many macroblocks, for the split policy */
    quant(0);
    /* Cases 8-13 split; whole macroblocks keep the output aligned. */
    decode_n(0, 0, 0, 0, 60, 0, 12, 0, 1);      /* RGB24 */
    decode_n(1, 0, 0, 0, 60, 128, 12, 0, 1);    /* RGB15, after a pending DMA */
    decode_n(1, 1, 1, 0, 40, 0, 12, 0, 1);      /* black and white, 15 bits with STP */
    decode_n(0, 0, 1, 0, 40, 192, 12, 0, 1);    /* black and white, 24 bits */
    decode_n(0, 0, 0, 0, 40, 0, 12, RL_DC_END, 1); /* DC words equal to the end code */
    quant(255);
    decode_n(0, 0, 0, 1, 30, 0, 12, 0, 1);      /* k > 63 and values beyond the vector range */
    /* Partial blocks before DMAs of many macroblocks */
    quant(0);
    decode_n(0, 0, 0, 0, 40, 37, 12, 0, 0);
    decode_n(1, 0, 0, 0, 40, 0, 12, 0, 0);
    /* Output not 64-byte aligned */
    out_at = 0x100004;
    decode_n(0, 0, 0, 0, 30, 0, 12, 0, 1);
    decode_n(1, 0, 0, 0, 30, 4, 12, 0, 1);
    /* Case 18: run-level data that ends with guest RAM: one DMA of 8
       macroblocks reads on past its end */
    out_at = 0x100000;
    rl_at = RAM - 0x40;
    decode_n(1, 0, 0, 0, 8, 8 * 128, 1, 0, 0);
    /* Cases 19-22: one RGB24 DMA of 8 macroblocks, whose run-level data is
       [rl_at, rl_at + 192): output from 64 bytes before it, from 64 bytes
       inside it, ending where it starts, and starting where it ends */
    rl_at = 0x60000;
    out_at = rl_at - 64;
    decode_n(0, 0, 0, 0, 8, 0, 8, RL_SHORT, 2);
    out_at = rl_at + 64;
    decode_n(0, 0, 0, 0, 8, 0, 8, RL_SHORT, 2);
    out_at = rl_at - 8 * 768;
    decode_n(0, 0, 0, 0, 8, 0, 8, RL_SHORT, 2);
    out_at = rl_at + 8 * 24;
    decode_n(0, 0, 0, 0, 8, 0, 8, RL_SHORT, 2);
    /* Case 23: the pending DMA decodes 2 macroblocks and leaves half of one;
       the next DMA copies that half over the rest of the run-level data,
       and its 8 full macroblocks decode what the copy wrote. */
    rl_at = 0x70000;
    out_at = rl_at;
    pending_at = 0x100000;
    decode_n(0, 0, 0, 0, 12, 288, 8, RL_SHORT, 2);
    pending_at = 0;
    /* Cases 24-87: full macroblocks starting at each word offset 0-60 of a
       64-byte line, after a partial head of varied size, for RGB24, RGB15
       and black and white 24 and 15 bits. A pending DMA decodes one block
       and part of the next; the next DMA ends the part and has 8 full. */
    quant(0);
    rl_at = 0x10000;
    pending_at = 0x100000;
    for (int format = 0; format < 4; format++)
        for (uint32_t o = 0; o < 64; o += 4)
        {
            int rgb15 = format & 1, bw = format >> 1;
            uint32_t block = rgb15 ? 128 : 192, part = 1 + (o / 4 * 11 + format * 5) % (block - 1);

            /* The head is (block - part) words; the full blocks start at o mod 64. */
            out_at = 0x140000 + ((o - 4 * (block - part)) & 63);
            decode_n(rgb15, 0, bw, 0, 10, block + part, 8, RL_RANDOM, 2);
        }
    pending_at = 0;
    out_at = 0x100000;
    frozen_len = 0;
    mdecFreeze(NULL, 1);
    printf("state %08x %u\n", fnv(frozen, frozen_len, 2166136261u), frozen_len);
#ifdef PCSX_MDEC_SPLIT
    struct mdec_split_stats st;

    mdec_split_stats(&st);
    fprintf(stderr, "split");
    for (int i = 0; i < MDEC_SPLIT_REASONS; i++)
        fprintf(stderr, " %u", st.calls[i]);
    fprintf(stderr, " blocks %u %u\n", st.caller_blocks, st.worker_blocks);
    edges();
#endif
    return 0;
}
