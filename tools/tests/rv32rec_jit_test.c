/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>

/* Includes the dispatcher and private block metadata. */
#include "../../components/pcsx/rv32rec/rv32rec.c"
#include "psxevents.h"
#include "psxhw.h"

static u32 program_pc;
static unsigned branch_calls, exception_calls;
static u8 ram[0x200000], loaded[RAM_WORDS];
static u8 bios[0x80000];
static uintptr_t read_lut[1 << (32 - PSXM_SHIFT)], write_lut[1 << (32 - PSXM_SHIFT)];
static u8 code_buf[3 << 20];
static u32 stop_cycle;
static u8 hw_regs[0x10000];
static int dma_irq_test, stop_after_dma_write, irq_continue;
static u32 initial_sr;
static unsigned bios_hits, bios_jump_calls;
static int cycle_mult = CYCLE_MULT_DEFAULT;
/* Test I/O: reads return the cycle; writes add to the cycle, as DMA
   transfers do, or schedule an event. */
enum { IO_TIMER = 0x1f801100, IO_BUMP = 0x1f801104, IO_EVENT = 0x1f801108 };
#define TEST_EVENT PSXINT_NEWDRC_CHECK
static unsigned event_hits;
static u32 event_cycle, event_pc;
/* Runs at the end of setup_program() for both runs. */
static void (*prepare)(void);

void test_core_exception(u32 code, enum R3000Abdt bdt, psxCP0Regs *cp0);
void test_core_branch(psxRegisters *regs);
extern void (*test_mem_isolate)(int enable);

void psxException(u32 code, enum R3000Abdt bdt, psxCP0Regs *cp0)
{
    if (dma_irq_test && code == 0) {
        /* Without irq_continue, the frame stops at the IRQ. */
        if (!irq_continue)
            psxRegs.stop = 1;
    } else
        assert((code & 0x7c) == (R3000E_Ov << 2));
    exception_calls++;
    test_core_exception(code, bdt, cp0);
}

void psxBranchTest(psxRegisters *regs)
{
    branch_calls++;
    if ((regs->interrupt & (1 << TEST_EVENT))
        && (s32)(regs->cycle - regs->event_cycles[TEST_EVENT]) >= 0) {
        event_hits++;
        event_cycle = regs->cycle;
        event_pc = regs->pc;
    }
    test_core_branch(regs);
    if ((s32)(regs->cycle - stop_cycle) >= 0)
        regs->stop = 1;
}

void psxBiosCheckBranch(void)
{
    assert(psxRegs.pc == psxRegs.biosBranchCheck);
    bios_hits++;
    psxRegs.stop = 1;
}

void psxBiosJumpTest(psxRegisters *regs)
{
    assert(regs->biosFuncsHooked && (regs->pc & 0x1fffff) == 0xa0);
    bios_jump_calls++;
    regs->GPR.r[6] = 0x55;
}

/* psxBranchTest handles the synthetic frame-stop event. */
void sioInterrupt(void) {}

/* LUT access and BIU writes follow psxmem.c. memcpy permits unaligned
   stores without undefined host accesses. */
u8 psxMemRead8(psxRegisters *regs, u32 addr)
{
    u8 *p;

    return psxm_(&p, regs, addr, 0) ? *p : 0xff;
}

u16 psxMemRead16(psxRegisters *regs, u32 addr)
{
    u8 *p;
    u16 v = 0xffff;

    if (addr == IO_TIMER)
        return regs->cycle;
    if (addr == IO_TIMER + 2)
        return regs->cycle | 0x8000;
    if (psxm_(&p, regs, addr, 0))
        memcpy(&v, p, 2);
    return v;
}

u32 psxMemRead32(psxRegisters *regs, u32 addr)
{
    u8 *p;
    u32 v = 0xffffffff;

    if (addr == IO_TIMER)
        return regs->cycle;
    if (addr == 0xfffe0130)
        return regs->biuReg;
    if (psxm_(&p, regs, addr, 0))
        memcpy(&v, p, 4);
    return v;
}

void psxMemWrite8(psxRegisters *regs, u32 addr, u32 value)
{
    u8 *p;

    if (psxm_(&p, regs, addr, 1)) {
        *p = value;
        psxCpu->Clear(addr & ~3, 1);
    }
}

void psxMemWrite16(psxRegisters *regs, u32 addr, u32 value)
{
    u8 *p;
    u16 v = value;

    if (psxm_(&p, regs, addr, 1)) {
        memcpy(p, &v, 2);
        psxCpu->Clear(addr & ~3, 1);
    }
}

void psxMemWrite32(psxRegisters *regs, u32 addr, u32 value)
{
    u8 *p;

    if (psxm_(&p, regs, addr, 1)) {
        memcpy(p, &value, 4);
        psxCpu->Clear(addr & ~3, 1);
        return;
    }
    if (dma_irq_test && addr == 0x1f8010f4) {
        psxHwWriteDmaIcr32(value);
        if (stop_after_dma_write)
            regs->stop = 1;
        return;
    }
    if (addr == IO_BUMP) {
        regs->cycle += value;
        return;
    }
    if (addr == IO_EVENT) {
        set_event(TEST_EVENT, value);
        return;
    }
    if (addr == 0xfffe0130)
        regs->biuReg = value;
}

static u32 fetch_program(psxRegisters *regs, const uintptr_t *lut, u32 pc)
{
    u32 word;

    assert(!(pc & 3) && ram_word(pc, &word) && loaded[word]);
    return ((u32 *)ram)[word];
}

static u32 rd32(const u8 *p)
{
    u32 w;

    memcpy(&w, p, 4);
    return w;
}

static void load_words(u32 pc, const u32 *src, unsigned count)
{
    u32 word;

    for (unsigned i = 0; i < count; i++) {
        assert(ram_word(pc + 4 * i, &word));
        ((u32 *)ram)[word] = src[i];
        loaded[word] = 1;
    }
}

int rv32rec_exec_publish(void *code, size_t size)
{
    assert((u8 *)code >= code_buf && (u8 *)code + size <= code_buf + sizeof(code_buf));
    return 1;
}

int64_t rv32rec_now_us(void)
{
    return 0;
}

enum {
    REGS_ADDR = 0x10000000,
    STACK_ADDR = 0x20000000,
    CODE_ADDR = 0x30000000,
    EXEC_ADDR = 0x40000000,
    DIRTY_ADDR = 0x40000100,
    HELPER_ADDR = 0x40000200,	/* 16 bytes per load and store helper */
    BLOCKS_ADDR = 0x50000000,
    PAGES_ADDR = 0x58000000,
    BUDGET_ADDR = 0x58001000,
    RAM_ADDR = 0x60000000,	/* guest RAM as seen by generated code */
    BIOS_ADDR = 0x61000000,
    RLUT_ADDR = 0x70000000,
    WLUT_ADDR = 0x70008000,
};

/* The memory LUTs as seen by generated code */
static u32 rlut32[1 << (32 - PSXM_SHIFT)], wlut32[1 << (32 - PSXM_SHIFT)];
static unsigned helper_calls;

/* Match mapRam(): isolation blocks the first 2 MiB in segments 0 and 4. */
static void map_test_ram(int isolated)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};

    for (unsigned s = 0; s < 3; s++)
        for (u32 off = 0; off < 0x800000; off += 1u << PSXM_SHIFT) {
            u32 index = (segments[s] + off) >> PSXM_SHIFT;
            int blocked = isolated && s < 2 && off < 0x200000;

            write_lut[index] = blocked ? (uintptr_t)-1 : read_lut[index];
            wlut32[index] = blocked ? ~0u : rlut32[index];
        }
    psxCpu->Notify(isolated ? R3000ACPU_NOTIFY_CACHE_ISOLATED
        : R3000ACPU_NOTIFY_CACHE_UNISOLATED, NULL);
}

static u32 (*const load_fns[5])(psxRegisters *, u32, u32) = {
    load_lb, load_lbu, load_lh, load_lhu, load_lw,
};
static int (*const store_fns[3])(psxRegisters *, u32, u32, u32) = {
    store_sb, store_sh, store_sw,
};

static u8 *mapped(u32 addr, unsigned size, u32 stack[16])
{
    if (addr >= BLOCKS_ADDR && addr - BLOCKS_ADDR <= RAM_WORDS * 4 - size)
        return (u8 *)rec.blocks + (addr - BLOCKS_ADDR);
    if (addr >= PAGES_ADDR && addr - PAGES_ADDR <= PAGES - size)
        return rec.page_code + (addr - PAGES_ADDR);
    if (addr >= BUDGET_ADDR && addr - BUDGET_ADDR <= sizeof(rec_budget) - size)
        return (u8 *)&rec_budget + (addr - BUDGET_ADDR);
    if (addr >= RAM_ADDR && addr - RAM_ADDR <= sizeof(ram) - size)
        return ram + (addr - RAM_ADDR);
    if (addr >= BIOS_ADDR && addr - BIOS_ADDR <= sizeof(bios) - size)
        return bios + (addr - BIOS_ADDR);
    if (addr >= RLUT_ADDR && addr - RLUT_ADDR <= sizeof(rlut32) - size)
        return (u8 *)rlut32 + (addr - RLUT_ADDR);
    if (addr >= WLUT_ADDR && addr - WLUT_ADDR <= sizeof(wlut32) - size)
        return (u8 *)wlut32 + (addr - WLUT_ADDR);
    if (addr >= CODE_ADDR && addr - CODE_ADDR <= sizeof(code_buf) - size)
        return code_buf + (addr - CODE_ADDR);
    if (addr >= REGS_ADDR && addr - REGS_ADDR <= sizeof(psxRegs) - size)
        return (u8 *)&psxRegs + addr - REGS_ADDR;
    assert(addr >= STACK_ADDR && addr - STACK_ADDR <= 64 - size);
    return (u8 *)stack + addr - STACK_ADDR;
}

static s32 sext(u32 value, unsigned bits)
{
    u32 sign = 1u << (bits - 1);
    return (s32)((value ^ sign) - sign);
}

/* Runs the shared entry with the RV32IM subset that the generator emits;
   fallback calls the real wrapper. Instructions are fetched as halfwords.
   Returns a0 and a1 as a 64-bit value. */
static u64 sim_enter(psxRegisters *regs, void *body, s32 budget)
{
    u32 x[32] = {0}, stack[16] = {0}, pc = CODE_ADDR;
    unsigned steps = 0;

    assert(regs == &psxRegs);
    x[2] = STACK_ADDR + sizeof(stack);
    x[8] = 0x12345678;
    x[9] = 0x9abcdef0;
    x[10] = REGS_ADDR;
    x[11] = code_addr(body);
    x[12] = budget;
    x[19] = 0x13572468;
    x[20] = 0x24681357;
    while (pc) {
        u32 w, op, rd, f3, rs1, rs2, next, addr, value;
        s32 imm;

        assert(++steps < 1000000);
        if (pc >= HELPER_ADDR && pc < HELPER_ADDR + 8 * 16) {
            unsigned k = (pc - HELPER_ADDR) / 16;

            helper_calls++;
            assert(x[10] == REGS_ADDR && !(x[2] & 15));
            next = x[1];
            value = k < 5 ? load_fns[k](&psxRegs, x[11], x[12])
                : (u32)store_fns[k - 5](&psxRegs, x[11], x[12], x[13]);
            x[1] = 0xdeadbeef;
            for (unsigned r = 5; r <= 7; r++) x[r] = 0xdeadbeef;
            for (unsigned r = 11; r <= 17; r++) x[r] = 0xdeadbeef;
            for (unsigned r = 28; r <= 31; r++) x[r] = 0xdeadbeef;
            x[10] = value;
            pc = next;
            continue;
        }
        if (pc == EXEC_ADDR) {
            assert(x[10] == REGS_ADDR && !(x[2] & 15));
            next = x[1];
            value = exec_one(&psxRegs, x[11]);
            /* Caller-saved registers cannot survive a C call. */
            x[1] = 0xdeadbeef;
            for (unsigned r = 5; r <= 7; r++) x[r] = 0xdeadbeef;
            for (unsigned r = 10; r <= 17; r++) x[r] = 0xdeadbeef;
            for (unsigned r = 28; r <= 31; r++) x[r] = 0xdeadbeef;
            x[10] = value;
            pc = next;
            continue;
        }
        assert(!(pc & 1) && pc >= CODE_ADDR);
        assert(pc - CODE_ADDR + 4 <= sizeof(code_buf));
        w = rd32(code_buf + (pc - CODE_ADDR));
        assert((w & 3) == 3);
        op = w & 127;
        rd = w >> 7 & 31;
        f3 = w >> 12 & 7;
        rs1 = w >> 15 & 31;
        rs2 = w >> 20 & 31;
        imm = sext(w >> 20, 12);
        next = pc + 4;
        switch (op) {
        case 0x13:
            switch (f3) {
            case 0: x[rd] = x[rs1] + imm; break;
            case 1: assert(w >> 25 == 0); x[rd] = x[rs1] << rs2; break;
            case 2: x[rd] = (s32)x[rs1] < imm; break;
            case 3: x[rd] = x[rs1] < (u32)imm; break;
            case 4: x[rd] = x[rs1] ^ imm; break;
            case 5:
                assert(w >> 25 == 0 || w >> 25 == 0x20);
                x[rd] = w >> 30 ? (u32)((s32)x[rs1] >> rs2) : x[rs1] >> rs2;
                break;
            case 6: x[rd] = x[rs1] | imm; break;
            case 7: x[rd] = x[rs1] & imm; break;
            }
            break;
        case 0x33:
            value = x[rs2];
            if (w >> 25 == 1) {
                assert(f3 == 0);
                x[rd] = x[rs1] * value;
                break;
            }
            assert(w >> 25 == 0 || (w >> 25 == 0x20 && (f3 == 0 || f3 == 5)));
            switch (f3) {
            case 0: x[rd] = w >> 30 ? x[rs1] - value : x[rs1] + value; break;
            case 1: x[rd] = x[rs1] << (value & 31); break;
            case 2: x[rd] = (s32)x[rs1] < (s32)value; break;
            case 3: x[rd] = x[rs1] < value; break;
            case 4: x[rd] = x[rs1] ^ value; break;
            case 5:
                x[rd] = w >> 30 ? (u32)((s32)x[rs1] >> (value & 31))
                    : x[rs1] >> (value & 31);
                break;
            case 6: x[rd] = x[rs1] | value; break;
            case 7: x[rd] = x[rs1] & value; break;
            }
            break;
        case 0x37:
            x[rd] = w & 0xfffff000;
            break;
        case 0x17:
            x[rd] = pc + (w & 0xfffff000);
            break;
        case 0x03: {
            unsigned size = 1u << (f3 & 3);

            assert(f3 != 3 && f3 < 6);
            addr = x[rs1] + imm;
            value = 0;
            assert(!(addr & (size - 1)));
            if (addr == DIRTY_ADDR) {
                assert(f3 == 4);
                value = rec_dirty;
            } else if (addr == REGS_ADDR + offsetof(psxRegisters, ptrs.memRLUT)) {
                assert(f3 == 2);
                value = RLUT_ADDR;
            } else if (addr == REGS_ADDR + offsetof(psxRegisters, ptrs.memWLUT)) {
                assert(f3 == 2);
                value = WLUT_ADDR;
            } else
                memcpy(&value, mapped(addr, size, stack), size);
            if (f3 == 0)
                value = (s8)value;
            else if (f3 == 1)
                value = (s16)value;
            x[rd] = value;
            break;
        }
        case 0x23: {
            unsigned size = 1u << f3;

            assert(f3 < 3);
            imm = sext((w >> 25 << 5) | (w >> 7 & 31), 12);
            addr = x[rs1] + imm;
            assert(!(addr & (size - 1)));
            memcpy(mapped(addr, size, stack), &x[rs2], size);
            break;
        }
        case 0x63:
            imm = sext((w >> 31 << 12) | (w >> 7 & 1) << 11
                | (w >> 25 & 63) << 5 | (w >> 8 & 15) << 1, 13);
            switch (f3) {
            case 0: value = x[rs1] == x[rs2]; break;
            case 1: value = x[rs1] != x[rs2]; break;
            case 4: value = (s32)x[rs1] < (s32)x[rs2]; break;
            case 5: value = (s32)x[rs1] >= (s32)x[rs2]; break;
            case 6: value = x[rs1] < x[rs2]; break;
            case 7: value = x[rs1] >= x[rs2]; break;
            default: abort();
            }
            if (value) next = pc + imm;
            break;
        case 0x6f:
            imm = sext((w >> 31 << 20) | (w >> 12 & 0xff) << 12
                | (w >> 20 & 1) << 11 | (w >> 21 & 0x3ff) << 1, 21);
            x[rd] = pc + 4;
            next = pc + imm;
            break;
        case 0x67:
            assert(f3 == 0);
            next = (x[rs1] + imm) & ~1u;
            x[rd] = pc + 4;
            break;
        default:
            fprintf(stderr, "unsupported RV32 instruction: %08x\n", w);
            abort();
        }
        x[0] = 0;
        pc = next;
    }
    assert(x[2] == STACK_ADDR + sizeof(stack));
    assert(x[8] == 0x12345678 && x[9] == 0x9abcdef0);
    assert(x[19] == 0x13572468 && x[20] == 0x24681357);
    return (u64)x[11] << 32 | x[10];
}

static void jit_setup(void)
{
    jit_free();
    rec.env.exec_one = EXEC_ADDR;
    rec.env.dirty = DIRTY_ADDR;
    for (unsigned k = 0; k < 8; k++) {
        if (k < 5)
            rec.env.load[k] = HELPER_ADDR + 16 * k;
        else
            rec.env.store[k - 5] = HELPER_ADDR + 16 * k;
    }
    assert(code_setup(code_buf, CODE_ADDR, sizeof(code_buf)));
    rec.env.blocks = BLOCKS_ADDR;
    rec.env.page_code = PAGES_ADDR;
    rec.env.budget = BUDGET_ADDR;
    rec.enter = sim_enter;
    rec.enabled = 1;
    flush_all();
}

static void setup_program(void)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};

    memset(&psxRegs, 0, sizeof(psxRegs));
    memset(&Config, 0, sizeof(Config));
    Config.cycle_multiplier = cycle_mult;
    psxCpu = &psxRec;
    assert(psxInt.Init() == 0);
    psxRegs.pc = program_pc;
    psxRegs.GPR.r[1] = 0x7fffffff;
    psxRegs.GPR.r[4] = 0x80020000;
    psxRegs.ptrs.intFetch = fetch_program;
    psxRegs.ptrs.psxM = ram;
    psxRegs.ptrs.psxR = bios;
    psxRegs.ptrs.psxH = hw_regs;
    memset(read_lut, 0xff, sizeof(read_lut));
    memset(write_lut, 0xff, sizeof(write_lut));
    memset(rlut32, 0xff, sizeof(rlut32));
    memset(wlut32, 0xff, sizeof(wlut32));
    for (unsigned s = 0; s < sizeof(segments) / sizeof(*segments); s++)
        for (u32 off = 0; off < 0x800000; off += 1u << PSXM_SHIFT) {
            u32 addr = segments[s] + off;
            read_lut[addr >> PSXM_SHIFT] = (uintptr_t)(ram + (off & 0x1fffff)) - addr;
            rlut32[addr >> PSXM_SHIFT] = RAM_ADDR + (off & 0x1fffff) - addr;
        }
    for (unsigned s = 0; s < 3; s++)
        for (u32 off = 0; off < 0x400000; off += 1u << PSXM_SHIFT) {
            u32 addr = segments[s] + 0x1fc00000 + off;

            read_lut[addr >> PSXM_SHIFT] = (uintptr_t)bios - addr;
            rlut32[addr >> PSXM_SHIFT] = BIOS_ADDR - addr;
        }
    psxRegs.ptrs.memRLUT = read_lut;
    psxRegs.ptrs.memWLUT = write_lut;
    test_mem_isolate = map_test_ram;
    map_test_ram(0);
    memset(hw_regs, 0, sizeof(hw_regs));
    psxRegs.CP0.n.SR = initial_sr;
    if (dma_irq_test) {
        psxRegs.GPR.r[4] = 0x1f8010f4;
        psxHu16ref(0x1074) = SWAP16(8);
    }
    psxRegs.biosBranchCheck = ~0;
    rec.env.bios_check = ~0;
    /* The frame ends at the first branch at or after stop_cycle. */
    psxRegs.interrupt = 1 << PSXINT_SIO;
    psxRegs.event_cycles[PSXINT_SIO] = stop_cycle;
    psxRegs.next_interupt = stop_cycle;
    psxRegs.psxNextCounter = 0x40000000;
    branch_calls = exception_calls = bios_hits = bios_jump_calls = rec_dirty = 0;
    event_hits = event_cycle = event_pc = 0;
    if (prepare)
        prepare();
}

/* Runs the loaded program with the interpreter, then with translated
   code through the dispatcher, and compares. before runs between setup
   and the translated run. */
static void run_check(u32 pc, unsigned exceptions, void (*before)(void))
{
    static u8 initial[sizeof(ram)], final[sizeof(ram)];
    psxRegisters expected;
    unsigned calls, hits, jumps, events;
    u32 ev_cycle, ev_pc;

    /* Data the programs read. */
    memcpy(ram + 0x20000, "\x34\x12\x00\x00\x80\x7f\xff\x80", 8);
    memcpy(initial, ram, sizeof(ram));
    program_pc = pc;
    setup_program();
    psxInt.Execute(&psxRegs);
    expected = psxRegs;
    memcpy(final, ram, sizeof(ram));
    calls = branch_calls;
    hits = bios_hits;
    jumps = bios_jump_calls;
    events = event_hits;
    ev_cycle = event_cycle;
    ev_pc = event_pc;
    assert(calls >= 1 && exception_calls == exceptions);
    psxInt.Shutdown();

    memcpy(ram, initial, sizeof(ram));
    setup_program();
    jit_setup();
    psxRegs.next_interupt = stop_cycle;
    if (before)
        before();
    rec_execute(&psxRegs);
    /* Generated code skips tests while no event is due. */
    assert(branch_calls >= 1 && branch_calls <= calls);
    assert(exception_calls == exceptions && bios_hits == hits);
    assert(bios_jump_calls == jumps);
    assert(event_hits == events && event_cycle == ev_cycle && event_pc == ev_pc);
    assert(!memcmp(&psxRegs.GPR, &expected.GPR, sizeof(expected.GPR)));
    assert(!memcmp(&psxRegs.CP0, &expected.CP0, sizeof(expected.CP0)));
    assert(!memcmp(ram, final, sizeof(ram)));
    assert(psxRegs.pc == expected.pc && psxRegs.cycle == expected.cycle);
    assert(psxRegs.subCycle == expected.subCycle && psxRegs.stop == expected.stop);
    assert(psxRegs.biuReg == expected.biuReg);
    assert(!psxRegs.dloadReg[0] && !psxRegs.dloadReg[1]);
    psxInt.Shutdown();
}

static void check_program(const u32 *src, unsigned count, u32 pc, unsigned exceptions)
{
    load_words(pc, src, count);
    run_check(pc, exceptions, NULL);
}

/* loop: lw v0, 0(a0); addiu v1, 1; bne v0, zero, loop; nop. The load reads
   RAM directly, so the loop stays in the block. */
static void check_load_loop(void)
{
    const u32 src[] = {0x8c820000, 0x24630001, 0x1440fffd, 0};

    stop_cycle = 500;
    helper_calls = 0;
    check_program(src, 4, 0x80010000, 0);
    /* RAM loads do not call the helper. */
    assert(helper_calls == 0);
    assert(psxRegs.GPR.r[2] == 0x1234 && psxRegs.GPR.r[3] > 50);
    assert(rec.stats.enters <= 2);
}

/* lb, lbu, lh, lhu of 0x80, 0x7f, 0x80ff; sb, sh; then b . */
static void check_load_extend(void)
{
    const u32 src[] = {
        0x80850004, 0x90860004, 0x84870006, 0x94880006, 0xa0850010,
        0xa4870012, 0x8c890010, 0x1000ffff, 0,
    };

    check_program(src, 9, 0x80010000, 0);
    assert(psxRegs.GPR.r[5] == 0xffffff80 && psxRegs.GPR.r[6] == 0x80);
    assert(psxRegs.GPR.r[7] == 0xffff80ff && psxRegs.GPR.r[8] == 0x80ff);
    assert(psxRegs.GPR.r[9] == 0x80ff0080);
}

static u32 unaligned_load_base;

static void prepare_unaligned_load(void)
{
    psxRegs.GPR.r[4] = unaligned_load_base;
    memcpy(ram + 0x20000, "\x01\x80\xff\x7f", 4);
}

/* LH/LHU clear bit 0; LW clears bits 0-1, in RAM and synthetic I/O. */
static void check_unaligned_load(int io, int slot)
{
    const u32 loads[] = {0x84820000, 0x94820000, 0x8c820000};

    unaligned_load_base = io ? IO_TIMER : 0x80020000;
    prepare = prepare_unaligned_load;
    stop_cycle = 100;
    for (unsigned k = 0; k < 3; k++)
        for (unsigned off = 1; off <= 3; off++) {
            u32 src[7], expected;
            unsigned n = 0;

            if (slot)
                src[n++] = 0x10000001; /* b to the nop after the load */
            src[n++] = loads[k] | off;
            src[n++] = 0;
            src[n++] = 0x00401821; /* addu v1, v0, zero */
            src[n++] = 0x1000ffff;
            src[n++] = 0;
            helper_calls = 0;
            check_program(src, n, 0x80010000, 0);
            if (io) {
                expected = ((slot + 1) * psxRegs.subCycleStep) >> 16;
                if (k < 2 && off >= 2)
                    expected |= 0x8000;
            } else
                expected = k == 2 ? 0x7fff8001 : off < 2 ? 0x8001 : 0x7fff;
            if (k == 0)
                expected = (s16)expected;
            assert(psxRegs.GPR.r[2] == expected && psxRegs.GPR.r[3] == expected);
            assert(helper_calls == (unsigned)io);
        }
    prepare = NULL;
}

/* Misaligned RAM stores keep their address, including in delay slots.
   The host stub does not test P4 unaligned PSRAM stores. */
static void check_unaligned_store(void)
{
    const u32 stores[] = {0xa4820001, 0xac820001, 0xac820002, 0xac820003};

    stop_cycle = 100;
    for (unsigned i = 0; i < sizeof(stores) / sizeof(*stores); i++)
        for (unsigned slot = 0; slot < 2; slot++) {
            u32 src[6] = {0x24021234, 0, 0, 0, 0, 0};
            unsigned n = 1;

            if (slot)
                src[n++] = 0x10000001;
            src[n++] = stores[i];
            src[n++] = 0x1000ffff;
            src[n++] = 0;
            helper_calls = 0;
            check_program(src, n, 0x80010000, 0);
            assert(helper_calls == 1);
        }
}

/* Only 0xfffe0130 writes BIU; rounding nearby stores would change it. */
static void check_biu_store(void)
{
    stop_cycle = 100;
    for (unsigned off = 0; off < 4; off++) {
        u32 src[] = {0x3c04fffe, 0x34840130 | off, 0x24021234,
            0xac820000, 0x1000ffff, 0};

        check_program(src, 6, 0x80010000, 0);
        assert(psxRegs.biuReg == (off ? 0 : 0x1234));
    }
}

static u32 bios_addr;

static void prepare_bios(void)
{
    memcpy(bios, "\x34\x12\xff\x80", 4);
    psxRegs.GPR.r[4] = bios_addr;
}

/* BIOS loads use the read LUT; all store widths must use the write LUT. */
static void check_bios_lut(void)
{
    const u32 addrs[] = {0x1fc00000, 0x9fc00000, 0xbfc00000, 0x1ff80000};
    const u32 src[] = {0x24021234, 0x8c830000, 0, 0xa0820000,
        0xa4820000, 0xac820000, 0x8c880000, 0, 0x1000ffff, 0};

    prepare = prepare_bios;
    stop_cycle = 100;
    for (unsigned i = 0; i < sizeof(addrs) / sizeof(*addrs); i++) {
        bios_addr = addrs[i];
        helper_calls = 0;
        check_program(src, 10, 0x80010000, 0);
        assert(psxRegs.GPR.r[3] == 0x80ff1234 && psxRegs.GPR.r[8] == 0x80ff1234);
        assert(!memcmp(bios, "\x34\x12\xff\x80", 4) && helper_calls == 3);
    }
    prepare = NULL;
}

/* MTC0 changes the write LUT while the same memory block stays cached. */
static void check_cache_isolation(void)
{
    const u32 addrs[] = {0x20000, 0x80020000, 0xa0020000};
    const u32 src[] = {0x8c880000, 0, 0xa0820008, 0xa482000a,
        0xac82000c, 0x10000001, 0};
    const u32 mtc0 = 0x40856000; /* mtc0 a1, Status */
    psxRegisters expected;
    u8 final[16];

    program_pc = 0x80010000;
    load_words(program_pc, src, 7);
    load_words(0x80011000, &mtc0, 1);
    stop_cycle = 10000;
    for (unsigned a = 0; a < sizeof(addrs) / sizeof(*addrs); a++)
        for (unsigned jit = 0; jit < 2; jit++) {
            u8 *body = NULL;
            u32 word;

            memset(ram + 0x20000, 0, 16);
            memcpy(ram + 0x20000, "\x34\x12\x00\x00", 4);
            setup_program();
            if (jit) {
                jit_setup();
                psxRegs.next_interupt = stop_cycle;
                assert(ram_word(program_pc, &word));
                body = compile(program_pc, word);
                assert(body);
            }
            for (unsigned phase = 0; phase < 3; phase++) {
                int blocked = phase == 1 && a < 2;
                u32 value = 0x1234 + phase * 0x1111;
                u32 stored = blocked ? 0x1234 : value;

                psxRegs.GPR.r[5] = phase == 1 ? 0x10000 : 0;
                psxRegs.pc = 0x80011000;
                execI(&psxRegs);
                assert((psxRegs.CP0.n.SR & 0x10000) == psxRegs.GPR.r[5]);
                psxRegs.GPR.r[2] = value;
                psxRegs.GPR.r[4] = addrs[a];
                psxRegs.pc = program_pc;
                helper_calls = 0;
                if (jit) {
                    assert(find_block(program_pc) == body);
                    run_block(&psxRegs, body);
                    assert(helper_calls == (blocked ? 3 : 0));
                } else {
                    do execI(&psxRegs);
                    while (psxRegs.pc != program_pc + sizeof(src));
                }
                assert(psxRegs.GPR.r[8] == 0x1234);
                assert(psxMemRead8(&psxRegs, addrs[a] + 8) == (u8)stored);
                assert(psxMemRead16(&psxRegs, addrs[a] + 10) == stored);
                assert(psxMemRead32(&psxRegs, addrs[a] + 12) == stored);
            }
            if (!jit) {
                expected = psxRegs;
                memcpy(final, ram + 0x20000, sizeof(final));
            } else {
                assert(!memcmp(&psxRegs.GPR, &expected.GPR, sizeof(expected.GPR)));
                assert(!memcmp(&psxRegs.CP0, &expected.CP0, sizeof(expected.CP0)));
                assert(!memcmp(final, ram + 0x20000, sizeof(final)));
                assert(psxRegs.pc == expected.pc && psxRegs.cycle == expected.cycle);
                assert(psxRegs.subCycle == expected.subCycle);
                jit_free();
            }
            psxInt.Shutdown();
        }
}

/* The block stores over its own addiu, then must run the new nop. */
static void check_self_store(void)
{
    const u32 src[] = {0x3c048001, 0xac800010, 0, 0, 0x24420001, 0x1000ffff, 0};

    check_program(src, 7, 0x80010000, 0);
    assert(psxRegs.GPR.r[2] == 0 && rec.stats.pages >= 1);
}

/* main: jal f; li a0, 5; addiu v1, 1; j main; nop.
   f, in another page: addu v0, a0; jr ra; addiu a1, 1. */
static void check_call(void)
{
    const u32 main_[] = {0x0c004400, 0x24040005, 0x24630001, 0x08004000, 0};
    const u32 f[] = {0x00441021, 0x03e00008, 0x24a50001};

    load_words(0x80010000, main_, 5);
    load_words(0x80011000, f, 3);
    stop_cycle = 3000;
    run_check(0x80010000, 0, NULL);
    assert(psxRegs.GPR.r[3] > 50 && psxRegs.GPR.r[2] == 5 * psxRegs.GPR.r[5]);
    /* JR finds the return block after its first translation. */
    assert(rec.stats.enters <= 6);
}

/* li t0, 10; loop: addiu v0, 1; bne v0, t0, loop; sw v0, 0(a0); b .; nop */
static void check_slot_store(void)
{
    const u32 src[] = {0x2408000a, 0x24420001, 0x1448fffe, 0xac820000,
        0x1000ffff, 0};

    stop_cycle = 200;
    check_program(src, 6, 0x80010000, 0);
    assert(psxRegs.GPR.r[2] == 10 && psxMemRead32(&psxRegs, 0x80020000) == 10);
}

/* li v0, n; loop: addiu v0, -1; bne v0, zero, loop; lw v1, 0(a0);
   addu a1, v1, zero; b .; nop. The addu after the loop sees the old v1. */
static void check_slot_load(u32 n)
{
    const u32 src[] = {0x24020000 | n, 0x2442ffff, 0x1440fffe, 0x8c830000,
        0x00602821, 0x1000ffff, 0};

    stop_cycle = 200;
    check_program(src, 7, 0x80010000, 0);
    assert(psxRegs.GPR.r[3] == 0x1234 && psxRegs.GPR.r[5] == (n > 1 ? 0x1234 : 0));
}

/* li v0, 10; loop: bne v0, zero, loop; addi v0, -1; b .; nop */
static void check_slot_addi(void)
{
    const u32 src[] = {0x2402000a, 0x1440ffff, 0x2042ffff, 0x1000ffff, 0};

    stop_cycle = 200;
    check_program(src, 5, 0x80010000, 0);
    assert(psxRegs.GPR.r[2] == 0xffffffff && rec.stats.enters <= 2);
}

/* r1 = 0x7fffffff. sub v1, zero, r1 does not overflow. add v0, r1, r1 in
   the delay slot of b +2 does; the interpreter restarts at the branch and
   raises the exception. Then sub t2, t0, t1 with t0 = INT_MIN, t1 = 1. */
static void check_overflow(void)
{
    const u32 slot[] = {0x10000002, 0x00211020, 0, 0x24050001};
    const u32 sub[] = {0x00011822, 0x24060001, 0x1000ffff, 0};
    const u32 sub_min[] = {0x3c088000, 0x24090001, 0x01095022, 0x1000ffff, 0};

    load_words(0x80010000, slot, 4);
    check_program(sub, 4, 0x80010010, 0);
    assert(psxRegs.GPR.r[3] == 0x80000001 && psxRegs.GPR.r[6] == 1);
    check_program(slot, 4, 0x80010000, 1);
    assert(psxRegs.pc == 0x80000080 && psxRegs.GPR.r[2] == 0);
    check_program(sub_min, 5, 0x80010020, 1);
    assert(psxRegs.pc == 0x80000080 && psxRegs.GPR.r[10] == 0);
}

/* A timer read, then 120 RAM loads; the timer's slow path is far from
   its access. */
static void check_far_slow(void)
{
    u32 src[128];
    unsigned n = 0;

    src[n++] = 0x3c041f80; /* lui a0, 0x1f80 */
    src[n++] = 0x34841100; /* ori a0, a0, 0x1100 */
    src[n++] = 0x3c058002; /* lui a1, 0x8002 */
    src[n++] = 0x8c880000; /* lw t0, 0(a0) */
    for (unsigned i = 0; i < 120; i++)
        /* lw t1, 0(a1) or lw t2, 4(a1) */
        src[n++] = i & 1 ? 0x8caa0004 : 0x8ca90000;
    src[n++] = 0x1000ffff; /* b . */
    src[n++] = 0;
    stop_cycle = 600;
    helper_calls = 0;
    check_program(src, n, 0x80010000, 0);
    assert(psxRegs.GPR.r[8] != 0 && helper_calls == 1);
}

/* Timer reads, cycle changes and an event scheduled by stores, also in
   delay slots. */
static const u32 io_prog[] = {
    0x3c041f80, /* lui a0, 0x1f80 */
    0x34841100, /* ori a0, a0, 0x1100 */
    0x8c850000, /* lw a1, 0(a0) */
    0x24020032, /* addiu v0, zero, 50 */
    0xac820004, /* sw v0, 4(a0) */
    0x8c860000, /* lw a2, 0(a0) */
    0x2402001e, /* addiu v0, zero, 30 */
    0xac820008, /* sw v0, 8(a0) */
    0x24030014, /* addiu v1, zero, 20 */
    0x2463ffff, /* loop: addiu v1, v1, -1 */
    0x8c880000, /* lw t0, 0(a0) */
    0x1460fffd, /* bne v1, zero, loop */
    0x01284821, /* addu t1, t1, t0 */
    0x10000002, /* b +2 */
    0x8c8a0000, /* lw t2, 0(a0) */
    0,
    0x10000002, /* b +2 */
    0xac820004, /* sw v0, 4(a0) */
    0,
    0x01405821, /* addu t3, t2, zero */
    0x1000ffff, /* b . */
    0,
};

static void check_io_cycles(void)
{
    stop_cycle = 400;
    check_program(io_prog, 22, 0x80010000, 0);
    assert(event_hits == 1 && psxRegs.GPR.r[6] - psxRegs.GPR.r[5] > 50);
}

/* MULT runs in the interpreter, then a timer read leaves the next event
   in place. The loop must still stop at the event. */
static void check_exec_budget(void)
{
    const u32 src[] = {
        0x3c041f80, /* lui a0, 0x1f80 */
        0x34841100, /* ori a0, a0, 0x1100 */
        0x24030028, /* addiu v1, zero, 40 */
        0x00630018, /* mult v1, v1 */
        0x8c850000, /* lw a1, 0(a0) */
        0x2463ffff, /* loop: addiu v1, v1, -1 */
        0x1460fffe, /* bne v1, zero, loop */
        0,
        0x1000ffff, /* b . */
        0,
    };

    for (stop_cycle = 30; stop_cycle < 90; stop_cycle += 7)
        check_program(src, 10, 0x80010000, 0);
}

/* The same programs with integer and fractional cycle steps. */
static void check_cycle_mult(void)
{
    static const int mults[] = {100, 133, 175, 200, 350};
    const u32 loop[] = {0x8c820000, 0x24630001, 0x1440fffd, 0};

    for (unsigned i = 0; i < sizeof(mults) / sizeof(*mults); i++) {
        cycle_mult = mults[i];
        check_io_cycles();
        stop_cycle = 500;
        check_program(loop, 4, 0x80010100, 0);
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
}

static u32 wrap_base;

static void prepare_wrap(void)
{
    psxRegs.cycle = psxRegs.psxNextsCounter = wrap_base;
}

/* The cycle counter wraps while the program runs, before and after the
   scheduled event. */
static void check_cycle_wrap(void)
{
    static const u32 bases[] = {0xffffff00, 0xffffffa0};

    load_words(0x80010000, io_prog, 22);
    prepare = prepare_wrap;
    for (unsigned i = 0; i < sizeof(bases) / sizeof(*bases); i++) {
        wrap_base = bases[i];
        stop_cycle = wrap_base + 400;
        run_check(0x80010000, 0, NULL);
        assert(event_hits == 1 && psxRegs.cycle < 0x1000);
    }
    prepare = NULL;
}

/* MFLO right after MULT waits for the result; later ones do not. */
static void check_muldiv_stall(void)
{
    const u32 src[] = {
        0x240204d2, /* addiu v0, zero, 1234 */
        0x2403004d, /* addiu v1, zero, 77 */
        0x00430018, /* mult v0, v1 */
        0x00002812, /* mflo a1 */
        0x24060001, /* addiu a2, zero, 1 */
        0x00430018, /* mult v0, v1 */
        0, 0,
        0x00003812, /* mflo a3 */
        0x0043001a, /* div v0, v1 */
        0x00004010, /* mfhi t0 */
        0x1000ffff, /* b . */
        0,
    };

    stop_cycle = 300;
    check_program(src, 13, 0x80010000, 0);
    assert(psxRegs.GPR.r[5] == 1234 * 77 && psxRegs.GPR.r[8] == 1234 % 77);
}

/* Runs the load loop, changes subCycleStep as a state load does, and
   continues with the new step. */
static void run_step_change(int jit, psxRegisters *out)
{
    setup_program();
    if (jit) {
        jit_setup();
        psxRegs.next_interupt = stop_cycle;
    }
    (jit ? psxRec.Execute : psxInt.Execute)(&psxRegs);
    psxRegs.subCycleStep = 0x20000;
    psxRegs.stop = 0;
    psxRegs.interrupt |= 1 << PSXINT_SIO;
    psxRegs.event_cycles[PSXINT_SIO] = psxRegs.next_interupt = stop_cycle + 300;
    stop_cycle += 300;
    (jit ? psxRec.Execute : psxInt.Execute)(&psxRegs);
    stop_cycle -= 300;
    *out = psxRegs;
    psxInt.Shutdown();
}

static void check_step_change(void)
{
    const u32 loop[] = {0x8c820000, 0x24630001, 0x1440fffd, 0};
    psxRegisters a, b;

    load_words(0x80010000, loop, 4);
    memcpy(ram + 0x20000, "\x34\x12\x00\x00", 4);
    program_pc = 0x80010000;
    stop_cycle = 300;
    run_step_change(0, &a);
    run_step_change(1, &b);
    assert(!memcmp(&a.GPR, &b.GPR, sizeof(a.GPR)) && a.pc == b.pc);
    assert(a.cycle == b.cycle && a.subCycle == b.subCycle);
}

static void prepare_replay(void)
{
    psxRegs.GPR.r[31] = 0x80011000;
}

/* Overflow must preserve a branch's original link-register operand. */
static void check_replay_link(void)
{
    const u32 branches[] = {0x03e0f809, 0x07f00003, 0x07f10003};
    const u32 targets[] = {0x80011000, 0x00010010, 0x00010008};

    prepare = prepare_replay;
    for (unsigned i = 0; i < sizeof(branches) / sizeof(*branches); i++) {
        const u32 src[] = {branches[i], 0x00211020};

        check_program(src, 2, 0x00010000, 1);
        assert(psxRegs.CP0.n.Target == targets[i]);
        assert(psxRegs.CP0.n.EPC == 0x00010000);
        assert(psxRegs.CP0.n.Cause >> 30 == (i == 2 ? 2 : 3));
    }
    prepare = NULL;
}

static void check_exception_state(void)
{
    const u32 branch[] = {0x10000002, 0x00211020, 0, 0};
    const u32 plain[] = {0x00211020};

    for (unsigned bev = 0; bev < 2; bev++) {
        initial_sr = 0x15 | (bev << 22);
        check_program(plain, 1, 0x80010000, 1);
        assert(psxRegs.CP0.n.Cause == (R3000E_Ov << 2));
        assert(psxRegs.CP0.n.EPC == 0x80010000);
        assert(psxRegs.CP0.n.SR == (0x14 | (bev << 22)));
        assert(psxRegs.pc == (bev ? 0xbfc00180 : 0x80000080));

        check_program(branch, 4, 0x80010000, 1);
        assert(psxRegs.CP0.n.Cause == (0xc0000000u | (R3000E_Ov << 2)));
        assert(psxRegs.CP0.n.EPC == 0x80010000);
        assert(psxRegs.CP0.n.Target == 0x8001000c);
        assert(psxRegs.CP0.n.SR == (0x14 | (bev << 22)));
        assert(psxRegs.pc == (bev ? 0xbfc00180 : 0x80000080));
    }
}

static void prepare_load_irq(void)
{
    psxRegs.GPR.r[4] = 0x80020000;
    psxHu16ref(0x1070) = SWAP16(8);
}

static void irq_due(void)
{
    psxRegs.next_interupt = 0;
}

/* b +3; lw v1, 0(a0) with an IRQ due. The handler at 0x80000080 copies
   v1 before the load is applied. */
static void check_load_irq(void)
{
    const u32 src[] = {0x10000003, 0x8c830000, 0, 0, 0, 0x1000ffff, 0};
    const u32 handler[] = {0x00602821, 0x1000ffff, 0};

    load_words(0x80000080, handler, 3);
    load_words(0x80010000, src, 7);
    dma_irq_test = irq_continue = 1;
    initial_sr = 0x401;
    prepare = prepare_load_irq;
    stop_cycle = 100;
    run_check(0x80010000, 1, irq_due);
    prepare = NULL;
    assert(psxRegs.GPR.r[5] == 0 && psxRegs.GPR.r[3] == 0x1234);
}

/* b +0x40; lw v1, 0(a0). The target nop does not read v1 when A is
   translated, then becomes addu a1, v1, zero. */
static void compile_lookahead(void)
{
    u32 *c = (u32 *)ram + 0x10100 / 4;
    u32 word;

    *c = 0;
    assert(ram_word(0x80010000, &word) && compile(0x80010000, word));
    assert(rec.guest_words == 2 && rec.covered_words == 65);
    *c = 0x00602821;
    psxRec.Clear(0x80010100, 1);
}

static void check_lookahead(void)
{
    const u32 src[] = {0x1000003f, 0x8c830000};
    const u32 c[] = {0x00602821, 0x1000ffff, 0};

    load_words(0x80010000, src, 2);
    load_words(0x80010100, c, 3);
    stop_cycle = 100;
    run_check(0x80010000, 0, compile_lookahead);
    assert(psxRegs.GPR.r[5] == 0);
}

/* A code-space cut after a load still depends on its next instruction. */
static void check_load_coverage(void)
{
    const u32 src[] = {0x8c820000, 0};
    struct rv32rec_exit exits[RV32REC_MAX_EXITS];
    unsigned words, covered, nexits;
    size_t room = RV32REC_BODY + RV32REC_INSN_ROOM, size;

    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    size = rv32rec_translate(rec.code_start, room, &rec.env, program_pc,
        src, 2, &words, &covered, exits, &nexits);
    assert(size <= room && words == 1 && covered == 2);
    assert(nexits == 1 && exits[0].target == program_pc + 4 && !exits[0].check);
    jit_free();
    psxInt.Shutdown();
}

static void prepare_hle(void)
{
    psxRegs.GPR.r[31] = 0x80011000;
    psxRegs.biosBranchCheck = 0x80011000;
}

static void compile_hle(void)
{
    u32 word;

    assert(ram_word(0x80011000, &word) && compile(0x80011000, word));
}

/* jr ra to the HLE vsync check, with a block there. */
static void check_jr_hle(void)
{
    const u32 src[] = {0x03e00008, 0};
    const u32 b[] = {0x24020001, 0x1000ffff, 0};

    load_words(0x80011000, b, 3);
    load_words(0x80010000, src, 2);
    prepare = prepare_hle;
    stop_cycle = 100;
    run_check(0x80010000, 0, compile_hle);
    prepare = NULL;
    assert(bios_hits == 1 && psxRegs.GPR.r[2] == 0);
}

static void prepare_bios_jump(void)
{
    psxRegs.GPR.r[4] = program_pc;
    psxRegs.GPR.r[31] = 0x800000a0;
    psxRegs.biosFuncsHooked = 1;
}

/* A delay-slot store invalidates the jump's own block. Only JR calls
   the BIOS hook; JALR does not. */
static void check_jr_store_hook(void)
{
    const u32 jumps[] = {0x03e00008, 0x03e00009};

    prepare = prepare_bios_jump;
    for (unsigned i = 0; i < sizeof(jumps) / sizeof(*jumps); i++) {
        const u32 src[] = {jumps[i], 0xac800000};

        check_program(src, 2, 0x80010000, 0);
        assert(bios_jump_calls == (i == 0));
        assert(psxRegs.GPR.r[6] == (i == 0 ? 0x55 : 0));
        assert(rec.stats.pages > 0);
    }
    prepare = NULL;
}

static void prepare_irq_hle(void)
{
    prepare_hle();
    psxHu16ref(0x1070) = SWAP16(8);
}

/* An IRQ at the HLE check changes pc before the HLE check runs. */
static void check_irq_hle(void)
{
    const u32 src[] = {0x03e00008, 0};
    const u32 b[] = {0x24020001, 0x1000ffff, 0};

    load_words(0x80011000, b, 3);
    load_words(0x80010000, src, 2);
    dma_irq_test = 1;
    initial_sr = 0x401;
    prepare = prepare_irq_hle;
    stop_cycle = 100;
    run_check(0x80010000, 1, compile_hle);
    prepare = NULL;
    assert(bios_hits == 0 && psxRegs.GPR.r[2] == 0);
    assert(psxRegs.pc == 0x80000080 && psxRegs.CP0.n.EPC == 0x80011000);
    assert(psxRegs.CP0.n.Cause == 0x400 && psxRegs.CP0.n.SR == 0x404);
}

/* Returns the link from slots for target, or NULL. */
static struct link *find_link(u32 target, int check)
{
    for (u32 i = 0; i < rec.link_used; i++)
        if (rec.links[i].target == target && rec.links[i].check == check
            && rec.blocks[rec.links[i].from_word] == rec.links[i].from)
            return &rec.links[i];
    return NULL;
}

/* Returns where a linked slot jumps. */
static u32 slot_dest(const struct link *l)
{
    u32 w = rd32(l->slot), addr = code_addr(l->slot);

    if ((w & 0x7f) == 0x6f)
        return addr + sext((w >> 31 << 20) | (w >> 12 & 0xff) << 12
            | (w >> 20 & 1) << 11 | (w >> 21 & 0x3ff) << 1, 21);
    assert((w & 0x7f) == 0x37);
    return (w & 0xfffff000) + sext(rd32(l->slot + 4) >> 20, 12);
}

/* A: addiu v0, 1; j B; nop. B, in another page: addiu v1, 1; j A; nop. */
static const u32 prog_a[] = {0x24420001, 0x08004400, 0};
static const u32 prog_b[] = {0x24630001, 0x08004000, 0};

static void load_pages(void)
{
    load_words(0x80010000, prog_a, 3);
    load_words(0x80011000, prog_b, 3);
    stop_cycle = 2000;
}

static void check_linked_pair(void)
{
    struct link *ab = find_link(0x80011000, 1), *ba = find_link(0x80010000, 1);

    assert(ab && ab->linked && ba && ba->linked);
    assert(slot_dest(ab) == code_addr(find_block(0x80011000)) - (RV32REC_BODY - RV32REC_CHECK));
    assert(slot_dest(ba) == code_addr(find_block(0x80010000)) - (RV32REC_BODY - RV32REC_CHECK));
}

/* Places B more than 1 MiB after A. */
static void compile_far(void)
{
    u32 word;

    assert(ram_word(0x80010000, &word) && compile(0x80010000, word));
    rec.code_ptr += 3 << 19;
    assert(ram_word(0x80011000, &word) && compile(0x80011000, word));
}

static void check_far(void)
{
    load_pages();
    run_check(0x80010000, 0, compile_far);
    check_linked_pair();
    assert((rd32(find_link(0x80011000, 1)->slot) & 0x7f) == 0x37);
    assert((rd32(find_link(0x80010000, 1)->slot) & 0x7f) == 0x37);
}

static void check_unlink(void)
{
    struct link *ab;
    u32 v0, v1;

    load_pages();
    run_check(0x80010000, 0, NULL);
    check_linked_pair();
    /* A loop of A and B returns only once, for the frame end. */
    assert(rec.stats.enters <= 3 && rec.stats.links == 2);
    ab = find_link(0x80011000, 1);

    /* addiu v1, 2 in B; the write drops B and A's link to it. */
    ((u32 *)ram)[0x11000 / 4] = 0x24630002;
    psxRec.Clear(0x80011000, 1);
    assert(!ab->linked && rd32(ab->slot) == 0x00048067 /* jalr zero, 0(s1) */);
    assert(!find_block(0x80011000) && find_block(0x80010000));

    v0 = psxRegs.GPR.r[2];
    v1 = psxRegs.GPR.r[3];
    psxRegs.stop = 0;
    stop_cycle += 2000;
    psxRegs.event_cycles[PSXINT_SIO] = stop_cycle;
    psxRegs.next_interupt = stop_cycle;
    rec_execute(&psxRegs);
    check_linked_pair();
    v0 = psxRegs.GPR.r[2] - v0;
    v1 = psxRegs.GPR.r[3] - v1;
    assert(v0 > 100 && (v1 == 2 * v0 || v1 == 2 * v0 - 2 || v1 == 2 * v0 + 2));
}

static void compile_at(u32 pc)
{
    u32 word;

    assert(ram_word(pc, &word) && compile(pc, word));
}

/* B: j A. A: j C. C: addiu v0, 10; b C. */
static const u32 alias_a[] = {0x08004800, 0};
static const u32 alias_b[] = {0x08004000, 0};
static const u32 alias_c[] = {0x2442000a, 0x1000fffe, 0};

/* Replacing A by its mirror must unlink B before C is modified. */
static void compile_alias(void)
{
    u32 *c = (u32 *)ram + 0x12000 / 4;

    *c = 0x24420001;
    compile_at(0x80010000);
    compile_at(0x80012000);
    compile_at(0x80011000);
    assert(find_link(0x80012000, 1)->linked && find_link(0x80010000, 1)->linked);
    compile_at(0xa0010000);
    *c = alias_c[0];
    psxRec.Clear(0x80012000, 1);
}

static void check_alias(void)
{
    load_words(0x80010000, alias_a, 2);
    load_words(0x80011000, alias_b, 2);
    load_words(0x80012000, alias_c, 3);
    stop_cycle = 30;
    run_check(0x80011000, 0, compile_alias);
    assert(psxRegs.GPR.r[2] % 10 == 0);
}

/* 200 x addiu v0, 1; b start; nop. The 128-instruction cut links to the
   next body, so no branch test runs there. */
static void check_fallthrough(void)
{
    u32 src[202];
    struct link *l;

    for (unsigned i = 0; i < 200; i++)
        src[i] = 0x24420001;
    src[200] = 0x1000ff37;
    src[201] = 0;
    load_words(0x80010000, src, 202);
    stop_cycle = 3000;
    run_check(0x80010000, 0, NULL);
    l = find_link(0x80010000 + 4 * RV32REC_BLOCK_INSNS, 0);
    assert(l && l->linked);
    assert(slot_dest(l) == code_addr(find_block(0x80010000 + 4 * RV32REC_BLOCK_INSNS)));
    l = find_link(0x80010000, 1);
    assert(l && l->linked);
}

static void check_irq_scheduling(void)
{
    static const struct {
        u32 sr;
        int pending, cause, due;
    } cases[] = {
        {0,     0, 0, 0},
        {0,     1, 1, 0},
        {0,     1, 0, 1},
        {0,     0, 1, 1},
        {1,     1, 1, 0},
        {0x400, 1, 1, 0},
        {0x401, 1, 1, 1},
        {0x401, 0, 0, 0},
    };
    const u32 nop = 0;

    load_words(0x80010000, &nop, 1);
    program_pc = 0x80010000;
    stop_cycle = 100;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        setup_program();
        psxHu16ref(0x1070) = SWAP16(cases[i].pending ? 8 : 0);
        psxHu16ref(0x1074) = SWAP16(8);
        psxRegs.CP0.n.SR = cases[i].sr;
        psxRegs.CP0.n.Cause = cases[i].cause ? 0x400 : 0;
        exec_one(&psxRegs, 0);
        assert(psxRegs.next_interupt == (cases[i].due ? psxRegs.cycle : stop_cycle));
        /* Cause changes at the branch test, not inside exec_one. */
        assert(psxRegs.CP0.n.Cause == (cases[i].cause ? 0x400 : 0));
        if (cases[i].due && cases[i].sr == 0) {
            branch_test(&psxRegs);
            assert(psxRegs.CP0.n.Cause == (cases[i].pending ? 0x400 : 0));
        }
        psxInt.Shutdown();
    }
}

static void check_load_entry_irq(void)
{
    const u32 store = 0xac820000; /* sw v0, 0(a0) */
    const u32 sr[] = {0, 0x401};

    load_words(0x80010000, &store, 1);
    program_pc = 0x80010000;
    stop_cycle = 100;
    dma_irq_test = 1;
    /* Stop inside the write to inspect scheduling before block lookup. */
    stop_after_dma_write = 1;
    for (unsigned i = 0; i < sizeof(sr) / sizeof(*sr); i++) {
        initial_sr = sr[i];
        setup_program();
        psxRegs.GPR.r[2] = 0x8000;
        psxRegs.dloadReg[0] = 9;
        psxRegs.dloadVal[0] = 0x1234;
        jit_setup();
        psxRegs.next_interupt = stop_cycle;
        psxRec.Execute(&psxRegs);
        jit_free();

        assert(psxRegs.stop && psxRegs.pc == program_pc + 4);
        assert(!psxRegs.dloadReg[0] && !psxRegs.dloadReg[1]);
        assert(psxRegs.GPR.r[9] == 0x1234);
        assert(psxHu32(0x1070) & 8);
        assert(psxRegs.cycle < stop_cycle);
        assert(psxRegs.next_interupt == psxRegs.cycle);
        assert(!(psxRegs.CP0.n.Cause & 0x400));
        assert(branch_calls == 0 && exception_calls == 0);
        psxInt.Shutdown();
    }
    stop_after_dma_write = 0;
}

static void mark_word(u32 word)
{
    rec.blocks[word] = code_addr(rec.code);
    rec.code_bits[word / 32] |= 1u << (word % 32);
    rec.page_code[word / PAGE_WORDS] = 1;
}

static void check_clear(void)
{
    const u32 mirrors[] = {0, 0x200000, 0x80000000, 0xa0000000};
    const u32 sizes[] = {RAM_WORDS, UINT32_MAX};

    jit_setup();
    for (u32 off = 0; off < 4; off++) {
        flush_all();
        mark_word(0xffc / 4);
        mark_word(0x1000 / 4);
        mark_word(0x2000 / 4);
        psxRec.Clear(0xffc + off, 1);
        assert(!rec.blocks[0xffc / 4]);
        assert(!rec.blocks[0x1000 / 4] == (off != 0));
        assert(rec.blocks[0x2000 / 4]);
    }
    for (unsigned m = 0; m < sizeof(mirrors) / sizeof(*mirrors); m++) {
        flush_all();
        mark_word(RAM_WORDS - 1);
        mark_word(0);
        mark_word(0x1000 / 4);
        psxRec.Clear(mirrors[m] + 0x1ffffc, 2);
        assert(!rec.blocks[RAM_WORDS - 1]);
        assert(!rec.blocks[0]);
        assert(rec.blocks[0x1000 / 4]);
    }
    flush_all();
    mark_word(0);
    rec_dirty = 0;
    psxRec.Clear(0, 0);
    psxRec.Clear(0x1fc00000, 1);
    assert(rec.blocks[0] && rec_dirty == 0);
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(*sizes); s++) {
        flush_all();
        for (u32 page = 0; page < PAGES; page++) mark_word(page * PAGE_WORDS);
        psxRec.Clear(0x103, sizes[s]);
        for (u32 page = 0; page < PAGES; page++)
            assert(!rec.blocks[page * PAGE_WORDS]);
    }
    jit_free();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "clear")) {
        check_clear();
    } else if (!strcmp(argv[1], "branch_loop")) {
        /* li v0, 20; loop: addiu v0, -1; bne v0, zero, loop; addiu v1, 1;
           b .; nop */
        const u32 src[] = {0x24020014, 0x2442ffff, 0x1440fffe, 0x24630001,
            0x1000ffff, 0};
        stop_cycle = 300;
        check_program(src, 6, 0x80010000, 0);
        assert(psxRegs.GPR.r[2] == 0 && psxRegs.GPR.r[3] == 20);
        assert(psxRegs.cycle >= 300 && branch_calls == 1);
    } else if (!strcmp(argv[1], "branch_forward")) {
        /* Not taken with link, not taken, taken over one, J, then b . */
        const u32 src[] = {0x04100002, 0x24020001, 0x24030002, 0x10430002,
            0x24050005, 0x14430002, 0x24060006, 0x24070007, 0x0800400a, 0,
            0x1000ffff, 0};
        stop_cycle = 100;
        check_program(src, 12, 0x80010000, 0);
        assert(psxRegs.GPR.r[31] == 0x80010008 && psxRegs.GPR.r[5] == 5);
        assert(psxRegs.GPR.r[6] == 6 && psxRegs.GPR.r[7] == 0);
    } else if (!strcmp(argv[1], "branch_slot_fallback")) {
        /* li v0, 3; b +2; mult v0, v0; li a3, 7; b .; nop */
        const u32 src[] = {0x24020003, 0x10000002, 0x00420018, 0x24070007,
            0x1000ffff, 0};
        stop_cycle = 200;
        check_program(src, 6, 0x80010000, 0);
        assert(psxRegs.GPR.n.lo == 9 && psxRegs.GPR.r[7] == 0);
    } else if (!strcmp(argv[1], "irq_cause") || !strcmp(argv[1], "irq_enabled")) {
        /* Force DMA IRQ; branch; read Cause into v1; copy v1 into a1; b . */
        const u32 src[] = {0x34028000, 0xac820000, 0x10000001, 0,
            0x40036800, 0, 0x24650000, 0x1000ffff, 0};
        dma_irq_test = 1;
        initial_sr = !strcmp(argv[1], "irq_enabled") ? 0x401 : 0;
        stop_cycle = 50;
        check_program(src, 9, 0x80010000, initial_sr != 0);
        assert(psxRegs.CP0.n.Cause & 0x400);
        if (initial_sr)
            assert(psxRegs.pc == 0x80000080 && exception_calls == 1);
        else
            assert(psxRegs.GPR.r[3] == 0x400 && psxRegs.GPR.r[5] == 0x400);
    } else if (!strcmp(argv[1], "slot_addi")) {
        check_slot_addi();
    } else if (!strcmp(argv[1], "overflow")) {
        check_overflow();
    } else if (!strcmp(argv[1], "far_slow")) {
        check_far_slow();
    } else if (!strcmp(argv[1], "io_cycles")) {
        check_io_cycles();
    } else if (!strcmp(argv[1], "exec_budget")) {
        check_exec_budget();
    } else if (!strcmp(argv[1], "cycle_mult")) {
        check_cycle_mult();
    } else if (!strcmp(argv[1], "cycle_wrap")) {
        check_cycle_wrap();
    } else if (!strcmp(argv[1], "muldiv_stall")) {
        check_muldiv_stall();
    } else if (!strcmp(argv[1], "step_change")) {
        check_step_change();
    } else if (!strcmp(argv[1], "replay_link")) {
        check_replay_link();
    } else if (!strcmp(argv[1], "load_irq")) {
        check_load_irq();
    } else if (!strcmp(argv[1], "load_lookahead")) {
        check_lookahead();
    } else if (!strcmp(argv[1], "load_coverage")) {
        check_load_coverage();
    } else if (!strcmp(argv[1], "jr_hle")) {
        check_jr_hle();
    } else if (!strcmp(argv[1], "jr_store_hook")) {
        check_jr_store_hook();
    } else if (!strcmp(argv[1], "irq_hle")) {
        check_irq_hle();
    } else if (!strcmp(argv[1], "exception_state")) {
        check_exception_state();
    } else if (!strcmp(argv[1], "call")) {
        check_call();
    } else if (!strcmp(argv[1], "slot_store")) {
        check_slot_store();
    } else if (!strcmp(argv[1], "slot_load")) {
        check_slot_load(1);
        check_slot_load(3);
    } else if (!strcmp(argv[1], "load_loop")) {
        check_load_loop();
    } else if (!strcmp(argv[1], "load_extend")) {
        check_load_extend();
    } else if (!strcmp(argv[1], "unaligned_load")) {
        check_unaligned_load(0, 0);
    } else if (!strcmp(argv[1], "unaligned_load_slot")) {
        check_unaligned_load(0, 1);
    } else if (!strcmp(argv[1], "unaligned_io_load")) {
        check_unaligned_load(1, 0);
    } else if (!strcmp(argv[1], "unaligned_io_load_slot")) {
        check_unaligned_load(1, 1);
    } else if (!strcmp(argv[1], "unaligned_store")) {
        check_unaligned_store();
    } else if (!strcmp(argv[1], "biu_store")) {
        check_biu_store();
    } else if (!strcmp(argv[1], "bios_lut")) {
        check_bios_lut();
    } else if (!strcmp(argv[1], "cache_isolation")) {
        check_cache_isolation();
    } else if (!strcmp(argv[1], "self_store")) {
        check_self_store();
    } else if (!strcmp(argv[1], "link_far")) {
        check_far();
    } else if (!strcmp(argv[1], "link_unlink")) {
        check_unlink();
    } else if (!strcmp(argv[1], "link_alias")) {
        check_alias();
    } else if (!strcmp(argv[1], "link_fallthrough")) {
        check_fallthrough();
    } else if (!strcmp(argv[1], "irq_scheduling")) {
        check_irq_scheduling();
    } else if (!strcmp(argv[1], "load_entry_irq")) {
        check_load_entry_irq();
    } else if (!strcmp(argv[1], "load_branch")) {
        /* lw r1, 0(a0); nop; loop: beq zero, zero, loop; nop */
        const u32 src[] = {0x8c810000, 0, 0x1000ffff, 0};
        check_program(src, 4, 0x80010000, 0);
        assert(psxRegs.pc == 0x80010008 && psxRegs.cycle == 7);
    } else if (!strcmp(argv[1], "load_continue")) {
        /* Consume the loaded value, then execute native code after fallback. */
        const u32 src[] = {0x8c810000, 0, 0x24220001, 0x24030007, 0x1000ffff, 0};
        check_program(src, 6, 0x80010000, 0);
        assert(psxRegs.GPR.r[2] == 0x1235 && psxRegs.GPR.r[3] == 7);
    } else if (!strcmp(argv[1], "load_cancel")) {
        /* The delay slot overwrites r1, so execI returns before the expected pc. */
        const u32 src[] = {0x8c810000, 0x24010007, 0x24220001, 0x1000ffff, 0};
        check_program(src, 5, 0x80010000, 0);
        assert(psxRegs.GPR.r[1] == 7 && psxRegs.GPR.r[2] == 8);
    } else if (!strcmp(argv[1], "stop")) {
        /* Overflow at 0x8000007c: the exception vector equals the next pc. */
        const u32 src[] = {0x20210001, 0x24020001};
        check_program(src, 2, 0x8000007c, 1);
        assert(psxRegs.pc == 0x80000080 && psxRegs.GPR.r[2] == 0);
    } else {
        abort();
    }
    return 0;
}
