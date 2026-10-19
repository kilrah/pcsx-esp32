/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>

/* Includes the dispatcher and private block metadata. */
#include "../../components/pcsx/rv32rec/rv32rec.c"
#include "../../components/pcsx/rv32rec/rv32rec_contract.h"
#include "../../components/pcsx/rv32rec/rv32rec_rvc.h"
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
static int dma_irq_test, stop_after_dma_write, irq_continue, syscall_test;
/* Stores to DMA6 CHCR and BCR go to the core (check_gte_refresh()) */
static int dma6_test;
static int sw_irq_test, any_exc_test;
static u32 initial_sr;
static int disable_stalls;
static unsigned bios_hits, bios_jump_calls;
static int cycle_mult = CYCLE_MULT_DEFAULT;
/* Test I/O: reads return the cycle; writes add to the cycle, as DMA
   transfers do, or schedule an event. */
enum { IO_TIMER = 0x1f801100, IO_BUMP = 0x1f801104, IO_EVENT = 0x1f801108 };
/* 8- and 16-bit writes here add 7 cycles, as a DMA start can. */
enum { IO_BUMP_SMALL = 0x1f801300 };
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
    if (any_exc_test) {
    } else if (sw_irq_test) {
        assert((code & 0x7c) == 0);
    } else if (syscall_test) {
        assert((code & 0x7c) == (R3000E_Syscall << 2) || code == 0
            || (code & 0x7c) == (R3000E_Bp << 2));
    } else if (dma_irq_test && code == 0) {
        /* Without irq_continue, the frame stops at the IRQ. */
        if (!irq_continue)
            psxRegs.stop = 1;
    } else
        assert((code & 0x7c) == (R3000E_Ov << 2) || (code & 0x7c) == (R3000E_CpU << 2));
    exception_calls++;
    test_core_exception(code, bdt, cp0);
}

/* Runs at each branch test before the checks below. */
static void (*branch_hook)(psxRegisters *regs);
/* TEST_EVENT runs and the frame stop, as cycle, subCycle and pc */
static u32 ev_trace[64][3];
static unsigned ev_n;

static void ev_note(const psxRegisters *regs)
{
    if (ev_n < 64) {
        ev_trace[ev_n][0] = regs->cycle;
        ev_trace[ev_n][1] = regs->subCycle;
        ev_trace[ev_n++][2] = regs->pc;
    }
}

void psxBranchTest(psxRegisters *regs)
{
    branch_calls++;
    if (branch_hook)
        branch_hook(regs);
    if ((regs->interrupt & (1 << TEST_EVENT))
        && (s32)(regs->cycle - regs->event_cycles[TEST_EVENT]) >= 0) {
        event_hits++;
        event_cycle = regs->cycle;
        event_pc = regs->pc;
        ev_note(regs);
    }
    test_core_branch(regs);
    if ((s32)(regs->cycle - stop_cycle) >= 0 && !regs->stop) {
        regs->stop = 1;
        ev_note(regs);
    }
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

/* Accesses outside RAM while io_logging is set: 32-bit reads (write 0)
   and writes of 1, 2 or 4 bytes */
static struct io_access { u32 addr, value, cycle, write; } io_log[64];
static unsigned io_n;
static int io_logging;

static void io_note(psxRegisters *regs, u32 addr, u32 value, int write)
{
    if (!io_logging || (addr & 0x1fffffff) < 0x800000)
        return;
    assert(io_n < 64);
    io_log[io_n++] = (struct io_access){addr, value, regs->cycle, write};
}

/* The scratchpad bytes for an access of size bytes, as psxmem.c maps
   them: three mirrors, offsets below 0x400, the low address bits below
   the size ignored */
static u8 *scratch(psxRegisters *regs, u32 addr, u32 size)
{
    u32 t = addr >> 16;

    if ((t == 0x1f80 || t == 0x9f80 || t == 0xbf80) && (addr & 0xffff) < 0x400)
        return regs->ptrs.psxH + (addr & (0x400 - size));
    return NULL;
}

/* LUT access and BIU writes follow psxmem.c. memcpy permits unaligned
   stores without undefined host accesses. */
u8 psxMemRead8(psxRegisters *regs, u32 addr)
{
    u8 *p;

    if (psxm_(&p, regs, addr, 0) || (p = scratch(regs, addr, 1)))
        return *p;
    return 0xff;
}

u16 psxMemRead16(psxRegisters *regs, u32 addr)
{
    u8 *p;
    u16 v = 0xffff;

    if (addr == IO_TIMER)
        return regs->cycle;
    if (addr == IO_TIMER + 2)
        return regs->cycle | 0x8000;
    if (psxm_(&p, regs, addr, 0) || (p = scratch(regs, addr, 2)))
        memcpy(&v, p, 2);
    return v;
}

u32 psxMemRead32(psxRegisters *regs, u32 addr)
{
    u8 *p;
    u32 v = 0xffffffff;

    if (addr == IO_TIMER)
        v = regs->cycle;
    else if (addr == 0xfffe0130)
        v = regs->biuReg;
    else if (psxm_(&p, regs, addr, 0) || (p = scratch(regs, addr, 4)))
        memcpy(&v, p, 4);
    else if ((addr & 0x7fffffff) == 0x1f801814 || addr == 0xbf801814)
        v = psxHwRead32(regs, addr);
    io_note(regs, addr, v, 0);
    return v;
}

/* The test stop at DMA ICR for byte and halfword writes, which have no
   ICR effect here */
static void icr_stop(psxRegisters *regs, u32 addr)
{
    if (dma_irq_test && stop_after_dma_write && (addr & ~3) == 0x1f8010f4)
        regs->stop = 1;
}

void psxMemWrite8(psxRegisters *regs, u32 addr, u32 value)
{
    u8 *p;

    io_note(regs, addr, value & 0xff, 1);
    if ((addr & ~3) == IO_BUMP_SMALL)
        regs->cycle += 7;
    if (psxm_(&p, regs, addr, 1)) {
        *p = value;
        psxCpu->Clear(addr & ~3, 1);
    } else if ((p = scratch(regs, addr, 1)))
        *p = value;
    else
        icr_stop(regs, addr);
}

void psxMemWrite16(psxRegisters *regs, u32 addr, u32 value)
{
    u8 *p;
    u16 v = value;

    io_note(regs, addr, v, 2);
    if ((addr & ~3) == IO_BUMP_SMALL)
        regs->cycle += 7;
    if (psxm_(&p, regs, addr, 1)) {
        memcpy(p, &v, 2);
        psxCpu->Clear(addr & ~3, 1);
    } else if ((p = scratch(regs, addr, 2)))
        memcpy(p, &v, 2);
    else
        icr_stop(regs, addr);
}

void psxMemWrite32(psxRegisters *regs, u32 addr, u32 value)
{
    u8 *p;

    if (dma6_test && addr == 0x1f8010e8) {
        psxHwWriteChcr6(value);
        return;
    }
    if (dma6_test && addr == 0x1f8010e4) {
        HW_DMA6_BCR = SWAP32(value);
        return;
    }
    io_note(regs, addr, value, 4);
    if (psxm_(&p, regs, addr, 1)) {
        memcpy(p, &value, 4);
        psxCpu->Clear(addr & ~3, 1);
        return;
    }
    if ((p = scratch(regs, addr, 4))) {
        memcpy(p, &value, 4);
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

/* Nonzero: publications until one fails */
static unsigned publish_left;
static int publish_failed;
/* The last publication */
static u8 *pub_code;
static size_t pub_size;

int rv32rec_exec_publish(void *code, size_t size)
{
    assert((u8 *)code >= code_buf && (u8 *)code + size <= code_buf + sizeof(code_buf));
    pub_code = code;
    pub_size = size;
    if (publish_left && !--publish_left) {
        publish_failed = 1;
        return 0;
    }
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
    DIRTY_ADDR = 0x40000100,
    HELPER_ADDR = 0x40000200,	/* 16 bytes per load, store, COP2, HI/LO and GTE helper */
    BLOCKS_ADDR = 0x50000000,
    PAGES_ADDR = 0x58000000,
    BUDGET_ADDR = 0x58001000,
    FAULT_ADDR = 0x58002000,
    PEND_ADDR = 0x58003000,
    BIOS_ADDR = 0x61000000,
    HW_ADDR = 0x62000000,	/* psxH */
    RLUT_ADDR = 0x70000000,
    WLUT_ADDR = 0x70008000,
};

/* Guest RAM as seen by generated code; exercise a nonzero low part. */
static u32 ram_addr = 0x60000484;
#define RAM_ADDR ram_addr

/* The memory LUTs as seen by generated code */
static u32 rlut32[1 << (32 - PSXM_SHIFT)], wlut32[1 << (32 - PSXM_SHIFT)];
/* Loop fast-forward calls (env.ff), by pass length */
static int ff_on = 1;
static unsigned ff_calls[RV32REC_FF_MAX + 1];
/* Instructions the fast-forward skipped, by pass length */
static u64 ff_skipped[RV32REC_FF_MAX + 1];
static unsigned helper_calls, cop2_calls, gte_calls, cop2_mem_calls, partial_calls;
/* GTE commands: gte_calls counts both; through the helper, handlers called
   by generated code */
static unsigned gte_helper_calls, gte_direct_calls;
static unsigned gpr_loads, lut_reads, wlut_reads;
/* Requests that the dispatcher runs */
#define exec_calls	rec_execs
#define syscall_calls	rec_syscalls
#define hle_calls	rec_hles
/* Accesses to psxRegs.GPR by generated code, per guest register */
static unsigned gpr_reg_loads[32], gpr_reg_stores[32];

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
static u32 (*const cop2_fns[4])(psxRegisters *, u32, u32, u32) = {
    cop2_mfc2, cop2_cfc2, cop2_mtc2, cop2_ctc2,
};
static u32 (*const hilo_fns[2])(psxRegisters *, u32, u32) = {
    md_mfhi, md_mflo,
};
static unsigned muldiv_calls;

static u8 *mapped(u32 addr, unsigned size, u32 stack[16])
{
    if (addr >= BLOCKS_ADDR && addr - BLOCKS_ADDR <= RAM_WORDS * 4 - size)
        return (u8 *)rec.blocks + (addr - BLOCKS_ADDR);
    if (addr >= PAGES_ADDR && addr - PAGES_ADDR <= PAGES - size)
        return rec.page_code + (addr - PAGES_ADDR);
    if (addr >= BUDGET_ADDR && addr - BUDGET_ADDR <= sizeof(rec_budget) - size)
        return (u8 *)&rec_budget + (addr - BUDGET_ADDR);
    if (addr >= FAULT_ADDR && addr - FAULT_ADDR <= sizeof(rec_fault) - size)
        return (u8 *)&rec_fault + (addr - FAULT_ADDR);
    if (addr >= PEND_ADDR && addr - PEND_ADDR <= sizeof(rec_pend) - size)
        return (u8 *)rec_pend + (addr - PEND_ADDR);
    if (addr >= RAM_ADDR && addr - RAM_ADDR <= sizeof(ram) - size)
        return ram + (addr - RAM_ADDR);
    if (addr >= BIOS_ADDR && addr - BIOS_ADDR <= sizeof(bios) - size)
        return bios + (addr - BIOS_ADDR);
    if (addr >= HW_ADDR && addr - HW_ADDR <= sizeof(hw_regs) - size)
        return hw_regs + (addr - HW_ADDR);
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

/* RV32M as the specification defines it, without host undefined cases */
static u32 rv32_muldiv(unsigned f3, u32 a, u32 b)
{
    switch (f3) {
    case 0: return a * b;
    case 1: return (u32)((u64)((s64)(s32)a * (s32)b) >> 32);	/* MULH */
    case 3: return (u32)(((u64)a * b) >> 32);	/* MULHU */
    case 4:	/* DIV */
        if (!b)
            return ~0u;
        if (a == 0x80000000 && b == ~0u)
            return a;
        return (u32)((s32)a / (s32)b);
    case 5: return b ? a / b : ~0u;	/* DIVU */
    case 6:	/* REM */
        if (!b)
            return a;
        if (a == 0x80000000 && b == ~0u)
            return 0;
        return (u32)((s32)a % (s32)b);
    case 7: return b ? a % b : a;	/* REMU */
    }
    abort();
}

/* Contracts (rv32rec_contract.h): each call is checked against its
   entry. Host registers the callee may change are dead after the call
   until written, unless they hold its result; reading a dead register
   fails. */
static const u8 helper_call[20] = {
    RV32_CALL_LOAD, RV32_CALL_LOAD, RV32_CALL_LOAD, RV32_CALL_LOAD, RV32_CALL_LOAD,
    RV32_CALL_STORE, RV32_CALL_STORE, RV32_CALL_STORE,
    RV32_CALL_MFC2, RV32_CALL_MFC2, RV32_CALL_MTC2, RV32_CALL_MTC2,
    RV32_CALL_HILO, RV32_CALL_HILO, RV32_CALL_GTE, RV32_CALL_LWC2, RV32_CALL_SWC2,
    RV32_CALL_PARTIAL, RV32_CALL_PARTIAL, RV32_CALL_FF,
};
/* Fixed guest registers and their host registers */
static const u8 home_guest[] = { 2, 3, 4, 16, 1, 31, 29 };
static const u8 home_host[] = { 21, 22, 23, 24, 25, 26, 27 };
#define HOME_REGS 0x0fe00000u
static psxRegisters contract_regs;
static unsigned contract_calls[RV32_CALL_COUNT];

/* Host registers an instruction reads and writes */
static u32 insn_reads(u32 w)
{
    u32 rs1 = 1u << (w >> 15 & 31), rs2 = 1u << (w >> 20 & 31);

    switch (w & 127) {
    case 0x13: case 0x03: case 0x67: return rs1;
    case 0x33: case 0x23: case 0x63: return rs1 | rs2;
    }
    return 0;
}

static u32 insn_writes(u32 w)
{
    switch (w & 127) {
    case 0x13: case 0x33: case 0x37: case 0x17: case 0x03: case 0x6f: case 0x67:
        return 1u << (w >> 7 & 31) & ~1u;
    }
    return 0;
}

static void contract_enter(int call, const u32 *x)
{
    const struct rv32_contract *c = &rv32_contract[call];

    contract_calls[call]++;
    /* The budget word is current, and s4 is it. */
    assert(rec_budget == budget(&psxRegs));
    assert((s32)x[20] == rec_budget);
    if (c->n == RV32_N_TOTAL)
        assert(x[c->count] - x[19] - 1 < 2 * RV32REC_BLOCK_INSNS);
    else if (c->n == RV32_N_PENDING)
        assert(x[c->count] - 1 < 2 * RV32REC_BLOCK_INSNS);
    if (c->flags & RV32_CF_REGS)
        assert(x[10] == REGS_ADDR);
    if (c->flags & RV32_CF_HOMES)
        for (unsigned k = 0; k < sizeof(home_guest); k++)
            assert(psxRegs.GPR.r[home_guest[k]] == x[home_host[k]]);
    contract_regs = psxRegs;
    /* Values the callee does not read are poisoned; the fixed ones are
       stale in psxRegs anyway. */
    if (!(c->reads & RV32_ST_GPR))
        for (unsigned r = 1; r < 32; r++)
            psxRegs.GPR.r[r] = 0xbad00000 | r;
    if (!(c->reads & RV32_ST_HILO))
        psxRegs.GPR.r[32] = psxRegs.GPR.r[33] = 0xbad000ff;
}

static void contract_leave(int call)
{
    const struct rv32_contract *c = &rv32_contract[call];
    const psxRegisters *b = &contract_regs;
    u32 cause = c->writes & RV32_ST_IO ? 0x400 : 0;

    for (unsigned r = 1; r < 34; r++) {
        int hilo = r >= 32, rd = c->reads & (hilo ? RV32_ST_HILO : RV32_ST_GPR);

        if (!(c->writes & (hilo ? RV32_ST_HILO : RV32_ST_GPR)))
            assert(psxRegs.GPR.r[r] == (rd ? b->GPR.r[r] : hilo ? 0xbad000ff : 0xbad00000 | r));
        if (!rd)
            psxRegs.GPR.r[r] = b->GPR.r[r];
    }
    if (!(c->writes & RV32_ST_CP0)) {
        for (unsigned r = 0; r < 32; r++)
            assert(r == 13 ? !((psxRegs.CP0.r[r] ^ b->CP0.r[r]) & ~cause)
                : psxRegs.CP0.r[r] == b->CP0.r[r]);
    }
    if (!(c->writes & RV32_ST_CP2))
        assert(!memcmp(&psxRegs.CP2D, &b->CP2D, sizeof(b->CP2D))
            && !memcmp(&psxRegs.CP2C, &b->CP2C, sizeof(b->CP2C)));
    if (!(c->writes & RV32_ST_CPU))
        assert(psxRegs.pc == b->pc && psxRegs.code == b->code
            && psxRegs.branching == b->branching && psxRegs.dloadSel == b->dloadSel
            && !memcmp(psxRegs.dloadReg, b->dloadReg, sizeof(b->dloadReg))
            && !memcmp(psxRegs.dloadVal, b->dloadVal, sizeof(b->dloadVal)));
    if (!(c->writes & RV32_ST_CYCLE))
        assert(psxRegs.cycle == b->cycle && psxRegs.subCycle == b->subCycle);
    if (!(c->writes & RV32_ST_EVENT))
        assert(psxRegs.next_interupt == b->next_interupt);
    if (!(c->writes & RV32_ST_BUSY))
        assert(psxRegs.gteBusyCycle == b->gteBusyCycle
            && psxRegs.muldivBusyCycle == b->muldivBusyCycle);
    /* The budget word follows a moved cycle or event. */
    assert(rec_budget == budget(&psxRegs));
}

/* Registers dead after the call: the clobbered ones not holding the
   result, s4 until reloaded and the fixed ones until loaded. C helpers
   clobber what the C calling convention allows, whatever the table
   says. */
static u32 contract_dead(int call, u32 clobber, int hit)
{
    const struct rv32_contract *c = &rv32_contract[call];
    u32 d = clobber;

    switch (c->result) {
    case RV32_RES_VALUE: case RV32_RES_EXIT: case RV32_RES_COUNT: case RV32_RES_DONE:
        d &= ~(1u << 10);
        break;
    case RV32_RES_HIT:
        if (hit)
            d &= ~(1u << 10);
        break;
    case RV32_RES_STALL:
        d &= ~(1u << 6);
        break;
    }
    if (call == RV32_CALL_RESIDENT)
        d &= ~(1u << 19 | 1u << 20 | 1u << 21);
    if (c->flags & RV32_CF_BUDGET)
        d |= 1u << 20;
    if (c->flags & RV32_CF_HOMES)
        d |= HOME_REGS;
    return d;
}

static int budget_ok(void)
{
    return rec_budget == budget(&psxRegs);
}

/* GTE handlers as generated code sees them: GTE_H_ADDR + 4 * index */
enum { GTE_H_ADDR = 0x40001000 };
static gte_handler *gte_h[512];
static unsigned gte_nh;

/* The handler gteDispatch() runs, for checks */
static gte_handler *gte_expect(u32 code)
{
    gte_handler *h = gteGetHandler(code);

    return h ? h : gteDispatch;
}

/* gte_handler_addr() with addresses generated code can hold */
static u32 test_gte_handler(u32 code)
{
    gte_handler *h = gte_select(code);
    unsigned i = 0;

    while (i < gte_nh && gte_h[i] != h)
        i++;
    if (i == gte_nh) {
        assert(gte_nh < sizeof(gte_h) / sizeof(*gte_h));
        gte_h[gte_nh++] = h;
    }
    return GTE_H_ADDR + 4 * i;
}

static gte_handler *gte_h_at(u32 addr)
{
    assert(!(addr & 3) && addr - GTE_H_ADDR < 4 * gte_nh);
    return gte_h[(addr - GTE_H_ADDR) / 4];
}

/* The generated routine at pc, or -1 */
static int routine_at(u32 pc)
{
    for (unsigned k = 0; k < 5; k++)
        if (pc == rec.env.spad_load[k])
            return RV32_CALL_SPAD_LOAD;
    for (unsigned k = 0; k < 3; k++)
        if (pc == rec.env.spad_store[k])
            return RV32_CALL_SPAD_STORE;
    if (pc == rec.env.stall)
        return RV32_CALL_STALL;
    if (pc == rec.env.stall_cmd)
        return RV32_CALL_STALL_CMD;
    if (rec.env.resident && pc == rec.env.resident)
        return RV32_CALL_RESIDENT;
    return -1;
}

/* Runs the shared entry with the RV32 subset that the generator emits;
   fallback calls the real wrapper. Instructions are fetched as halfwords.
   Returns a0 and a1 as a 64-bit value. */
static u32 fix_watch[4], fix_seen[4];
/* Compressed instructions in blocks (env.rvc), and how many ran */
static int rvc_on = 1;
static u64 rvc_steps;

static u64 sim_enter(psxRegisters *regs, void *body, s32 budget)
{
    u32 x[32] = {0}, stack[16] = {0}, pc = CODE_ADDR;
    unsigned steps = 0;
    /* Dead registers; the generated routine running, its return address
       and the registers at its call */
    u32 dead = 0, called = 0, rt_ra = 0, rt_x[32];
    int rt = -1;

    assert(regs == &psxRegs);
    /* No generated code runs after a failed link publication. */
    assert(!rec.failed);
    x[2] = STACK_ADDR + sizeof(stack);
    x[8] = 0x12345678;
    x[9] = 0x9abcdef0;
    x[10] = REGS_ADDR;
    x[11] = code_addr(body);
    x[12] = budget;
    x[19] = 0x13572468;
    x[20] = 0x24681357;
    for (unsigned r = 21; r <= 27; r++)
        x[r] = 0x5a5a0000 + r;
    while (pc) {
        u32 w, op, rd, f3, rs1, rs2, next, addr, value;
        unsigned len;
        s32 imm;

        assert(++steps < 1000000);
        for (unsigned k = 0; k < 4; k++)
            fix_seen[k] += fix_watch[k] && pc == fix_watch[k];
        if (pc == HELPER_ADDR + 19 * 16) {
            /* The loop fast-forward */
            assert(x[10] == REGS_ADDR && !(x[2] & 15));
            next = x[1];
            contract_enter(RV32_CALL_FF, x);
            value = ff_run(&psxRegs, x[11], x[12], x[13]);
            contract_leave(RV32_CALL_FF);
            {
                unsigned n = ((const struct rv32rec_ff *)(code_buf + (x[11] - CODE_ADDR)))->n;

                ff_calls[n]++;
                ff_skipped[n] += value - x[12];
            }
            for (unsigned r = 1; r < 32; r++)
                if (RV32_CLOBBER_C >> r & 1)
                    x[r] = 0xdeadbeef;
            dead |= contract_dead(RV32_CALL_FF, RV32_CLOBBER_C, 0);
            x[10] = value;
            pc = next;
            called = 0;
            continue;
        }
        if (pc - GTE_H_ADDR < 4 * gte_nh) {
            /* A GTE handler that generated code calls */
            gte_handler *h = gte_h_at(pc);

            assert(x[10] == REGS_ADDR + offsetof(psxRegisters, CP2) && !(x[2] & 15));
            assert(h == gte_expect(x[11]));
            next = x[1];
            contract_enter(RV32_CALL_GTE_H, x);
            h(&psxRegs.CP2, x[11]);
            contract_leave(RV32_CALL_GTE_H);
            gte_calls++;
            gte_direct_calls++;
            for (unsigned r = 1; r < 32; r++)
                if (RV32_CLOBBER_C >> r & 1)
                    x[r] = 0xdeadbeef;
            dead |= contract_dead(RV32_CALL_GTE_H, RV32_CLOBBER_C, 0);
            pc = next;
            called = 0;
            continue;
        }
        if (pc >= HELPER_ADDR && pc < HELPER_ADDR + 19 * 16) {
            unsigned k = (pc - HELPER_ADDR) / 16;

            if (k < 8)
                helper_calls++;
            else if (k < 12)
                cop2_calls++;
            else if (k < 14)
                muldiv_calls++;
            else if (k < 15) {
                gte_calls++;
                gte_helper_calls++;
            }
            else if (k < 17)
                cop2_mem_calls++;
            else
                partial_calls++;
            assert(x[10] == REGS_ADDR && !(x[2] & 15));
            next = x[1];
            contract_enter(helper_call[k], x);
            /* The handler chosen at translation is the one for the command. */
            if (k == 14)
                assert(gte_h_at(x[13]) == gte_expect(x[11]));
            value = k < 5 ? load_fns[k](&psxRegs, x[11], x[12])
                : k < 8 ? (u32)store_fns[k - 5](&psxRegs, x[11], x[12], x[13])
                : k < 12 ? cop2_fns[k - 8](&psxRegs, x[11], x[12], x[13])
                : k < 14 ? hilo_fns[k - 12](&psxRegs, x[11], x[12])
                : k < 15 ? (cop2_cmd(&psxRegs, x[11], x[12], gte_h_at(x[13])), 0xdeadbeef)
                : k < 17 ? (u32)(k < 16 ? cop2_lwc2 : cop2_swc2)(&psxRegs, x[11], x[12], x[13])
                : (u32)(k < 18 ? store_swl : store_swr)(&psxRegs, x[11], x[12], x[13]);
            contract_leave(helper_call[k]);
            for (unsigned r = 1; r < 32; r++)
                if (RV32_CLOBBER_C >> r & 1)
                    x[r] = 0xdeadbeef;
            dead |= contract_dead(helper_call[k], RV32_CLOBBER_C, 0);
            x[10] = value;
            pc = next;
            called = 0;
            continue;
        }
        if (rt >= 0 && (pc == rt_ra
            || (rv32_contract[rt].result == RV32_RES_HIT && pc == rt_ra + 4))) {
            /* A generated routine returns. */
            int hit = pc == rt_ra;

            for (unsigned r = 1; r < 32; r++)
                assert(x[r] == rt_x[r] || rv32_contract[rt].clobber >> r & 1);
            if (rt == RV32_CALL_RESIDENT && !x[10])
                assert(!memcmp(&psxRegs, &contract_regs, sizeof(psxRegs)));
            else if (rt == RV32_CALL_RESIDENT)
                assert(budget_ok() && !x[20]);
            dead |= contract_dead(rt, rv32_contract[rt].clobber, hit);
            rt = -1;
        }
        if (called) {
            int r = routine_at(pc);

            called = 0;
            if (r >= 0) {
                assert(rt < 0);
                rt = r;
                rt_ra = x[1];
                memcpy(rt_x, x, sizeof(rt_x));
                contract_calls[r]++;
                contract_regs = psxRegs;
            }
        }
        assert(!(pc & 1) && pc >= CODE_ADDR);
        assert(pc - CODE_ADDR + 4 <= sizeof(code_buf));
        w = rd32(code_buf + (pc - CODE_ADDR));
        len = 4;
        if ((w & 3) != 3) {
            /* RVC: run the 32-bit form it stands for */
            w = rv32rec_rvc_expand(w);
            assert(w);
            len = 2;
            rvc_steps++;
        }
        if (insn_reads(w) & dead & ~1u) {
            fprintf(stderr, "dead register read at %08x: %08x (dead %08x)\n", pc, w, dead);
            abort();
        }
        dead &= ~insn_writes(w);
        called = (w & 127) == 0x67 && (w >> 7 & 31) == 1;
        op = w & 127;
        rd = w >> 7 & 31;
        f3 = w >> 12 & 7;
        rs1 = w >> 15 & 31;
        rs2 = w >> 20 & 31;
        imm = sext(w >> 20, 12);
        next = pc + len;
        switch (op) {
        case 0x13:
            switch (f3) {
            case 0: x[rd] = x[rs1] + imm; break;
            case 1:
                if (w >> 20 == 0x600) {	/* CLZ */
                    x[rd] = x[rs1] ? (u32)__builtin_clz(x[rs1]) : 32;
                    break;
                }
                assert(w >> 25 == 0);
                x[rd] = x[rs1] << rs2;
                break;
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
                x[rd] = rv32_muldiv(f3, x[rs1], value);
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
            if (addr - (REGS_ADDR + offsetof(psxRegisters, GPR)) < sizeof(psxRegs.GPR)) {
                gpr_loads++;
                if (addr - (REGS_ADDR + offsetof(psxRegisters, GPR.r)) < 4 * 32)
                    gpr_reg_loads[(addr - (REGS_ADDR + offsetof(psxRegisters, GPR.r))) / 4]++;
            }
            if (addr - RLUT_ADDR < sizeof(rlut32))
                lut_reads++;
            if (addr - WLUT_ADDR < sizeof(wlut32))
                wlut_reads++;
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
            if (addr - (REGS_ADDR + offsetof(psxRegisters, GPR.r)) < 4 * 32)
                gpr_reg_stores[(addr - (REGS_ADDR + offsetof(psxRegisters, GPR.r))) / 4]++;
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
            x[rd] = pc + len;
            next = pc + imm;
            break;
        case 0x67:
            assert(f3 == 0);
            next = (x[rs1] + imm) & ~1u;
            x[rd] = pc + len;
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
    for (unsigned r = 21; r <= 27; r++)
        assert(x[r] == 0x5a5a0000 + r);
    return (u64)x[11] << 32 | x[10];
}

/* Nonzero: jit_setup() builds the resident SYSCALL routine. */
static int resident_test;
/* Nonzero: jit_setup() keeps the code buffer and the tables, as rec_init()
   does. */
static int jit_keep;

static void jit_setup(void)
{
    if (jit_keep)
        jit_clear();
    else
        jit_free();
    request_syscall = exec_syscall;
    request_hle = exec_hle;
    rec.env.dirty = DIRTY_ADDR;
    for (unsigned k = 0; k < 14; k++) {
        if (k < 5)
            rec.env.load[k] = HELPER_ADDR + 16 * k;
        else if (k < 8)
            rec.env.store[k - 5] = HELPER_ADDR + 16 * k;
        else if (k < 12)
            rec.env.cop2[k - 8] = HELPER_ADDR + 16 * k;
        else
            rec.env.hilo[k - 12] = HELPER_ADDR + 16 * k;
    }
    rec.env.gte = HELPER_ADDR + 16 * 14;
    rec.env.gte_handler = test_gte_handler;
    rec.env.gte_cycles = gte_cycletab;
    rec.env.rvc = rvc_on;
    rec.env.cop2_mem[0] = HELPER_ADDR + 16 * 15;
    rec.env.cop2_mem[1] = HELPER_ADDR + 16 * 16;
    rec.env.store_partial[0] = HELPER_ADDR + 16 * 17;
    rec.env.store_partial[1] = HELPER_ADDR + 16 * 18;
    rec.env.stalls = !Config.DisableStalls;
    rec.env.ff = ff_on ? HELPER_ADDR + 16 * 19 : 0;
    assert(code_setup(code_buf, CODE_ADDR, sizeof(code_buf)));
    rec.env.blocks = BLOCKS_ADDR;
    rec.env.page_code = PAGES_ADDR;
    rec.env.ram = RAM_ADDR;
    rec.env.budget = BUDGET_ADDR;
    rec.env.fault = FAULT_ADDR;
    rec.env.pend = PEND_ADDR;
    rec.env.hw = HW_ADDR;
    rec.enter = sim_enter;
    rec.enabled = 1;
    if (resident_test) {
        rec.env.hle = 1;
        resident_setup();
        assert(rec.env.resident);
    }
    assert(shared_setup());
    flush_all();
}

/* Nonzero: setup_program() applies precise mode to the interpreter. */
static int precise_config;

static void setup_program(void)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};

    memset(&psxRegs, 0, sizeof(psxRegs));
    memset(&Config, 0, sizeof(Config));
    Config.cycle_multiplier = cycle_mult;
    Config.DisableStalls = disable_stalls;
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
    ev_n = 0;
    if (precise_config) {
        Config.PreciseExceptions = 1;
        psxInt.ApplyConfig();
    }
    if (prepare)
        prepare();
}

/* gteBusyCycle values that give the same GTE stalls in these tests:
   equal, or both at most the cycle. The interpreter and generated code
   refresh an old busy cycle at different times. Generated code may also
   skip a transfer's check, which would set a past busy cycle to the cycle. */
static int busy_same(u32 a, u32 b, u32 cycle)
{
    return a == b || ((s32)(a - cycle) <= 0 && (s32)(b - cycle) <= 0);
}

/* The interpreter's state after the last run_check() */
static psxRegisters run_expected;

/* Runs the loaded program with the interpreter, then with translated
   code through the dispatcher, and compares. before runs between setup
   and the translated run. */
static void run_check(u32 pc, unsigned exceptions, void (*before)(void))
{
    static u8 initial[sizeof(ram)], final[sizeof(ram)], spad[0x400];
    psxRegisters expected;
    unsigned calls, hits, jumps, events;
    u32 ev_cycle, ev_pc;

    /* Data the programs read. */
    memcpy(ram + 0x20000, "\x34\x12\x00\x00\x80\x7f\xff\x80", 8);
    memcpy(initial, ram, sizeof(ram));
    program_pc = pc;
    setup_program();
    psxInt.Execute(&psxRegs);
    expected = run_expected = psxRegs;
    memcpy(final, ram, sizeof(ram));
    memcpy(spad, hw_regs, sizeof(spad));
    calls = branch_calls;
    hits = bios_hits;
    jumps = bios_jump_calls;
    events = event_hits;
    ev_cycle = event_cycle;
    ev_pc = event_pc;
    assert(calls >= 1 && (exceptions == ~0u || exception_calls == exceptions));
    exceptions = exception_calls;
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
    assert(!memcmp(&psxRegs.CP2, &expected.CP2, sizeof(expected.CP2)));
    assert(busy_same(psxRegs.gteBusyCycle, expected.gteBusyCycle, expected.cycle));
    assert(psxRegs.muldivBusyCycle == expected.muldivBusyCycle);
    assert(!memcmp(ram, final, sizeof(ram)));
    assert(!memcmp(hw_regs, spad, sizeof(spad)));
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
    /* The same at KUSEG and KSEG1 addresses: constants, then through the
       LUT in a new block */
    for (unsigned k = 0; k < 4; k++) {
        u32 lut[12];
        unsigned n = 0;

        stop_cycle = 100;
        lut[n++] = 0x3c040000 | (k & 1 ? 0xa002 : 0x0002);	/* lui a0 */
        if (k & 2) {
            lut[n++] = 0x10000001;	/* b +1: a new block */
            lut[n++] = 0;
        }
        memcpy(lut + n, src, sizeof(src));
        lut_reads = 0;
        check_program(lut, n + 9, 0x80010000, 0);
        assert(lut_reads == (k & 2 ? 5 : 0));
        assert(psxRegs.GPR.r[5] == 0xffffff80 && psxRegs.GPR.r[6] == 0x80);
        assert(psxRegs.GPR.r[7] == 0xffff80ff && psxRegs.GPR.r[8] == 0x80ff);
        assert(psxRegs.GPR.r[9] == 0x80ff0080);
    }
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
                    /* While isolated, the page_code bytes send KSEG1 to
                       the helper too; it still writes. */
                    assert(helper_calls == (phase == 1 ? 3 : 0));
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

#define LUI(rt, imm)	(0x3c000000 | (rt) << 16 | ((imm) & 0xffff))
#define ORI(rt, rs, imm)	(0x34000000 | (rs) << 21 | (rt) << 16 | ((imm) & 0xffff))
#define ADDIU(rt, rs, imm)	(0x24000000 | (rs) << 21 | (rt) << 16 | ((imm) & 0xffff))
#define ADDU(rd, rs, rt)	((rs) << 21 | (rt) << 16 | (rd) << 11 | 0x21)
#define SW(rt, off, base)	(0xac000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define BEQ(rs, rt, off)	(0x10000000 | (rs) << 21 | (rt) << 16 | ((off) & 0xffff))
#define MFC2(rt, rd)	(0x48000000 | (rt) << 16 | (rd) << 11)
#define CFC2(rt, rd)	(0x48400000 | (rt) << 16 | (rd) << 11)
#define MTC2(rt, rd)	(0x48800000 | (rt) << 16 | (rd) << 11)
#define CTC2(rt, rd)	(0x48c00000 | (rt) << 16 | (rd) << 11)
#define RTPS		0x4a180001
#define NCLIP		0x4b400006

static u32 cop2_src[1024];
static unsigned cop2_n;

static void emit_word(u32 w)
{
    assert(cop2_n < sizeof(cop2_src) / sizeof(*cop2_src));
    cop2_src[cop2_n++] = w;
}

/* Set: b +1 follows each emit_li() and ends the block, so the register
   holds no constant in the code after it */
static int li_end;

static void emit_li(unsigned r, u32 v)
{
    emit_word(LUI(r, v >> 16));
    emit_word(ORI(r, r, v));
    if (li_end) {
        emit_word(BEQ(0, 0, 1));
        emit_word(0);
    }
}

/* The interpreter picks its COP2 handler from SR. */
static void prepare_cop2(void)
{
    psxInt.ApplyConfig();
}

/* Runs the program once in each mode; returns the COP2 helper calls of
   the translated run. */
static unsigned run_cop2(void)
{
    emit_word(0x1000ffff);	/* b . */
    emit_word(0);
    stop_cycle = 20000;
    initial_sr = 0x40000000;	/* COP2 usable */
    prepare = prepare_cop2;
    cop2_calls = exec_calls = 0;
    check_program(cop2_src, cop2_n, 0x80010000, 0);
    prepare = NULL;
    initial_sr = 0;
    return cop2_calls;
}

/* Every data and control register through MTC2/CTC2 and back; t1 is
   stored at a0 + 4 * n after a nop in the load delay. */
static void check_cop2_regs(void)
{
    for (int stalls = 0; stalls < 2; stalls++) {
        disable_stalls = stalls;
        cop2_n = 0;
        for (unsigned r = 0; r < 32; r++) {
            emit_li(8, 0x80017ff3u * (r + 1) ^ 0x5a5a00ffu);
            emit_word(MTC2(8, r));
            emit_li(8, 0x9e3779b9u * (r + 3) ^ 0x00ff8001u);
            emit_word(CTC2(8, r));
        }
        for (unsigned r = 0; r < 32; r++) {
            emit_word(MFC2(9, r));
            emit_word(0);
            emit_word(SW(9, 4 * r, 4));
            emit_word(CFC2(9, r));
            emit_word(0);
            emit_word(SW(9, 0x80 + 4 * r, 4));
        }
        /* Transfers are translated except the CFC2 at word 255, the last
           of its 128-word block, whose delay slot is in the next block.
           Only MTC2 to SXYP and IRGB, CTC2 to FLAG and MFC2 from SXYP,
           IRGB and ORGB call their helper. */
        assert(run_cop2() == 6 && exec_calls == 1);
    }
    disable_stalls = 0;
}

/* The instruction after MFC2/CFC2 reads, writes or branches on rt; rt = 0;
   MTC2 then MFC2 of the same register; a GTE command before MFC2 stalls. */
static void check_cop2_delay(void)
{
    static const unsigned regs[] = {0, 7, 14, 15, 28, 29, 31};

    for (int stalls = 0; stalls < 2; stalls++) {
        disable_stalls = stalls;
        cop2_n = 0;
        for (unsigned r = 0; r < 32; r++) {
            emit_li(8, 0x01234567u * (r + 1));
            emit_word(MTC2(8, r));
        }
        emit_li(2, 0x11111111);
        for (unsigned k = 0; k < sizeof(regs) / sizeof(*regs); k++) {
            unsigned r = regs[k];

            emit_word(MFC2(2, r));
            emit_word(ADDU(3, 2, 0));	/* old v0 */
            emit_word(SW(3, 8 * k, 4));
            emit_word(SW(2, 8 * k + 4, 4));
            emit_word(CFC2(2, r));
            emit_word(ADDIU(2, 0, 0x55));	/* cancels the load */
            emit_word(SW(2, 0x40 + 4 * k, 4));
            emit_word(MFC2(2, r));
            emit_word(BEQ(2, 0, 2));	/* old v0 */
            emit_word(ADDU(5, 2, 0));	/* new v0 */
            emit_word(ADDIU(6, 6, 1));
            emit_word(SW(5, 0x80 + 4 * k, 4));
            emit_word(MFC2(0, r));
            emit_word(0);
            emit_word(CFC2(0, r));
            emit_word(ADDU(7, 0, 0));
        }
        emit_li(8, 0x00400040);
        emit_word(MTC2(8, 14));
        emit_word(MFC2(9, 14));
        emit_word(0);
        emit_word(SW(9, 0xc0, 4));
        emit_word(MTC2(8, 15));	/* pushes the screen XY FIFO */
        emit_word(MFC2(9, 12));
        emit_word(0);
        emit_word(SW(9, 0xc4, 4));
        emit_word(RTPS);
        emit_word(MFC2(9, 14));
        emit_word(0);
        emit_word(SW(9, 0xc8, 4));
        emit_word(NCLIP);
        emit_word(CFC2(9, 31));
        emit_word(0);
        emit_word(SW(9, 0xcc, 4));
        /* Helpers: MTC2 to SXYP and IRGB in the first loop and at the
           end, the 3 MFC2 from each of SXYP, IRGB and ORGB, and with
           stalls the MFC2 after RTPS and the CFC2 after NCLIP. RTPS and
           NCLIP run in the GTE helper. */
        gte_calls = 0;
        assert(run_cop2() == (stalls ? 12u : 14u) && exec_calls == 0 && gte_calls == 2);
    }
    disable_stalls = 0;
}

static void set_precise(void)
{
    rec.env.precise = 1;
}

/* GTE stalls that pass an event deadline, with integer and fractional
   cycle steps; MFC2 encodings with low bits set; precise mode. */
static void check_cop2_edges(void)
{
    static const int mults[] = {100, 133, 175};

    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++)
        for (unsigned delay = 1; delay <= 24; delay += 3) {
            cycle_mult = mults[m];
            cop2_n = 0;
            /* A branch test first sets next_interupt from the events. */
            emit_word(0x10000001);	/* b +1 */
            emit_word(0);
            emit_word(0);
            emit_li(9, IO_EVENT);
            emit_word(ADDIU(10, 0, delay));
            emit_word(SW(10, 0, 9));	/* event in delay cycles */
            emit_word(RTPS);
            emit_word(MFC2(2, 14));	/* stalls until RTPS ends */
            emit_word(0);
            emit_word(ADDIU(3, 3, 1));
            assert(run_cop2() == 1);
        }
    cycle_mult = CYCLE_MULT_DEFAULT;

    cop2_n = 0;
    emit_li(8, 0x1234);
    emit_word(MTC2(8, 7));
    emit_word(MFC2(2, 7) | 1);	/* funct 1 goes to the stall check */
    emit_word(0);
    emit_word(CFC2(3, 7) | 0x40);	/* shamt bits */
    emit_word(0);
    /* Only MTC2 is translated, without a helper; one execI() runs both
       loads and their delay slots. */
    assert(run_cop2() == 0 && exec_calls == 1);

    cop2_n = 0;
    emit_li(8, 0x1234);
    emit_word(MTC2(8, 7));
    emit_word(MFC2(2, 7));
    emit_word(0);
    emit_word(0x1000ffff);
    emit_word(0);
    stop_cycle = 20000;
    initial_sr = 0x40000000;
    prepare = prepare_cop2;
    cop2_calls = 0;
    load_words(0x80010000, cop2_src, cop2_n);
    run_check(0x80010000, 0, set_precise);
    prepare = NULL;
    initial_sr = 0;
    assert(cop2_calls == 0 && psxRegs.GPR.r[2] == 0x1234);
}

/* With SR.CU2 clear, COP2 raises Coprocessor Unusable and is not
   translated. MTC0 clears CU2 between two calls of the same block. */
static void check_cop2_unusable(void)
{
    const u32 off[] = {MFC2(2, 7), 0, 0x1000ffff, 0};
    /* f reads IRGB, which keeps its helper. */
    const u32 main_[] = {
        0x0c004008, 0,		/* jal f */
        0x40806000, 0,		/* mtc0 zero, sr */
        0x0c004008, 0,		/* jal f */
        0x1000ffff, 0,
        MFC2(2, 28), 0, ADDIU(3, 3, 1), 0x03e00008, 0,	/* f: ...; jr ra */
    };

    const u32 vector[] = {0x1000ffff, 0};

    load_words(0x80000080, vector, 2);
    stop_cycle = 2000;
    cop2_calls = 0;
    check_program(off, 4, 0x80010000, 1);
    assert(psxRegs.pc == 0x80000080 && cop2_calls == 0);
    /* The same in a branch slot and a JR slot (jr t1): the exception has BD set. */
    cop2_calls = 0;
    check_program((const u32[]){BEQ(0, 0, 1), MFC2(2, 7), 0, 0x1000ffff, 0}, 5,
        0x80010000, 1);
    assert(psxRegs.pc == 0x80000080 && cop2_calls == 0 && (s32)psxRegs.CP0.n.Cause < 0);
    cop2_calls = 0;
    check_program((const u32[]){LUI(9, 0x8001), ORI(9, 9, 0x10), 0x01200008, MFC2(2, 7),
        0x1000ffff, 0}, 6, 0x80010000, 1);
    assert(psxRegs.pc == 0x80000080 && cop2_calls == 0 && (s32)psxRegs.CP0.n.Cause < 0);

    initial_sr = 0x40000000;
    prepare = prepare_cop2;
    cop2_calls = 0;
    check_program(main_, 13, 0x80010000, 1);
    prepare = NULL;
    initial_sr = 0;
    /* Only the first call runs the translated MFC2. */
    assert(psxRegs.GPR.r[3] == 1 && cop2_calls == 1);
}

/* Cached guest registers: reuse in a loop, a delay slot that changes a
   branch operand, values used after an I/O helper, COP2, execI() and an
   overflow replay, and more live registers than the cache holds. */
static void check_regcache(void)
{
    const u32 loop[] = {
        ADDIU(8, 8, 1),		/* loop: addiu t0, t0, 1 */
        ADDU(9, 9, 8),		/* addu t1, t1, t0 */
        0x290a000a,		/* slti t2, t0, 10 */
        0x1540fffc, 0,		/* bne t2, zero, loop */
        0x1000ffff, 0,
    };
    const u32 slot[] = {
        ADDIU(8, 0, 3),
        0x1500ffff,		/* loop: bne t0, zero, loop */
        ADDIU(8, 8, -1),	/* the test uses the old t0 */
        0x1000ffff, 0,
    };
    u32 mix[64];
    unsigned n = 0;

    stop_cycle = 600;
    gpr_loads = 0;
    check_program(loop, 7, 0x80010000, 0);
    assert(psxRegs.GPR.r[8] == 10 && psxRegs.GPR.r[9] == 55);
    stop_cycle = 200;
    check_program(slot, 5, 0x80010040, 0);
    assert(psxRegs.GPR.r[8] == 0xffffffff);

    /* t0..t7 and s0..s1: ten live registers */
    for (unsigned r = 8; r < 18; r++)
        mix[n++] = ADDIU(r, 0, r * 3);
    mix[n++] = 0x3c041f80;		/* lui a0, 0x1f80 */
    mix[n++] = 0x34841100;		/* ori a0, a0, IO_TIMER */
    mix[n++] = 0x8c820000;		/* lw v0, 0(a0): helper */
    mix[n++] = ADDU(3, 8, 9);	/* addu v1, t0, t1 */
    for (unsigned r = 8; r < 18; r++)
        mix[n++] = ADDU(r, r, 3);	/* uses all after the helper */
    mix[n++] = 0x01090018;		/* mult t0, t1: execI() */
    mix[n++] = ADDU(10, 10, 8);
    mix[n++] = MTC2(10, 7);		/* COP2 helper */
    mix[n++] = ADDU(11, 11, 10);
    mix[n++] = 0x3c057fff;		/* lui a1, 0x7fff */
    mix[n++] = 0x34a5ffff;		/* ori a1, a1, 0xffff */
    mix[n++] = ADDU(12, 12, 11);
    mix[n++] = 0x00a53020;		/* add a2, a1, a1: overflow */
    mix[n++] = 0x1000ffff;
    mix[n++] = 0;
    initial_sr = 0x40000000;
    prepare = prepare_cop2;
    stop_cycle = 400;
    check_program(mix, n, 0x80010100, 1);
    prepare = NULL;
    initial_sr = 0;
    /* The add raised the exception without writing a2. */
    assert(psxRegs.GPR.r[6] == 0 && psxRegs.GPR.r[12] != 0);
}

/* Eight results fill the cache; then addu reads the one cached in the
   next register to replace and a register that is not cached. */
static void check_regcache_victim(void)
{
    u32 src[16];
    unsigned n = 0;

    for (unsigned r = 8; r < 16; r++)
        src[n++] = ADDIU(r, 0, r);
    src[n++] = ADDU(17, 8, 16);	/* addu s1, t0, s0 */
    src[n++] = ADDU(3, 20, 15);	/* addu v1, s4, t7 */
    src[n++] = 0x1000ffff;
    src[n++] = 0;
    stop_cycle = 100;
    check_program(src, n, 0x80010000, 0);
    assert(psxRegs.GPR.r[17] == 8 && psxRegs.GPR.r[3] == 15);
}

#define LWL(rt, off, base)	(0x88000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define LWR(rt, off, base)	(0x98000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define LW(rt, off, base)	(0x8c000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define SWL(rt, off, base)	(0xa8000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))

/* Runs the program in cop2_src once in each mode. */
static void run_prog(void)
{
    emit_word(0x1000ffff);	/* b . */
    emit_word(0);
    stop_cycle = 300;
    helper_calls = exec_calls = 0;
    check_program(cop2_src, cop2_n, 0x80010000, 0);
}

/* LWL and LWR in delay slots, as the interpreter runs them: taken and not
   taken branches, a JR slot, the merge with a load pending before the branch,
   the load delay after the slot, rt == rs, and I/O through the helper */
static void check_partial_slot(void)
{
    memcpy(ram + 0x20100, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
    for (unsigned grp = 0; grp < 5; grp++) {
        cop2_n = 0;
        for (unsigned r = 8; r < 16; r++)
            emit_li(r, 0xa5b6c7d8u + r * 0x01010101u);
        emit_li(4, 0x80020101);
        switch (grp) {
        case 0:	/* taken: the target reads the old value, the next the new one */
            emit_word(BEQ(0, 0, 1));
            emit_word(LWL(8, 2, 4));
            emit_word(ADDU(2, 8, 0));
            emit_word(ADDU(3, 8, 0));
            break;
        case 1:	/* not taken, rt == rs */
            emit_li(9, 0x80020102);
            emit_word(0x14000000 | 3);	/* bne zero, zero */
            emit_word(LWR(9, 0, 9));
            emit_word(ADDU(2, 9, 0));
            emit_word(ADDU(3, 9, 0));
            break;
        case 2:	/* LWL before the branch, LWR to the same rt in its slot */
            emit_word(LWL(10, 3, 4));
            emit_word(BEQ(0, 0, 1));
            emit_word(LWR(10, 0, 4));
            emit_word(0);
            emit_word(ADDU(2, 10, 0));
            emit_word(ADDU(3, 10, 0));
            break;
        case 3:	/* a JR slot */
            emit_li(25, 0x80010000 + 4 * (cop2_n + 5));
            emit_word((25 << 21) | 8);	/* jr t9 */
            emit_word(LWL(11, 1, 4));
            emit_word(0);
            emit_word(ADDU(2, 11, 0));
            emit_word(ADDU(3, 11, 0));
            break;
        case 4:	/* I/O through the helper in the slot */
            emit_li(24, IO_TIMER);
            emit_word(BEQ(0, 0, 1));
            emit_word(LWR(12, 1, 24));
            emit_word(0);
            emit_word(ADDU(2, 12, 0));
            emit_word(ADDU(3, 12, 0));
            break;
        }
        run_prog();
        assert(exec_calls == 0);
        assert(grp == 4 ? helper_calls == 1 : helper_calls == 0);
        /* LWL at 80020103 merges the whole word. */
        assert(grp || (psxRegs.GPR.r[2] == 0xa5b6c7d8u + 8 * 0x01010101u
            && psxRegs.GPR.r[3] == 0x44332211));
    }
}

/* LWL and LWR whose next instruction ignores rt are translated; pairs, a
   load to the same rt just before, and a next instruction that uses rt run
   in the interpreter. Results match the interpreter in every case. */
static void check_partial_bases(void)
{
    memcpy(ram + 0x20100, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
    memcpy(ram + 0x1ffffc, "\x99\xaa\xbb\xcc", 4);

    /* Every alignment, rt == rs, immediates at both ends, the end of the
       direct range, and LUT segments */
    cop2_n = 0;
    for (unsigned r = 8; r < 18; r++)
        emit_li(r, 0xa5b6c7d8u + r * 0x01010101u);
    emit_li(4, 0x80020100);
    for (unsigned s = 0; s < 4; s++) {
        emit_word(LWL(8 + s, s, 4));
        emit_word(ADDIU(2, 2, 1));
        emit_word(LWR(12 + s, s, 4));
        emit_word(ADDIU(2, 2, 1));
    }
    emit_li(5, 0x80020101);
    emit_word(LWR(5, 1, 5));		/* rt == rs */
    emit_word(0);
    emit_li(6, 0x80028100);
    emit_word(LWL(16, -32768, 6));	/* 0x80020100 */
    emit_word(0);
    emit_li(7, 0x80018102);
    emit_word(LWR(17, 32767, 7));	/* 0x80020101 */
    emit_word(0);
    emit_li(24, 0x801ffffc);
    emit_word(LWL(25, 3, 24));		/* last word of the range */
    emit_word(0);
    emit_li(24, 0x00020102);
    emit_word(LWL(19, 0, 24));		/* KUSEG */
    emit_word(0);
    emit_li(24, 0xa0020103);
    emit_word(LWR(20, 0, 24));		/* KSEG1 */
    emit_word(0);
    emit_li(24, 0x80220101);
    emit_word(LWL(21, 0, 24));		/* mirror */
    emit_word(0);
    run_prog();
    assert(exec_calls == 0 && helper_calls == 0);

    /* I/O through the helper, which destroys caller-saved registers: the
       cached base and the old rt are used after it. rt = 0 still reads. */
    cop2_n = 0;
    emit_li(24, IO_TIMER);
    emit_li(17, 0x12345678);
    emit_word(ADDU(17, 17, 24));		/* cache s1 and t8 */
    emit_word(LWR(17, 1, 24));
    emit_word(ADDIU(2, 2, 1));
    emit_word(ADDU(18, 17, 24));
    emit_word(LWL(0, 2, 24));
    emit_word(0);
    run_prog();
    assert(exec_calls == 0 && helper_calls == 2);

    /* Pairs in both orders and LW then LWL to the same rt: the second
       takes the pending value as its old value */
    for (int grp = 0; grp < 3; grp++) {
        cop2_n = 0;
        emit_li(4, 0x80020101);
        emit_li(5, 0x80020100);
        if (grp == 0) {
            emit_word(LWR(3, 0, 4));
            emit_word(LWL(3, 3, 4));
        } else if (grp == 1) {
            emit_word(LWL(8, 3, 4));
            emit_word(LWR(8, 0, 4));
        } else {
            emit_word(LW(9, 0, 5));
            emit_word(LWL(9, 7, 5));
        }
        emit_word(ADDIU(2, 2, 1));
        run_prog();
        assert(exec_calls == 0);
    }

    /* The next instruction reads rt, or writes it and cancels the load;
       a partial load in a branch delay slot (partial_slot has more) */
    for (int grp = 0; grp < 3; grp++) {
        cop2_n = 0;
        emit_li(4, 0x80020101);
        emit_li(3, 0x01020304);
        if (grp == 0) {
            emit_word(LWL(3, 3, 4));
            emit_word(ADDU(6, 3, 0));	/* reads the old v1 */
        } else if (grp == 1) {
            emit_word(LWR(3, 0, 4));
            emit_word(ADDIU(3, 0, 7));	/* cancels the load */
        } else {
            emit_word(0x10000001);	/* b +1 */
            emit_word(LWL(3, 3, 4));
            emit_word(0);
        }
        emit_word(ADDIU(2, 2, 1));
        run_prog();
        assert(exec_calls == 0);
    }

    /* The rest runs with constant bases only (block layout). */
    if (li_end)
        return;

    /* Precise mode keeps every partial load in the interpreter. */
    cop2_n = 0;
    emit_li(4, 0x80020101);
    emit_word(LWL(3, 3, 4));
    emit_word(ADDIU(2, 2, 1));
    emit_word(0x1000ffff);
    emit_word(0);
    stop_cycle = 300;
    exec_calls = 0;
    load_words(0x80010000, cop2_src, cop2_n);
    run_check(0x80010000, 0, set_precise);
    assert(exec_calls >= 1);

    /* The last word of a 128-word block: the next instruction is not known */
    cop2_n = 0;
    emit_li(4, 0x80020101);
    while (cop2_n < 127)
        emit_word(ADDIU(2, 2, 1));
    emit_word(LWR(3, 0, 4));
    emit_word(ADDIU(5, 5, 1));
    run_prog();
    assert(exec_calls == 1);
}

/* check_partial_bases() with constant bases, then with each base set in
   an earlier block */
static void check_partial(void)
{
    for (li_end = 0; li_end < 2; li_end++)
        check_partial_bases();
    li_end = 0;
}
#undef LW

/* Scratchpad loads and stores without a helper, as psxmem.c maps them;
   addresses next to it through the helper */
static int spad_isolate, spad_irq;

static void prepare_spad(void)
{
    for (unsigned i = 0; i < 0x400; i++)
        hw_regs[i] = i * 7 + 1;
    if (spad_isolate) {
        psxRegs.CP0.n.SR |= 1u << 16;
        map_test_ram(1);
    }
    if (spad_irq) {
        /* Pending and seen in Cause, not enabled in SR */
        psxHu32ref(0x1070) = SWAP32(1);
        psxHu32ref(0x1074) = SWAP32(1);
        psxRegs.CP0.n.Cause |= 0x400;
    }
}

static u32 spad_op(u32 op, u32 rt, u32 off, u32 base)
{
    return op << 26 | base << 21 | rt << 16 | (off & 0xffff);
}

/* Split tails read the KUSEG scratchpad in the block tail; without them
   the shared routine reads it. */
#ifdef RV32REC_NO_SPLIT
#define SPLIT_TAILS 0
#else
#define SPLIT_TAILS 1
#endif

static void check_spad(void)
{
    static const u32 bases[] = { 0x1f800000, 0x9f800000, 0xbf800000 };
    /* Near the scratchpad: its last word, I/O, other segments, the page
       below */
    static const u32 near[] = {
        0x1f8003fc, 0x1f800400, 0x9f800400, 0x3f800010, 0x5f800010, 0xdf800010,
        0x1f7ffffc,
    };

    prepare = prepare_spad;
    for (li_end = 0; li_end < 2; li_end++)
    for (unsigned b = 0; b < 3 * 3; b++) {
        u32 t0 = 8, t1 = 9;

        spad_isolate = b / 3 == 1;
        spad_irq = b / 3 == 2;
        cop2_n = 0;
        emit_li(t0, bases[b % 3]);
        emit_li(t1, 0x89abcdef);
        /* Every load width; misaligned LH and LW; LWL and LWR */
        emit_word(spad_op(0x23, 2, 0x10, t0));
        emit_word(spad_op(0x21, 3, 0x22, t0));
        emit_word(spad_op(0x25, 5, 0x22, t0));
        emit_word(spad_op(0x20, 6, 0x33, t0));
        emit_word(spad_op(0x24, 7, 0x33, t0));
        emit_word(spad_op(0x23, 10, 0x3fc, t0));
        emit_word(spad_op(0x21, 11, 0x13, t0));
        emit_word(spad_op(0x23, 12, 0x17, t0));
        emit_word(spad_op(0x22, 13, 0x41, t0));
        emit_word(spad_op(0x26, 13, 0x44, t0));
        /* Every store width; misaligned SH and SW */
        emit_word(spad_op(0x2b, t1, 0x100, t0));
        emit_word(spad_op(0x29, t1, 0x106, t0));
        emit_word(spad_op(0x28, t1, 0x10b, t0));
        emit_word(spad_op(0x29, t1, 0x111, t0));
        emit_word(spad_op(0x2b, t1, 0x116, t0));
        emit_word(spad_op(0x2b, t1, 0x3fc, t0));
        emit_word(spad_op(0x23, 14, 0x100, t0));
        /* RAM below 2 MiB, blocked while isolated */
        emit_word(spad_op(0x2b, 2, 0, 4));
        /* Stores in delay slots, after loads that leave a0 nonzero */
        emit_word(spad_op(0x23, 15, 0x10, t0));
        emit_word(BEQ(0, 0, 1));
        emit_word(spad_op(0x2b, t1, 0x120, t0));
        emit_word(0);
        emit_word(spad_op(0x23, 15, 0x10, t0));
        emit_word(BEQ(0, 0, 1));
        emit_word(spad_op(0x28, t1, 0x125, t0));
        emit_word(0);
        emit_word(BEQ(0, 0, -1));
        emit_word(0);
        load_words(0x80010000, cop2_src, cop2_n);
        stop_cycle = 300;
        helper_calls = 0;
        memset(contract_calls, 0, sizeof(contract_calls));
        run_check(0x80010000, 0, NULL);
        /* Only the RAM store while isolated takes the helper. The slot
           stores ask for no exit. */
        assert(helper_calls == (unsigned)spad_isolate);
        assert(!rec.stats.reason[RV32REC_X_DIRTY]);
        /* Loads with an unknown base call the scratchpad routine, but
           KUSEG ones with split tails: all 13 with li_end, else the one
           in the block after the first slot store. */
        assert(contract_calls[RV32_CALL_SPAD_LOAD]
            == (b % 3 || !SPLIT_TAILS ? (li_end ? 13 : 1) : 0));
    }
    spad_isolate = spad_irq = 0;
    for (li_end = 0; li_end < 2; li_end++)
    for (unsigned w = 0; w < 3; w++) {
        static const u32 loads[] = { 0x20, 0x21, 0x23 }, stores[] = { 0x28, 0x29, 0x2b };

        cop2_n = 0;
        emit_li(9, 0x89abcdef);
        for (unsigned i = 0; i < sizeof(near) / sizeof(near[0]); i++) {
            emit_li(8, near[i]);
            emit_word(spad_op(loads[w], 16 + i, 0, 8));
            emit_word(spad_op(stores[w], 9, 0, 8));
        }
        /* The last load stays in generated code. */
        emit_word(0);
        emit_word(0);
        emit_word(BEQ(0, 0, -1));
        emit_word(0);
        load_words(0x80010000, cop2_src, cop2_n);
        stop_cycle = 300;
        helper_calls = 0;
        memset(contract_calls, 0, sizeof(contract_calls));
        run_check(0x80010000, 0, NULL);
        /* All but the last scratchpad word go through the helper. */
        assert(helper_calls == 2 * (sizeof(near) / sizeof(near[0]) - 1));
        /* With unknown bases, the loads call the scratchpad routine
           first, but the KUSEG one with split tails; with constants, the
           I/O page goes to the helper at once and only 1f7ffffc calls
           it. */
        assert(contract_calls[RV32_CALL_SPAD_LOAD] == (li_end ? 7 - SPLIT_TAILS : 1));
    }
    li_end = 0;
    prepare = NULL;
}

/* Runs the count words of src, then b . With end set, b +1 after the
   first n words starts a new block. */
static void check_ended(const u32 *src, unsigned n, unsigned count, u32 pc, int end)
{
    u32 words[16];
    unsigned k = 0;

    for (unsigned i = 0; i < count; i++) {
        if (end && i == n) {
            words[k++] = 0x10000001;	/* b +1 */
            words[k++] = 0;
        }
        words[k++] = src[i];
    }
    words[k++] = 0x1000ffff;	/* b . */
    words[k++] = 0;
    check_program(words, k, pc, 0);
}

/* Loads from the first 2 MiB of KSEG0 skip the read LUT; KUSEG, KSEG1
   and the RAM mirrors use it. Constant addresses in RAM skip it in every
   segment; in a new block the bases are unknown. */
static void check_ram_direct(void)
{
    const u32 kseg0[] = {
        0x3c048002,		/* lui a0, 0x8002 */
        0x8c820000, 0x80830004, 0x90850004, 0x84860006, 0x94870006,
    };
    const u32 others[] = {
        0x3c040002,		/* lui a0, 0x0002 */
        0x3c05a002,		/* lui a1, 0xa002 */
        0x3c068022,		/* lui a2, 0x8022: mirror */
        0x8c820000, 0x8ca30000, 0x8cc70000,
    };
    /* The ends of the range, and the addresses just outside it */
    const u32 ends[] = {
        0x3c048000,		/* lui a0, 0x8000 */
        0x3c058020,		/* lui a1, 0x8020 */
        0x8c820000,		/* lw v0, 0(a0): 0x80000000 */
        0x8ca3fffc,		/* lw v1, -4(a1): 0x801ffffc */
        0x80a8ffff,		/* lb t0, -1(a1): 0x801fffff */
        0x90a9ffff,		/* lbu t1, -1(a1) */
        0x8caa0000,		/* lw t2, 0(a1): 0x80200000, LUT */
        0x808bffff,		/* lb t3, -1(a0): 0x7fffffff, LUT */
    };

    stop_cycle = 100;
    for (int end = 0; end < 2; end++) {
        lut_reads = 0;
        check_ended(kseg0, 1, 6, 0x80010000, end);
        assert(lut_reads == 0 && psxRegs.GPR.r[2] == 0x1234);
        lut_reads = 0;
        check_ended(others, 3, 6, 0x80010100, end);
        assert(lut_reads == (end ? 3 : 0));
        assert(psxRegs.GPR.r[2] == 0x1234 && psxRegs.GPR.r[7] == 0x1234);

        memcpy(ram, "\x78\x56\x34\x12", 4);
        memcpy(ram + 0x1ffffc, "\x01\x02\x03\x84", 4);
        lut_reads = 0;
        check_ended(ends, 2, 8, 0x80010200, end);
        /* A constant 7fffffff still reads the LUT. */
        assert(lut_reads == (end ? 2 : 1));
        assert(psxRegs.GPR.r[2] == 0x12345678 && psxRegs.GPR.r[3] == 0x84030201);
        assert(psxRegs.GPR.r[8] == 0xffffff84 && psxRegs.GPR.r[9] == 0x84);
        assert(psxRegs.GPR.r[10] == 0x12345678);
    }
}

/* Loads from constant addresses: RAM in its mirrors and the scratchpad in
   KUSEG, KSEG0 and KSEG1 are read without the LUT; the I/O page calls the
   helper at once; other addresses take the usual path. Each also runs in
   a delay slot. */
static void check_const_loads(void)
{
    static const struct {
        u32 addr;
        u8 op, lut, helper, spad;
    } loads[] = {
        { 0x00020000, 0x23, 0, 0, 0 },	/* lw: KUSEG */
        { 0x007ffffc, 0x23, 0, 0, 0 },	/* the last mirror word */
        { 0x80600006, 0x21, 0, 0, 0 },	/* lh: a KSEG0 mirror */
        { 0xa01fffff, 0x20, 0, 0, 0 },	/* lb: KSEG1 */
        { 0xa0020005, 0x25, 0, 0, 0 },	/* lhu at a0020004 */
        { 0x80020003, 0x23, 0, 0, 0 },	/* lw at 80020000 */
        { 0x80020102, 0x22, 0, 0, 0 },	/* lwl */
        { 0x1f800000, 0x23, 0, 0, 0 },	/* the scratchpad */
        { 0x9f8003ff, 0x24, 0, 0, 0 },	/* lbu: its last byte, KSEG0 */
        { 0xbf8003fe, 0x21, 0, 0, 0 },	/* lh: KSEG1 */
        { 0x1f800005, 0x26, 0, 0, 0 },	/* lwr */
        { 0x1f800400, 0x23, 0, 1, 0 },	/* I/O: the helper */
        { 0x1f801100, 0x23, 0, 1, 0 },	/* the timer */
        { 0xbf801102, 0x25, 0, 1, 0 },	/* lhu: KSEG1 */
        { 0x3f800010, 0x23, 0, 1, 0 },	/* the scratchpad page at 3f80 */
        { 0x00800000, 0x23, 1, 1, 1 },	/* past the mirrors */
        { 0x1f7ffffc, 0x23, 1, 1, 1 },	/* below the scratchpad */
        { 0xbfc00100, 0x23, 1, 0, 0 },	/* the BIOS */
    };
    static const s16 offs[] = { 0, -0x8000, 0x7fff };

    prepare = prepare_spad;
    for (unsigned i = 0; i < sizeof(loads) / sizeof(*loads); i++)
        for (int slot = 0; slot < 2; slot++) {
            s16 off = offs[i % 3];

            cop2_n = 0;
            emit_li(8, loads[i].addr - off);
            if (slot)
                emit_word(BEQ(0, 0, 1));
            emit_word(spad_op(loads[i].op, 9, off, 8));
            emit_word(ADDIU(2, 2, 1));
            lut_reads = 0;
            memset(contract_calls, 0, sizeof(contract_calls));
            run_prog();
            assert(exec_calls == 0 && helper_calls == loads[i].helper);
            assert(lut_reads == loads[i].lut);
            assert(contract_calls[RV32_CALL_SPAD_LOAD] == loads[i].spad);
        }

    /* A join drops the constant: a0 differs on its two paths. */
    for (unsigned taken = 0; taken < 2; taken++) {
        cop2_n = 0;
        emit_li(4, 0x80020000);
        emit_li(5, taken);
        emit_word(0x14a00003);	/* bne a1, zero, +3: to the load */
        emit_word(0);
        emit_li(4, 0x1f800010);
        emit_word(spad_op(0x23, 2, 0, 4));
        emit_word(ADDIU(3, 3, 1));
        run_prog();
        assert(psxRegs.GPR.r[2] == (taken ? 0x1234 : 0x867f7871));
    }

    /* A load into the base drops its constant. */
    memcpy(ram + 0x20100, "\x10\x00\x80\x1f", 4);
    cop2_n = 0;
    emit_li(4, 0x80020100);
    emit_word(spad_op(0x23, 4, 0, 4));
    emit_word(0);
    emit_word(spad_op(0x23, 2, 0, 4));
    emit_word(ADDIU(3, 3, 1));
    run_prog();
    assert(psxRegs.GPR.r[2] == 0x867f7871);
    prepare = NULL;
}

/* Stores by region with the base set in an earlier block and as a
   constant, in and out of a delay slot, with a fixed, a pool and the zero
   register as the value: write LUT reads, helper calls and calls of the
   shared store routine (the other scratchpad windows, then RAM through
   the write LUT). */
static void check_stores(void)
{
    static const struct {
        u32 addr;
        u8 op, wlut, helper, spad;	/* base from an earlier block */
        u8 kwlut, khelper, kspad;	/* constant base */
    } stores[] = {
        { 0x80020000, 0x2b, 0, 0, 0, 0, 0, 0 },	/* sw: KSEG0 */
        { 0x80020003, 0x28, 0, 0, 0, 0, 0, 0 },	/* sb */
        { 0x801ffffe, 0x29, 0, 0, 0, 0, 0, 0 },	/* sh: the last halfword */
        { 0x80200000, 0x2b, 1, 0, 1, 0, 0, 0 },	/* a KSEG0 mirror */
        { 0x00020004, 0x2b, 1, 0, 1, 0, 0, 0 },	/* KUSEG */
        { 0x007ffffc, 0x2b, 1, 0, 1, 0, 0, 0 },	/* the last mirror word */
        { 0xa0020006, 0x29, 1, 0, 1, 0, 0, 0 },	/* sh: KSEG1 */
        { 0x80020002, 0x2b, 1, 1, 1, 1, 1, 1 },	/* misaligned */
        { 0x00020001, 0x29, 1, 1, 1, 1, 1, 1 },	/* misaligned in KUSEG */
        { 0x1f800000, 0x2b, 0, 0, 0, 0, 0, 0 },	/* the scratchpad */
        { 0x1f8003ff, 0x28, 0, 0, 0, 0, 0, 0 },	/* sb: its last byte */
        { 0x1f800002, 0x2b, 0, 0, 0, 0, 0, 0 },	/* low bits masked */
        { 0x9f800010, 0x2b, 0, 0, 1, 0, 0, 0 },	/* through KSEG0 */
        { 0xbf8003fc, 0x29, 0, 0, 1, 0, 0, 0 },	/* sh: through KSEG1 */
        { 0x1f800400, 0x2b, 1, 1, 1, 0, 1, 0 },	/* I/O: the helper */
        { 0x1f801100, 0x29, 1, 1, 1, 0, 1, 0 },	/* the timer */
        { 0x3f800010, 0x2b, 1, 1, 1, 0, 1, 0 },	/* the scratchpad page at 3f80 */
        { 0x00800000, 0x2b, 1, 1, 1, 1, 1, 1 },	/* past the mirrors */
        { 0xbfc00100, 0x2b, 1, 1, 1, 1, 1, 1 },	/* the BIOS */
    };
    /* While isolated, RAM stores take the helper: KUSEG and KSEG0 lose
       their first 2 MiB, KSEG1 and mirrors write. The scratchpad stays. */
    static const struct { u32 addr; u8 helper; } isolated[] = {
        { 0x80020000, 1 }, { 0x00020000, 1 }, { 0xa0020000, 1 },
        { 0x80220000, 1 }, { 0x1f800010, 0 },
    };
    static const u8 rts[] = { 2, 9, 0 };	/* fixed, pool, zero */
    static const s16 offs[] = { 0, -0x8000, 0x7fff };

    prepare = prepare_spad;
    for (unsigned i = 0; i < sizeof(stores) / sizeof(*stores); i++)
        for (int known = 0; known < 2; known++)
        for (int slot = 0; slot < 2; slot++) {
            u32 a = stores[i].addr;
            s16 off = offs[(i + slot) % 3];
            int sp = (a >> 29 == 0 || a >> 29 == 4 || a >> 29 == 5)
                && (a & 0x1fffffff) >> 10 == 0x1f800000 >> 10;
            unsigned wlut = known ? stores[i].kwlut : stores[i].wlut;
            unsigned helper = known ? stores[i].khelper : stores[i].helper;
            unsigned spad = known ? stores[i].kspad : stores[i].spad;

            /* Without split tails, the routine writes the KUSEG
               scratchpad too. */
            if (!SPLIT_TAILS && !known && sp && !(a >> 29))
                spad = 1;
            cop2_n = 0;
            emit_li(2, 0x12345678);
            emit_li(9, 0x9abcdef0);
            li_end = !known;
            emit_li(8, a - off);
            li_end = 0;
            if (slot)
                emit_word(BEQ(0, 0, 1));
            emit_word(spad_op(stores[i].op, rts[(i + known) % 3], off, 8));
            emit_word(ADDIU(3, 3, 1));
            wlut_reads = 0;
            memset(contract_calls, 0, sizeof(contract_calls));
            run_prog();
            assert(exec_calls == 0 && helper_calls == helper);
            assert(wlut_reads == wlut);
            assert(contract_calls[RV32_CALL_SPAD_STORE] == spad);
        }

    spad_isolate = 1;
    for (unsigned i = 0; i < sizeof(isolated) / sizeof(*isolated); i++)
        for (int known = 0; known < 2; known++) {
            cop2_n = 0;
            emit_li(2, 0x12345678);
            li_end = !known;
            emit_li(8, isolated[i].addr);
            li_end = 0;
            emit_word(spad_op(0x2b, 2, 0, 8));
            emit_word(ADDIU(3, 3, 1));
            run_prog();
            assert(helper_calls == isolated[i].helper);
        }
    spad_isolate = 0;

    /* A data word on a code page, then the first code word through KSEG1:
       both take the helper, which invalidates the block. */
    for (int known = 0; known < 2; known++) {
        cop2_n = 0;
        emit_li(2, 0x12345678);
        li_end = !known;
        emit_li(8, 0x80010ff0);
        emit_li(9, 0xa0010000);
        li_end = 0;
        emit_word(spad_op(0x2b, 2, 0, 8));
        emit_word(spad_op(0x2b, 0, 0, 9));
        emit_word(ADDIU(3, 3, 1));
        run_prog();
        assert(helper_calls == 2 && rec.stats.pages >= 1);
        assert(psxMemRead32(&psxRegs, 0x80010ff0) == 0x12345678);
    }

    /* A load into the base: the store in its delay slot uses the old
       value, the next one the loaded address. */
    memcpy(ram + 0x20100, "\x00\x02\x02\x80", 4);
    cop2_n = 0;
    emit_li(2, 0x12345678);
    emit_li(4, 0x80020100);
    emit_li(8, 0x80020300);
    emit_word(spad_op(0x23, 8, 0, 4));
    emit_word(spad_op(0x2b, 2, 0, 8));
    emit_word(spad_op(0x2b, 2, 4, 8));
    emit_word(ADDIU(3, 3, 1));
    run_prog();
    assert(psxMemRead32(&psxRegs, 0x80020300) == 0x12345678);
    assert(psxMemRead32(&psxRegs, 0x80020204) == 0x12345678);
    prepare = NULL;
}

/* page_code bits: CODE from translations (blocks and step blocks) until
   invalidation or a flush; NOWRITE from the write LUT at setup, isolation,
   reset and state loads. Each stays when the other changes. */
static void check_store_tags(void)
{
    const u32 src[] = {0x24420001, 0x1000ffff, 0};	/* addiu v0, 1; b . */
    const u32 chunk0 = 0xa0600000 >> PSXM_SHIFT, chunk1 = 0x80080000 >> PSXM_SHIFT;
    u32 word;
    int keep;

    program_pc = 0x80010000;
    load_words(program_pc, src, 3);
    load_words(0x80011000, src, 3);
    setup_program();
    jit_setup();
    for (unsigned p = 0; p < PAGES; p++)
        assert(!rec.page_code[p]);
    assert(ram_word(program_pc, &word) && compile(program_pc, word));
    assert(rec.page_code[16] == RV32REC_PAGE_CODE);
    map_test_ram(1);
    for (unsigned p = 0; p < PAGES; p++)
        assert(rec.page_code[p] == (p == 16 ? 3 : RV32REC_PAGE_NOWRITE));
    flush_all();
    for (unsigned p = 0; p < PAGES; p++)
        assert(rec.page_code[p] == RV32REC_PAGE_NOWRITE);
    assert(compile(program_pc, word) && rec.page_code[16] == 3);
    /* Through KSEG1 */
    psxCpu->Clear(0xa0010000, 1);
    assert(rec.page_code[16] == RV32REC_PAGE_NOWRITE && !find_block(program_pc));
    map_test_ram(0);
    for (unsigned p = 0; p < PAGES; p++)
        assert(!rec.page_code[p]);
    assert(ram_word(0x80011000, &word));
    compile_step(0x80011000, word, &keep);
    assert(keep && rec.page_code[17] == RV32REC_PAGE_CODE);

    /* Without a notification: a KSEG1 mirror unmapped (pages 0-127) and a
       KSEG0 chunk mapped elsewhere (128-255) */
    for (unsigned how = 0; how < 3; how++)
        for (int changed = 1; changed >= 0; changed--) {
            write_lut[chunk0] = changed ? (uintptr_t)-1 : read_lut[chunk0];
            write_lut[chunk1] = read_lut[chunk1] + (changed ? 4096 : 0);
            switch (how) {
            case 0: psxRec.Reset(); break;
            case 1: psxCpu->Notify(R3000ACPU_NOTIFY_AFTER_LOAD_STATE, NULL); break;
            case 2: jit_setup(); break;
            }
            for (unsigned p = 0; p < PAGES; p++)
                assert(rec.page_code[p]
                    == (changed && p < 256 ? RV32REC_PAGE_NOWRITE : 0));
        }
    jit_free();
    psxInt.Shutdown();
}

/* Cached registers are not loaded again before the next join. */
static void check_regcache_loads(void)
{
    /* t0 = 1..10: four reads of t0 and t2 per iteration */
    const u32 loop[] = {
        ADDIU(8, 8, 1), ADDU(9, 9, 8), 0x290a000a, 0x1540fffc, 0,
        0x1000ffff, 0,
    };
    unsigned before;

    load_words(0x80010000, loop, 7);
    setup_program();
    jit_setup();
    psxRegs.next_interupt = stop_cycle = 100000;
    {
        u32 word;
        u8 *body;

        assert(ram_word(0x80010000, &word));
        body = compile(0x80010000, word);
        assert(body);
        gpr_loads = 0;
        run_block(&psxRegs, body);
        before = gpr_loads;
    }
    /* t0 and t1 once per iteration: 10 iterations, and the fixed
       registers at entry and after the fast-forward call of b . */
    assert(ff_calls[2] == 1 && before == 20 + 7 + 7);
    jit_free();
    psxInt.Shutdown();
}

/* Guest registers in host s5-s11 while generated code runs */
static const u8 fixed_regs[] = {2, 3, 4, 16, 1, 31, 29};
static u32 fixed_n;

static void prepare_fixed(void)
{
    psxRegs.GPR.n.a1 = fixed_n;
    psxRegs.GPR.n.t1 = 0x1f801100;	/* IO_TIMER */
}

static void count_fixed(void)
{
    memset(gpr_reg_loads, 0, sizeof(gpr_reg_loads));
    memset(gpr_reg_stores, 0, sizeof(gpr_reg_stores));
    helper_calls = exec_calls = 0;
}

static unsigned fixed_accesses(void)
{
    unsigned n = 0;

    for (unsigned k = 0; k < sizeof(fixed_regs); k++)
        n += gpr_reg_loads[fixed_regs[k]] + gpr_reg_stores[fixed_regs[k]];
    return n;
}

static void prepare_sw_irq(void)
{
    psxRegs.CP0.n.Cause = 0x100;
    psxRegs.GPR.n.t0 = 0x101;
}

/* Builds the block with SWL t0, 0(t1) in the delay slot, a fallback,
   then restores the slot and requests invalidation for it. */
static void compile_swl_slot(void)
{
    u32 word = (program_pc & 0x1fffff) / 4, *slot = (u32 *)ram + word + 3, w = *slot;

    *slot = 0xa9280000;
    assert(compile(program_pc, word));
    *slot = w;
    rec_clear(program_pc + 12, 1);
}

/* Linked blocks and JR hits keep the fixed registers in host registers:
   their psxRegs accesses do not grow with the iteration count. Helpers
   with explicit arguments keep them; exec_one() reads and writes them. */
static void check_fixed_regs(void)
{
    /* main: addiu v0, 1; jal f; addiu v1, 1; slt at, v1, a1;
       bne at, zero, main; nop; b .; nop */
    const u32 main_[] = {
        0x24420001, 0x0c004400, 0x24630001, 0x0065082a,
        0x1420fffb, 0, 0x1000ffff, 0,
    };
    /* f: addu a0, v0; lw t0, 0(t1) (I/O helper); addiu t2, 1;
       addu sp, t0; jr ra; addiu s0, 2 */
    const u32 f[] = {0x00822021, 0x8d280000, 0x254a0001, 0x03a8e821, 0x03e00008, 0x26100002};
    /* exec_one between translated uses: mult v0, v1; mflo s0 (fallback
       writes s0); addu a0, s0 (native reads it); lui t3, 0x8002;
       lw ra, 0(t3); addu v1, ra, v0 (the load drains in exec_one);
       mfc0 at, SR; addu v0, at, v0; b .; nop */
    const u32 ex[] = {
        0x00430018, 0x00008012, 0x00902021, 0x3c0b8002, 0x8d7f0000,
        0x03e21821, 0x40016000, 0x00221021, 0x1000ffff, 0,
    };
    unsigned counts[2];

    load_words(0x80010000, main_, 8);
    load_words(0x80011000, f, 6);
    prepare = prepare_fixed;
    for (unsigned k = 0; k < 2; k++) {
        fixed_n = k ? 60 : 15;
        stop_cycle = 20000;
        run_check(0x80010000, 0, count_fixed);
        counts[k] = fixed_accesses();
        /* The I/O helper runs in every iteration; exec_one() never. */
        assert(helper_calls >= fixed_n && exec_calls == 0);
        assert(psxRegs.GPR.n.v1 == fixed_n && psxRegs.GPR.n.s0 == 2 * fixed_n);
    }
    assert(counts[0] == counts[1]);
    prepare = NULL;

    stop_cycle = 300;
    check_program(ex, 10, 0x80012000, 0);
    assert(psxRegs.GPR.n.ra == 0x1234 && psxRegs.GPR.n.s0 == psxRegs.GPR.n.lo);

    /* MTC0 SR unmasks a software IRQ: exec_one() also runs the next
       instruction, which writes v0, before the exception. */
    {
        /* li v0, 5; mtc0 t0, SR; addiu v0, 1; b .; nop */
        const u32 prog[] = {0x24020005, 0x40886000, 0x24420001, 0x1000ffff, 0};

        load_words(0x80000080, (const u32[]){0x1000ffff, 0}, 2);
        prepare = prepare_sw_irq;
        sw_irq_test = 1;
        stop_cycle = 100;
        check_program(prog, 5, 0x80013000, 1);
        assert(psxRegs.GPR.n.v0 == 6);
        sw_irq_test = 0;
        prepare = NULL;
    }

    /* A branch whose delay slot runs in exec_one(): the slot is replaced
       after the block is built and run as the new instruction. */
    {
        /* li v0, 5; li v1, 7; b +1; addu v0, v1; b .; nop */
        const u32 prog[] = {
            0x24020005, 0x24030007, 0x10000001, 0x00431021, 0x1000ffff, 0,
        };

        load_words(0x80014000, prog, 6);
        stop_cycle = 100;
        run_check(0x80014000, 0, compile_swl_slot);
        assert(psxRegs.GPR.n.v0 == 12);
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
    src[n++] = 0x10000001; /* b +1: a new block, where a0 and a1 are unknown */
    src[n++] = 0;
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

/* Capped budgets with fractional steps; distant events match the interpreter. */
static void check_budget_limit(void)
{
    static const u32 steps[] = {0x10000, 0x18000, 0x22000, 0x38000};
    static const s32 dists[] = {1, 2, 32766, 32767, 32768, 100000, 0x7fffffff};
    const u32 loop[] = {0x24630001, 0x1000fffe, 0};
    u32 saved = psxRegs.subCycleStep;

    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); i++)
        for (unsigned k = 0; k < sizeof(dists) / sizeof(*dists); k++)
            for (u32 sub = 0; sub < 0x10000; sub += 0x7fff) {
                s32 d = dists[k] < BUDGET_CYCLES ? dists[k] : BUDGET_CYCLES;
                s32 n;

                psxRegs.subCycleStep = steps[i];
                psxRegs.subCycle = sub;
                psxRegs.cycle = 0xfffff000;
                psxRegs.next_interupt = psxRegs.cycle + dists[k];
                n = budget(&psxRegs);
                assert(n > 0);
                assert(sub + (u64)n * steps[i] >= (u64)d << 16);
                assert(sub + (u64)(n - 1) * steps[i] < (u64)d << 16);
            }
    psxRegs.subCycleStep = saved;
    psxRegs.subCycle = 0;
    stop_cycle = 200000;
    check_program(loop, 3, 0x80010100, 0);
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

/* Compiles src at 0x80010000, changes the word at index w and clears it:
   the block must go when it depends on that word. */
static void check_request_clear(const u32 *src, unsigned count, unsigned w)
{
    u32 word;

    program_pc = 0x80010000;
    load_words(program_pc, src, count);
    setup_program();
    jit_setup();
    assert(ram_word(program_pc, &word));
    assert(compile(program_pc, word));
    ((u32 *)ram)[word + w] = 0x24020007;	/* addiu v0, zero, 7 */
    rec_clear(program_pc + 4 * w, 1);
    assert(!find_block(program_pc));
    jit_free();
    psxInt.Shutdown();
}

/* Exits that ask the dispatcher to run an instruction */
static void check_requests(void)
{
    /* The requested word and a branch slot that decided the request */
    check_request_clear((const u32[]){0x40026000, 0, 0x1000ffff, 0}, 4, 0);
    check_request_clear((const u32[]){0x24030001, 0x40026000, 0x1000ffff, 0}, 4, 1);
    check_request_clear((const u32[]){0x24030001, 0x10000002, 0x40026000, 0,
        0x1000ffff, 0}, 6, 2);

    /* No event test between the request and the code after it: the
       event is due at the next branch, as in the interpreter. */
    for (int precise = 0; precise < 2; precise++) {
        const u32 src[] = {
            0x10000001, 0,	/* b +1: sets next_interupt from the events */
            0x3c081f80, 0x35081108,	/* t0 = IO_EVENT */
            0x24050001,	/* addiu a1, zero, 1 */
            0xad050000,	/* sw a1, 0(t0): event in 1 cycle */
            0x24630001, 0x24630001, 0x24630001,	/* addiu v1, 1: now due */
            precise ? 0x8c070000 : 0x40026000,	/* lw a3, 0(zero) or mfc0 v0, SR */
            0x24630001, 0x24630001, 0x24630001,
            0x1000ffff, 0,	/* b . */
        };

        stop_cycle = 200;
        exec_calls = 0;
        load_words(0x80010000, src, 15);
        run_check(0x80010000, 0, precise ? set_precise : NULL);
        assert(event_hits == 1 && exec_calls >= 1);
    }
    rec.env.precise = 0;

    /* A load that the interpreter runs, then a branch that reads the old
       value, its slot, and the code after it */
    {
        const u32 src[] = {
            0x8c820000,	/* lw v0, 0(a0) */
            0x10400002,	/* beq v0, zero, +2: v0 is still 0 */
            0x24630001,	/* addiu v1, 1 */
            0x2463000a,	/* addiu v1, 10 */
            0x24630064,	/* addiu v1, 100 */
            0x1000ffff, 0,
        };

        stop_cycle = 200;
        load_words(0x80010000, src, 7);
        run_check(0x80010000, 0, set_precise);
        rec.env.precise = 0;
        assert(psxRegs.GPR.r[3] == 101 && psxRegs.GPR.r[2] == 0x1234);
    }

    /* Branches with a slot that the interpreter runs are requested before
       the branch and its link: JALR rd == rs and BGEZAL ra. */
    {
        const u32 src[] = {
            0x3c098001, 0x35290010,	/* t1 = 0x80010010 */
            0x01204809,	/* jalr t1, t1 */
            0x40026000,	/* mfc0 v0, SR */
            0x07f10002,	/* bgezal ra, +2 */
            0x40036000,	/* mfc0 v1, SR */
            0x24040001,	/* addiu a0, 1 (skipped) */
            0x1000ffff, 0,
        };

        stop_cycle = 200;
        exec_calls = 0;
        load_words(0x80010000, src, 9);
        run_check(0x80010000, 0, NULL);
        /* The next BGEZAL runs with the MFC0 load pending. */
        assert(exec_calls >= 1 && psxRegs.GPR.r[9] == 0x80010010);
        assert(psxRegs.GPR.r[31] == 0x80010018);
    }

    /* A store that the interpreter runs changes code after it: the stale
       translation is not run again. */
    {
        const u32 src[] = {
            0x3c088001, 0x35080024,	/* t0 = 0x80010024 (word 9) */
            0x3c0a2463, 0x354a0001,	/* t2 = addiu v1, v1, 1 */
            0x240b0003,	/* addiu t3, zero, 3 */
            0xad0a0000,	/* loop: sw t2, 0(t0) */
            0x256bffff,	/* addiu t3, -1 */
            0, 0,
            0x24630064,	/* addiu v1, 100: replaced by the store */
            0x1560fffa,	/* bne t3, zero, loop */
            0,
            0x1000ffff, 0,
        };

        stop_cycle = 400;
        load_words(0x80010000, src, 14);
        run_check(0x80010000, 0, set_precise);
        rec.env.precise = 0;
        assert(psxRegs.GPR.r[3] == 3);
    }
}

/* HI/LO and multiply/divide in delay slots: translated with JR lookups,
   branches that read the register the slot writes, stalls, rd 0, pool and
   fixed registers across the stall helper, and an event that a stall in a
   slot makes due. */
static void check_muldiv_slot(void)
{
    static const int mults[] = {CYCLE_MULT_DEFAULT, 125};

    for (int stalls = 0; stalls < 2; stalls++)
    for (unsigned m = 0; m < 2; m++)
    for (u32 delay = 4; delay <= 28; delay += 24) {
        const u32 src[] = {
            0x240204d2,	/* addiu v0, zero, 1234 */
            0x2409004d,	/* addiu t1, zero, 77 */
            0x3c118003,	/* lui s1, 0x8003 */
            0x240b0005,	/* addiu t3, zero, 5 */
            0x240c0003,	/* addiu t4, zero, 3 */
            0x00490018,	/* loop: mult v0, t1 */
            0x0c004024,	/* jal func */
            0x256b0001,	/* addiu t3, 1 */
            0xae220000,	/* sw v0, 0(s1) */
            0x004b1021,	/* addu v0, v0, t3 */
            0x0049001a,	/* div v0, t1 */
            0x14490002,	/* bne v0, t1, +2 */
            0x00001010,	/* mfhi v0: after the test */
            0x256b0064,	/* addiu t3, 100 */
            0x00000012,	/* mflo zero */
            0x258cffff,	/* addiu t4, -1 */
            0x1580fff4,	/* bne t4, zero, loop */
            0x00005012,	/* mflo t2 */
            0xae2a0004,	/* sw t2, 4(s1) */
            0xae2b0008,	/* sw t3, 8(s1) */
            0x3c081f80, 0x35081108,	/* t0 = IO_EVENT */
            0x24050000 | delay,	/* addiu a1, zero, delay */
            0xad050000,	/* sw a1, 0(t0): event in delay cycles */
            0x0049001a,	/* div v0, t1 */
            0x10000001,	/* b +1 */
            0x00005012,	/* mflo t2: stalls past the event */
            0xae2a000c,	/* sw t2, 12(s1) */
            0x3c098001, 0x35290080,	/* t1 = 0x80010080 */
            0x01204809,	/* jalr t1, t1 */
            0x00003010,	/* mfhi a2 */
            0xae290010,	/* sw t1, 16(s1) */
            0xae260014,	/* sw a2, 20(s1) */
            0x1000ffff, 0,	/* b . */
            0x03e00008,	/* func: jr ra */
            0x00001012,	/* mflo v0 */
        };

        disable_stalls = !stalls;
        cycle_mult = mults[m];
        stop_cycle = 800;
        exec_calls = 0;
        load_words(0x80010000, src, 38);
        run_check(0x80010000, 0, NULL);
        assert(exec_calls == 0 && rec.stats.reason[RV32REC_X_JUMP] >= 1);
    }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* MULT, MULTU, DIV, DIVU, MFHI, MFLO, MTHI and MTLO run without exec_one()
   and match the interpreter: signs, division by zero, INT_MIN / -1, the
   stall with and without DisableStalls, fixed, pool and zero rd, and an
   event that the stall makes due. */
/* With 30000 loop iterations, MULT is instruction 90003 of the block:
   90003 * 0x174d0 leaves 0xffff4370 in the low word, and subCycle 0xc000
   carries into the cycle count. */
static void prepare_carry(void)
{
    psxRegs.subCycleStep = 0x174d0;
    psxRegs.subCycle = 0xc000;
}

static void check_muldiv_native(void)
{
    /* INT_MIN / -1 is checked below: the reference divides in C. */
    static const u32 pairs[][2] = {
        {1234, 77}, {0xfffffffe, 3}, {5, 0},
        {0x80000000, 0}, {0xffffffff, 0xffffffff}, {0x7fffffff, 0x10000},
        {0, 0}, {0x12345, 0xfffff000}, {0x00100000, 3}, {0x100, 3},
        {0xffefffff, 3}, {0x00200000, 7},
        /* clz of rs (MULTU) at 10, 11, 21, 22 and 31 */
        {1u << 21, 5}, {1u << 20, 5}, {1u << 10, 5}, {1u << 9, 5}, {1, 5},
        /* rs ^ (rs >> 21) for negative rs (MULT) */
        {0xfff00000, 5}, {0xffe00000, 5}, {0x80000000, 5},
    };
    static const int mults[] = {CYCLE_MULT_DEFAULT, 100, 125};
    u32 src[64];

    for (unsigned p = 0; p < sizeof(pairs) / sizeof(*pairs); p++)
        for (int stalls = 0; stalls < 2; stalls++)
        for (unsigned m = 0; m < 3; m++)
        for (u32 delay = 4; delay <= 28; delay += 24) {
            unsigned n = 0;

            /* lui/ori v0 and t1; s1 = 0x80030000; each op, then MFHI and
               MFLO to fixed, pool and zero registers, both stored */
            src[n++] = 0x3c020000 | pairs[p][0] >> 16;	/* lui v0 */
            src[n++] = 0x34420000 | (pairs[p][0] & 0xffff);	/* ori v0 */
            src[n++] = 0x3c090000 | pairs[p][1] >> 16;	/* lui t1 */
            src[n++] = 0x35290000 | (pairs[p][1] & 0xffff);	/* ori t1 */
            src[n++] = 0x3c118003;	/* lui s1, 0x8003 */
            for (u32 f = 0x18; f <= 0x1b; f++) {
                src[n++] = 0x00490000 | f;	/* op v0, t1 */
                src[n++] = 0x00002010;	/* mfhi a0 (fixed) */
                src[n++] = 0x00005012;	/* mflo t2 (pool) */
                src[n++] = 0x00000010;	/* mfhi zero */
                src[n++] = 0xae240000 | (f - 0x18) * 8;	/* sw a0, (s1) */
                src[n++] = 0xae2a0004 | (f - 0x18) * 8;	/* sw t2, 4(s1) */
            }
            /* MTHI/MTLO right after MULT, with zero and other sources */
            src[n++] = 0x00490018;	/* mult v0, t1 */
            src[n++] = 0x00000011;	/* mthi zero */
            src[n++] = 0x00400013;	/* mtlo v0 */
            src[n++] = 0x00001810;	/* mfhi v1 */
            src[n++] = 0x00005812;	/* mflo t3 */
            src[n++] = 0xae230020;	/* sw v1, 32(s1) */
            src[n++] = 0xae2b0024;	/* sw t3, 36(s1) */
            src[n++] = 0x01200011;	/* mthi t1 */
            src[n++] = 0x00000013;	/* mtlo zero */
            src[n++] = 0x00001810;	/* mfhi v1 */
            src[n++] = 0x00005812;	/* mflo t3 */
            src[n++] = 0xae230028;	/* sw v1, 40(s1) */
            src[n++] = 0xae2b002c;	/* sw t3, 44(s1) */
            /* DIV, then MULT replaces the busy cycle before MFLO */
            src[n++] = 0x0049001a;	/* div v0, t1 */
            src[n++] = 0x00490019;	/* multu v0, t1 */
            src[n++] = 0x00006012;	/* mflo t4 */
            src[n++] = 0xae2c0030;	/* sw t4, 48(s1) */
            /* An event that the MFLO stall makes due */
            src[n++] = 0x3c081f80;	/* lui t0, 0x1f80 */
            src[n++] = 0x35081108;	/* ori t0, 0x1108 (IO_EVENT) */
            src[n++] = 0x24090000 | delay;	/* li t1, delay */
            src[n++] = 0xad090000;	/* sw t1, 0(t0): event in delay cycles */
            src[n++] = 0x0049001a;	/* div v0, t1 */
            src[n++] = 0x00006012;	/* mflo t4: stalls past the event */
            src[n++] = 0xae2c0034;	/* sw t4, 52(s1) */
            src[n++] = 0x24420001;	/* addiu v0, 1 */
            src[n++] = 0x1000ffff;	/* b . */
            src[n++] = 0;
            disable_stalls = !stalls;
            cycle_mult = mults[m];
            stop_cycle = 600;
            exec_calls = muldiv_calls = 0;
            load_words(0x80010000, src, n);
            run_check(0x80010000, 0, NULL);
            assert(exec_calls == 0);
        }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;

    /* The latency uses clz * 187 >> 11 for clz / 11. */
    for (u32 lz = 0; lz < 32; lz++)
        assert((lz * 187) >> 11 == lz / 11);

    /* The simulator's RV32M against independent values */
    assert(rv32_muldiv(1, 0x80000000, 0x80000000) == 0x40000000);
    assert(rv32_muldiv(1, 0xffffffff, 2) == 0xffffffff);
    assert(rv32_muldiv(3, 0xffffffff, 0xffffffff) == 0xfffffffe);
    assert(rv32_muldiv(4, 7, 0) == 0xffffffff && rv32_muldiv(6, 7, 0) == 7);
    assert(rv32_muldiv(4, 0x80000000, 0xffffffff) == 0x80000000);
    assert(rv32_muldiv(6, 0x80000000, 0xffffffff) == 0);
    assert(rv32_muldiv(4, 0xfffffff9, 2) == 0xfffffffd && rv32_muldiv(6, 0xfffffff9, 2) == 0xffffffff);
    assert(rv32_muldiv(5, 7, 0) == 0xffffffff && rv32_muldiv(7, 7, 0) == 7);
    assert(rv32_muldiv(5, 0xfffffff9, 2) == 0x7ffffffc && rv32_muldiv(7, 0xfffffff9, 2) == 1);

    /* A long loop: (s3 + n) * subCycleStep passes 2^32 before MULT and
       MFHI, and the cycle count wraps. */
    {
        /* li t5, 40000; loop: addiu t5, -1; bne t5, zero, loop; nop;
           mult v0, v0; mfhi a0; mflo t2; div v0, t5; mflo t3; b .; nop */
        const u32 prog[] = {
            0x3c0e0000, 0x35ce9c40, 0x25ceffff, 0x15c0fffe, 0,
            0x00420018, 0x00002010, 0x00005012, 0x004e001a, 0x00005812,
            0x1000ffff, 0,
        };

        load_words(0x80010000, prog, 12);
        for (int w = 0; w < 2; w++) {
            prepare = w ? prepare_wrap : NULL;
            wrap_base = 0xfffd0000;
            stop_cycle = w ? wrap_base + 400000 : 400000;
            exec_calls = muldiv_calls = 0;
            run_check(0x80010000, 0, NULL);
            /* MULT ran, and MFHI stalled on its slow path */
            assert(exec_calls == 0 && psxRegs.muldivBusyCycle && muldiv_calls >= 1);
        }
        prepare = NULL;

        /* li t6, 30000; the same code after it */
        const u32 head[] = {0x3c0e0000, 0x35ce7530};
        load_words(0x80010000, head, 2);
        prepare = prepare_carry;
        stop_cycle = 600000;
        exec_calls = muldiv_calls = 0;
        run_check(0x80010000, 0, NULL);
        assert(exec_calls == 0 && psxRegs.muldivBusyCycle && muldiv_calls >= 1);
        prepare = NULL;
    }

    /* DisableStalls on, off, on with the same block: the code is dropped
       and built for the new setting. */
    {
        /* mult v0, v0; b .; nop */
        const u32 prog[] = {0x00420018, 0x1000ffff, 0};
        u32 busy[3];

        load_words(0x80010000, prog, 3);
        program_pc = 0x80010000;
        stop_cycle = 100;
        setup_program();
        jit_setup();
        for (int k = 0; k < 3; k++) {
            Config.DisableStalls = k == 1;
            psxRec.ApplyConfig();
            assert(rec.env.stalls == (k != 1) && (k == 0 || rec.block_count == 0));
            psxRegs.pc = 0x80010000;
            psxRegs.muldivBusyCycle = 0;
            psxRegs.stop = 0;
            psxRegs.interrupt |= 1 << PSXINT_SIO;
            psxRegs.event_cycles[PSXINT_SIO] = psxRegs.next_interupt = psxRegs.cycle + 100;
            stop_cycle = psxRegs.cycle + 100;
            rec_execute(&psxRegs);
            busy[k] = psxRegs.muldivBusyCycle;
        }
        assert(busy[0] && !busy[1] && busy[2]);
        psxInt.Shutdown();
        Config.DisableStalls = 0;
    }

    /* DIV INT_MIN, -1 and MULT/MULTU of the same operands against
       independent values */
    {
        const u32 prog[] = {
            0x3c028000,	/* lui v0, 0x8000 */
            0x2409ffff,	/* li t1, -1 */
            0x0049001a,	/* div v0, t1 */
            0x00002010,	/* mfhi a0 */
            0x00005012,	/* mflo t2 */
            0x00490018,	/* mult v0, t1 */
            0x00001810,	/* mfhi v1 */
            0x00005812,	/* mflo t3 */
            0x00490019,	/* multu v0, t1 */
            0x00006010,	/* mfhi t4 */
            0x00006812,	/* mflo t5 */
            0x1000ffff, 0,
        };

        load_words(0x80010000, prog, 13);
        program_pc = 0x80010000;
        stop_cycle = 200;
        setup_program();
        jit_setup();
        psxRegs.next_interupt = stop_cycle;
        exec_calls = 0;
        rec_execute(&psxRegs);
        assert(exec_calls == 0);
        assert(psxRegs.GPR.n.a0 == 0 && psxRegs.GPR.n.t2 == 0x80000000);
        assert(psxRegs.GPR.n.v1 == 0 && psxRegs.GPR.n.t3 == 0x80000000);
        assert(psxRegs.GPR.n.t4 == 0x7fffffff && psxRegs.GPR.n.t5 == 0x80000000);
        psxInt.Shutdown();
    }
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

/* A code-space cut after a load still depends on its next instruction.
   Without room for that instruction, the load stays pending at the cut:
   the exit is unlinked. */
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
        src, 2, &words, &covered, exits, &nexits, NULL);
    assert(size <= room && words == 1 && covered == 2 && nexits == 0);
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
    assert(!ab->linked && rd32(ab->slot) == 0x00000013
        && rd32(ab->slot + 4) == 0x00000013);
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

/* A linked head must identify its own PC even when the last dispatcher
   entry was several blocks earlier. Unlinking resumes the normal exit. */
static void check_link_exit(void)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};

    for (unsigned s = 0; s < 3; s++) {
        u32 a = segments[s] + 0x10000, b = a + 0x1000;
        const u32 src_a[] = {0x24420001, 0x08000000 | ((b >> 2) & 0x3ffffff), 0};
        const u32 src_b[] = {0x24630001, 0x08000000 | ((a >> 2) & 0x3ffffff), 0};

        for (unsigned far = 0; far < 2; far++) {
            u8 *ba, *bb;
            struct link *ab;
            u64 ret;

            load_words(a, src_a, 3);
            load_words(b, src_b, 3);
            program_pc = a;
            stop_cycle = 10000;
            setup_program();
            jit_setup();
            compile_at(a);
            if (far)
                rec.code_ptr += 3 << 19;
            compile_at(b);
            ba = find_block(a);
            bb = find_block(b);
            ab = find_link(b, 1);
            assert(ba && bb && ab && ab->linked && find_link(a, 1)->linked);
            for (unsigned budget = 1; budget <= 24; budget++) {
                unsigned blocks = (budget + 2) / 3;

                psxRegs.pc = 0xdeadbeec;
                psxRegs.GPR.r[2] = psxRegs.GPR.r[3] = 0;
                ret = sim_enter(&psxRegs, ba, budget);
                assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == 3 * blocks);
                assert(psxRegs.pc == (blocks & 1 ? b : a));
                assert(psxRegs.GPR.r[2] == (blocks + 1) / 2 && psxRegs.GPR.r[3] == blocks / 2);
            }
            /* Entry at the check cannot rely on a caller PC store. */
            for (unsigned k = 0; k < 2; k++) {
                psxGPRRegs saved = psxRegs.GPR;

                psxRegs.pc = 0xdeadbeec;
                ret = sim_enter(&psxRegs, (k ? bb : ba) - (RV32REC_BODY - RV32REC_CHECK), 0);
                assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == 0);
                assert(psxRegs.pc == (k ? b : a));
                assert(!memcmp(&psxRegs.GPR, &saved, sizeof(saved)));
            }
            link_clear(ab);
            assert(pub_code == ab->slot && pub_size == RV32REC_SLOT);
            psxRegs.pc = 0xdeadbeec;
            psxRegs.GPR.r[2] = psxRegs.GPR.r[3] = 0;
            ret = sim_enter(&psxRegs, ba, 100);
            assert((u32)ret == 2 * RV32REC_X_BRANCH + 1 && ret >> 32 == 3);
            assert(psxRegs.pc == b && psxRegs.GPR.r[2] == 1 && psxRegs.GPR.r[3] == 0);
            link_set(ab, bb);
            assert(pub_code == ab->slot && pub_size == RV32REC_SLOT);
            psxRegs.pc = 0xdeadbeec;
            ret = sim_enter(&psxRegs, ba, 6);
            assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == 6 && psxRegs.pc == a);
            jit_free();
            psxInt.Shutdown();
        }
    }
}

/* The forward branch target is inside the input, but an earlier J ends
   translation. Its deferred fix must use an unlinked or linked exit. */
static void check_fix_exit(void)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};
    unsigned cases = 0;

    for (unsigned s = 0; s < 3; s++)
    for (unsigned far = 0; far < 2; far++)
    for (unsigned prefix = 0; prefix < 2; prefix++)
    for (unsigned load = 0; load < 2; load++) {
        u32 pc = segments[s] + 0x10000, target = pc + 64, end = pc + 0x2000;
        u32 src[32] = {0};
        u8 *a, *b, *jump = NULL;
        struct link *l;

        if (prefix)
            src[0] = 0x8c820000; /* lw v0, 0(a0): branch uses old v0. */
        src[prefix] = 0x14430000 | (15 - prefix); /* bne v0, v1, target */
        src[prefix + 1] = load ? 0x8c850000 : 0x24a50001;
        src[prefix + 2] = 0x08000000 | ((end >> 2) & 0x3ffffff);
        src[16] = 0x24c60001; /* addiu a2, a2, 1 */
        src[17] = 0x08000000 | ((end >> 2) & 0x3ffffff);
        load_words(pc, src, 32);
        program_pc = pc;
        stop_cycle = 10000;
        setup_program();
        *(u32 *)(ram + 0x20000) = 0x1234;
        jit_setup();
        compile_at(pc);
        a = find_block(pc);
        l = find_link(target, 1);
        assert(a && l && !l->linked);

        /* Locate the deferred jump (jal or c.j), not a direct exit_slot
           branch. */
        for (u8 *p = a; p + 2 <= l->slot; p += 2) {
            u32 w = rd32(p), dest;

            if ((w & 3) != 3)
                w = rv32rec_rvc_expand(w & 0xffff);
            if ((w & 0xfff) != 0x06f)
                continue;
            dest = code_addr(p) + sext((w >> 31 << 20) | (w >> 12 & 0xff) << 12
                | (w >> 20 & 1) << 11 | (w >> 21 & 0x3ff) << 1, 21);
            if (dest == code_addr(l->slot) || dest + 2 == code_addr(l->slot)) {
                assert(!jump);
                jump = p;
            }
        }
        assert(jump);
        if (far)
            rec.code_ptr += 3 << 19;
        compile_at(target);
        b = find_block(target);
        assert(b && l->linked);
        assert(slot_dest(l) == code_addr(b) - (RV32REC_BODY - RV32REC_CHECK));
        assert((rd32(l->slot) & 0x7f) == (far ? 0x37 : 0x6f));

        for (unsigned linked = 0; linked < 2; linked++) {
            if (linked)
                link_set(l, b);
            else
                link_clear(l);
            assert(pub_code == l->slot && pub_size == RV32REC_SLOT);
            for (unsigned taken = 0; taken < 2; taken++)
            for (unsigned due = 0; due < 3; due++) {
                unsigned before = prefix + 2, budget = due ? before + (due == 2) : 100;
                unsigned is_due = due == 1, reaches = taken && !is_due;
                u32 expected_pc = is_due ? (taken ? target : pc + 4 * before)
                    : reaches && !linked ? target : end;
                unsigned instructions = is_due || (reaches && !linked) ? before
                    : reaches ? before + 3 : before + 2;
                u64 ret;

                psxRegs.pc = 0xdeadbeec;
                memset(&psxRegs.GPR, 0, sizeof(psxRegs.GPR));
                psxRegs.GPR.r[2] = taken;
                psxRegs.GPR.r[4] = 0x80020000;
                psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
                psxRegs.dloadVal[0] = psxRegs.dloadVal[1] = 0;
                psxRegs.dloadSel = 0;
                fix_watch[0] = code_addr(jump);
                fix_watch[1] = code_addr(l->slot);
                fix_watch[2] = code_addr(b) - (RV32REC_BODY - RV32REC_CHECK);
                fix_watch[3] = code_addr(b) - RV32REC_BODY + 4;
                memset(fix_seen, 0, sizeof(fix_seen));
                ret = sim_enter(&psxRegs, a, budget);
                assert((u32)ret == 2 * (is_due ? RV32REC_X_DUE : RV32REC_X_BRANCH) + 1);
                assert(ret >> 32 == instructions && psxRegs.pc == expected_pc);
                assert(fix_seen[0] == reaches && fix_seen[1] == reaches);
                assert(fix_seen[2] == (reaches && linked) && fix_seen[3] == 0);
                assert(psxRegs.GPR.r[2] == (prefix ? 0x1234 : taken));
                assert(psxRegs.GPR.r[6] == (reaches && linked));
                if (load && is_due) {
                    assert(psxRegs.GPR.r[5] == 0);
                    assert(psxRegs.dloadReg[0] == 0 && psxRegs.dloadReg[1] == 5);
                    assert(psxRegs.dloadVal[1] == 0x1234);
                } else {
                    assert(psxRegs.GPR.r[5] == (load ? 0x1234 : 1));
                    assert(!psxRegs.dloadReg[0] && !psxRegs.dloadReg[1]);
                }
                cases++;
            }
        }
        memset(fix_watch, 0, sizeof(fix_watch));
        jit_free();
        psxInt.Shutdown();
    }
    printf("conditional fix exit: %u cases\n", cases);
}


static void check_cut_exit(void)
{
    u32 src[RV32REC_BLOCK_INSNS + 2];
    u32 pc = 0x80010000, target = pc + 4 * RV32REC_BLOCK_INSNS;
    u8 *a, *b;
    struct link *l;
    u64 ret;

    for (unsigned i = 0; i < RV32REC_BLOCK_INSNS; i++)
        src[i] = 0x24420001;
    src[RV32REC_BLOCK_INSNS] = 0x1000ffff;
    src[RV32REC_BLOCK_INSNS + 1] = 0;
    load_words(pc, src, RV32REC_BLOCK_INSNS + 2);
    program_pc = pc;
    stop_cycle = 10000;
    setup_program();
    jit_setup();
    compile_at(pc);
    compile_at(target);
    a = find_block(pc);
    b = find_block(target);
    l = find_link(target, 0);
    assert(a && b && l && l->linked);
    link_clear(l);
    assert(pub_code == l->slot && pub_size == RV32REC_SLOT);
    psxRegs.pc = 0xdeadbeec;
    ret = sim_enter(&psxRegs, a, 10000);
    assert((u32)ret == 2 * RV32REC_X_CUT && ret >> 32 == RV32REC_BLOCK_INSNS);
    assert(psxRegs.pc == target && psxRegs.GPR.r[2] == RV32REC_BLOCK_INSNS);
    link_set(l, b);
    psxRegs.pc = 0xdeadbeec;
    ret = sim_enter(&psxRegs, a, RV32REC_BLOCK_INSNS + 1);
    assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == RV32REC_BLOCK_INSNS + 2);
    assert(psxRegs.pc == target);
    jit_free();
    psxInt.Shutdown();
}

static u32 link_irq_pc, link_irq_when, link_irq_cycle, link_irq_sub;
static unsigned link_irq_hops, link_irq_far;

static void prepare_link_irq(void)
{
    psxRegs.cycle = psxRegs.psxNextsCounter = link_irq_cycle;
    psxRegs.subCycle = link_irq_sub;
    psxRegs.GPR.r[31] = link_irq_pc + 0x1000;
    link_irq_when = link_irq_cycle
        + ((link_irq_sub + 3 * link_irq_hops * psxRegs.subCycleStep) >> 16);
    set_event(TEST_EVENT, link_irq_when - psxRegs.cycle);
}

static void raise_link_irq(psxRegisters *regs)
{
    if ((s32)(regs->cycle - link_irq_when) >= 0)
        psxHu16ref(0x1070) = SWAP16(8);
}

static void compile_link_irq(void)
{
    compile_at(link_irq_pc);
    if (link_irq_far)
        rec.code_ptr += 3 << 19;
    compile_at(link_irq_pc + 0x1000);
    compile_at(link_irq_pc + 0x2000);
    psxRegs.next_interupt = link_irq_when;
}

/* A -> B or A -> B -> C reaches a due head, then accepts an IRQ. The
   exception must use that target PC, including after a stale-PC chain. */
static void check_link_irq(void)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};
    const int multipliers[] = {100, 133, 175};
    unsigned cases = 0;

    dma_irq_test = 1;
    initial_sr = 0x401;
    prepare = prepare_link_irq;
    branch_hook = raise_link_irq;
    for (unsigned s = 0; s < 3; s++)
    for (link_irq_far = 0; link_irq_far < 2; link_irq_far++)
    for (unsigned jr = 0; jr < 2; jr++)
    for (link_irq_hops = 1; link_irq_hops <= 2; link_irq_hops++)
    for (unsigned m = 0; m < 3; m++)
    for (unsigned wrap = 0; wrap < 2; wrap++) {
        u32 a = segments[s] + 0x10000, b = a + 0x1000, c = a + 0x2000;
        const u32 src_a[] = {0x24420001,
            jr ? 0x03e00008 : 0x08000000 | ((b >> 2) & 0x3ffffff), 0};
        const u32 src_b[] = {0x24630001, 0x08000000 | ((c >> 2) & 0x3ffffff), 0};
        const u32 src_c[] = {0x24a50001, 0x1000fffe, 0};

        cycle_mult = multipliers[m];
        link_irq_pc = a;
        link_irq_cycle = wrap ? 0xfffffff8 : 0;
        link_irq_sub = wrap ? 0xffff : 0;
        stop_cycle = link_irq_cycle + 100;
        load_words(a, src_a, 3);
        load_words(b, src_b, 3);
        load_words(c, src_c, 3);
        run_check(a, 1, compile_link_irq);
        assert(rec.stats.enters == 1 && rec.stats.reason[RV32REC_X_DUE] == 1);
        assert(psxRegs.CP0.n.EPC == (link_irq_hops == 1 ? b : c));
        assert(psxRegs.CP0.n.Cause == 0x400 && psxRegs.CP0.n.SR == 0x404);
        assert(psxRegs.pc == 0x80000080 && event_hits == 1);
        cases++;
    }
    printf("linked IRQ: %u cases\n", cases);
    prepare = NULL;
    branch_hook = NULL;
    dma_irq_test = 0;
    initial_sr = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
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
        exec_one(&psxRegs);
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

/* Shutdown() and Init() keep the code buffer and the tables; code_setup()
   clears the block records it reuses, as jit_init() calls it on RV32 hosts,
   and blocks then translate and link on the kept tables. */
static void check_reinit(void)
{
    /* addiu v0, 1; j 0x80010010; nop; nop; addiu v1, 1; b .; nop: two
       blocks and a link */
    const u32 src[] = {0x24420001, 0x08004004, 0, 0, 0x24630001, 0x1000ffff, 0};
    u32 *blocks, *code_bits;
    struct link *links;
    u8 *code;

    stop_cycle = 100;
    check_program(src, 7, 0x80010000, 0);
    assert(rec.compiles >= 2 && rec.blocks[0x10000 / 4] && rec.link_used);
    blocks = rec.blocks;
    code_bits = rec.code_bits;
    links = rec.links;
    code = rec.code;
    psxRec.Shutdown();
    assert(rec.blocks == blocks && rec.code_bits == code_bits && rec.links == links);
    assert(rec.code == code && !rec.enabled && !rec.compiles);
    assert(psxRec.Init() == 0);
    assert(rec.blocks == blocks && rec.code_bits == code_bits && rec.links == links);
    assert(rec.code == code);
    assert(code_setup(code_buf, CODE_ADDR, sizeof(code_buf)));
    assert(rec.blocks == blocks && rec.code_bits == code_bits && rec.links == links);
    for (u32 w = 0; w < RAM_WORDS; w++)
        assert(!rec.blocks[w]);
    for (u32 w = 0; w < RAM_WORDS / 32; w++)
        assert(!rec.code_bits[w]);
    psxRec.Shutdown();
    /* The same program on the kept tables matches the interpreter; old
       records are gone, so it translates and links again. Under ASan a
       freed table would come back at a new address. */
    jit_keep = 1;
    check_program(src, 7, 0x80010000, 0);
    jit_keep = 0;
    assert(rec.blocks == blocks && rec.code_bits == code_bits && rec.links == links);
    assert(rec.code == code && rec.compiles >= 2 && rec.link_used);
    assert(psxRegs.GPR.r[2] > 0 && psxRegs.GPR.r[3] > 0);
    jit_free();
}

/* The HLE exception vector and handler, as psxbios.c installs them. */
static const u32 sc_vector[4] = {0x3c1a0000, 0x275a0c80, 0x03400008, 0};
static u32 sc_handler[45];
static u32 sc_pcb, sc_tcb, sc_stat, sc_dcic, sc_bpc = 0x1000;
static int sc_isc, sc_patched;
static unsigned sc_hle, sc_log;
/* next_interupt at each HLE op; the interpreter keeps it differently */
static u32 sc_next[256];
extern void (*test_hle)(void);

/* The HLE exception op: returns after the SYSCALL, or to EPC for an IRQ
   that it acknowledges; ExitCritical (a0 = 2) enables IRQs. */
static void sc_hle_op(void)
{
    psxCP0Regs *cp0 = &psxRegs.CP0;
    u32 sr = cp0->n.SR;

    assert(psxRegs.pc == 0xd34);
    sc_hle++;
    /* Logs the state at the HLE op in RAM, which run_check compares. */
    if (sc_log < 256) {
        u32 *log = (u32 *)(ram + 0x40000) + 8 * sc_log++;
        log[0] = psxRegs.GPR.n.k0;
        log[1] = psxRegs.GPR.n.v0;
        log[2] = psxRegs.GPR.n.v1;
        log[3] = psxRegs.GPR.n.at;
        log[4] = psxRegs.cycle;
        log[5] = psxRegs.subCycle;
        sc_next[sc_log - 1] = psxRegs.next_interupt;
        log[7] = cp0->n.Cause;
    }
    sr = (sr & ~0x0f) | ((sr & 0x3c) >> 2);
    if ((cp0->n.Cause >> 2 & 31) == R3000E_Syscall) {
        psxRegs.pc = cp0->n.EPC + ((s32)cp0->n.Cause < 0 ? 8 : 4);
        if (psxRegs.GPR.n.a0 == 2)
            sr |= 0x401;
    } else {
        psxHu32ref(0x1070) = 0;
        psxRegs.pc = cp0->n.EPC;
    }
    cp0->n.SR = sr;
    psxRegs.cycle += 100;
    psxBranchTest(&psxRegs);
}

static void prepare_syscall(void)
{
    Config.HLE = 1;
    sc_log = 0;
    psxRegs.GPR.n.ra = 0x80012340;
    psxRegs.GPR.n.v1 = 0x5555;
    psxRegs.CP0.n.DCIC = sc_dcic;
    psxRegs.CP0.n.BPC = sc_bpc;
    psxRegs.CP0.n.BPCM = ~0u;
    if (sc_isc) {
        psxRegs.CP0.n.SR |= 1u << 16;
        map_test_ram(1);
    }
    psxHu32ref(0x1070) = SWAP32(sc_stat);
    psxHu32ref(0x1074) = SWAP32(sc_stat);
}

static void prepare_syscall_wrap(void)
{
    prepare_syscall();
    prepare_wrap();
}

static void load_syscall_bios(void)
{
    memset(sc_handler, 0, sizeof(sc_handler));
    sc_handler[0x10 / 4] = 0x8c1a0108;
    sc_handler[0x18 / 4] = 0x8f5a0000;
    sc_handler[0x20 / 4] = 0x275a0008;
    sc_handler[0x24 / 4] = 0xaf5f007c;
    sc_handler[0x28 / 4] = 0xaf410004;
    sc_handler[0x2c / 4] = 0xaf420008;
    sc_handler[0x30 / 4] = 0xaf43000c;
    sc_handler[0x60 / 4] = 0x40037000;
    sc_handler[0x64 / 4] = 0x40026800;
    sc_handler[0x6c / 4] = 0xaf430080;
    sc_handler[0xb0 / 4] = 0xec000000 | hleop_exception;
    load_words(0x80000080, sc_vector, 4);
    load_words(0xc80, sc_handler, 45);
    memcpy(ram + 0x108, &sc_pcb, 4);
    memcpy(ram + (sc_pcb & 0x1ffffc), &sc_tcb, 4);
}

static u32 sc_patch;	/* a handler or vector word to change, or 0 */
static void load_syscall(const u32 *prog, unsigned count);

/* Changes the handler NOP at 0xcb4 at the first SYSCALL exception. */
static void sc_patch_once(psxRegisters *regs)
{
    const u32 w = 0x254a0001;

    if (sc_log || regs->pc != 0x80000080 || (regs->CP0.n.Cause >> 2 & 31) != R3000E_Syscall)
        return;
    memcpy(ram + 0xcb4, &w, 4);
    psxCpu->Clear(0xcb4, 1);
    sc_patched = 1;
}

/* run_vector() on a prepared state after the SYSCALL exception: it runs
   the vector, and each failed condition leaves registers and RAM alone. */
static void check_vector_guards(const u32 *prog)
{
    static u8 before_ram[sizeof(ram)];
    psxRegisters before;

    for (unsigned k = 0; k < 4; k++) {
        load_syscall(prog, 9);
        program_pc = 0x80010000;
        stop_cycle = 3000;
        setup_program();
        jit_setup();
        psxRegs.pc = 0x80000080;
        psxRegs.CP0.n.Cause = R3000E_Syscall << 2;
        psxRegs.CP0.n.EPC = 0x80010014;
        psxRegs.GPR.n.a0 = 1;
        psxRegs.cycle = 1000;
        psxRegs.next_interupt = 1000000;
        if (k == 1)
            psxRegs.pc = 0x80000084;
        else if (k == 2)
            psxRegs.stop = 1;
        else if (k == 3)
            psxRegs.cpuInRecursion = 1;
        before = psxRegs;
        memcpy(before_ram, ram, sizeof(ram));
        sc_log = 0;
        if (!k) {
            assert(run_vector(&psxRegs) && sc_log == 1);
            assert(psxRegs.cycle > 1000 && psxRegs.pc == 0x80010018);
        } else {
            assert(!run_vector(&psxRegs) && sc_log == 0);
            assert(!memcmp(&before, &psxRegs, sizeof(psxRegs)));
            assert(!memcmp(before_ram, ram, sizeof(ram)));
        }
        jit_free();
        psxInt.Shutdown();
    }
}

static void load_syscall(const u32 *prog, unsigned count)
{
    memset(ram, 0, sizeof(ram));
    memset(loaded, 0, sizeof(loaded));
    load_syscall_bios();
    if (sc_patch)
        load_words(sc_patch, (const u32[]){0x254a0001}, 1);	/* addiu t2, 1 */
    load_words(0x80010000, prog, count);
    load_words(0x80000040, (const u32[]){0x1000ffff, 0}, 2);	/* b . */
}

static void syscall_exec_one(void)
{
    request_syscall = exec_one;
}

/* Runs prog in the interpreter and in translated code with and without
   the fast path, and compares; returns how many SYSCALLs took it. */
static unsigned sc_tries;	/* exec_syscall() calls in the candidate run */

static unsigned run_syscall(const u32 *prog, unsigned count)
{
    static u8 fast_ram[sizeof(ram)];
    static u32 fast_next[256];
    psxRegisters fast;
    unsigned vectors, logs;

    load_syscall(prog, count);
    rec.stats.vectors = syscall_calls = 0;
    run_check(0x80010000, ~0u, NULL);
    assert(sc_hle >= 1);
    vectors = rec.stats.vectors;
    sc_tries = syscall_calls;
    fast = psxRegs;
    memcpy(fast_ram, ram, sizeof(ram));
    memcpy(fast_next, sc_next, sizeof(sc_next));
    logs = sc_log;

    load_syscall(prog, count);
    rec.stats.vectors = 0;
    run_check(0x80010000, ~0u, syscall_exec_one);
    assert(rec.stats.vectors == 0 && sc_log == logs);
    assert(!memcmp(fast_next, sc_next, logs * 4));
    assert(!memcmp(fast_ram, ram, sizeof(ram)));
    assert(!memcmp(&fast.GPR, &psxRegs.GPR, sizeof(fast.GPR)));
    assert(!memcmp(&fast.CP0, &psxRegs.CP0, sizeof(fast.CP0)));
    assert(fast.pc == psxRegs.pc && fast.cycle == psxRegs.cycle);
    assert(fast.subCycle == psxRegs.subCycle);
    assert(fast.next_interupt == psxRegs.next_interupt);
    assert(fast.interrupt == psxRegs.interrupt);
    assert(!memcmp(fast.event_cycles, psxRegs.event_cycles, sizeof(fast.event_cycles)));
    return vectors;
}

/* SYSCALL a0 = 1 or 2 runs the vector code in C when nothing can be due
   before the HLE op; the result matches the interpreter. */
static void check_syscall_vector(void)
{
    /* t0 = IO_EVENT; sw delay; li a0, A; syscall; addiu v0, 1; b to the
       syscall; li a0, A */
    u32 prog[] = {
        0x3c081f80, 0x35081108, 0x24090000, 0xad090000,
        0x24040001, 0x0000000c, 0x24420001, 0x1000fffd, 0x24040001,
    };
    /* li a0, 1; b +1; syscall; b .; nop */
    const u32 slot_prog[] = {
        0x24040001, 0x10000001, 0x0000000c, 0x1000ffff, 0,
    };
    unsigned fast, total, slow;

    syscall_test = 1;
    test_hle = sc_hle_op;
    prepare = prepare_syscall;
    sc_pcb = 0x80000110;
    sc_tcb = 0x80007000;

    /* Events from just after the SYSCALL to after the HLE op, with
       fractional cycles, for EnterCritical and ExitCritical. */
    static const int mults[] = {CYCLE_MULT_DEFAULT, 133, 250};
    for (unsigned m = 0; m < 3; m++)
        for (u32 a0 = 1; a0 <= 2; a0++) {
            cycle_mult = mults[m];
            fast = slow = 0;
            prog[4] = prog[8] = 0x24040000 | a0;
            for (u32 d = 1; d < 400; d += d < 120 ? 1 : 7) {
                prog[2] = 0x24090000 | d;
                stop_cycle = 3000;
                sc_hle = 0;
                total = run_syscall(prog, 9);
                fast += total;
                slow += total < sc_tries;
            }
            assert(fast > 0 && slow > 0);
        }
    cycle_mult = CYCLE_MULT_DEFAULT;
    prog[2] = 0x24090000 | 2000;

    /* The frame stops at the SYSCALL exception. */
    for (u32 s = 1; s < 40; s++) {
        stop_cycle = s;
        sc_hle = 1;
        run_syscall(prog, 9);
    }
    stop_cycle = 3000;

    /* Cycle wrap */
    prepare = prepare_syscall_wrap;
    wrap_base = 0xffffff80;
    stop_cycle = wrap_base + 3000;
    sc_hle = 0;
    assert(run_syscall(prog, 9) > 0);
    prepare = prepare_syscall;
    stop_cycle = 3000;

    /* A pending IRQ taken after ExitCritical */
    sc_stat = 4;
    initial_sr = 0x400;
    prog[4] = prog[8] = 0x24040002;
    sc_hle = 0;
    assert(run_syscall(prog, 9) > 0 && exception_calls >= 2);
    /* A pending IRQ stays masked through EnterCritical; v0 gets Cause. */
    prog[4] = prog[8] = 0x24040001;
    sc_hle = 0;
    assert(run_syscall(prog, 9) > 0 && exception_calls == sc_log);
    sc_stat = 0;
    initial_sr = 0;

    /* Other a0 values, isolated cache, patched code and TCB placement
       keep the vector code in generated code. */
    prog[4] = prog[8] = 0x24040003;
    sc_hle = 0;
    assert(run_syscall(prog, 9) == 0);
    prog[4] = prog[8] = 0x24040001;
    /* NOP slots of the handler and the jr delay slot */
    static const u32 patch[] = {0xcb4, 0xd00, 0xd2c, 0xc94, 0x8000008c};
    for (unsigned k = 0; k < sizeof(patch) / sizeof(*patch); k++) {
        sc_patch = patch[k];
        sc_hle = 0;
        assert(run_syscall(prog, 9) == 0);
    }
    sc_patch = 0;
    /* One SYSCALL, then b .: the stores may break later vector runs. */
    prog[7] = 0x1000ffff;
    static const u32 tcbs[] = {
        0x80000104,	/* stores reach the PCB pointer */
        0x80000c40,	/* stores reach the handler */
        0x80000004,	/* stores reach the vector */
        0x80010200,	/* TCB in a page with translated code */
        0x80007002,	/* unaligned */
        0x801fff80,	/* wraps at the end of RAM */
        0x1f800000,	/* not RAM */
    };
    for (unsigned k = 0; k < sizeof(tcbs) / sizeof(*tcbs); k++) {
        sc_tcb = tcbs[k];
        sc_hle = 0;
        assert(run_syscall(prog, 9) == 0);
    }
    sc_tcb = 0xa0007000;
    sc_hle = 0;
    assert(run_syscall(prog, 9) > 0);
    sc_tcb = 0x80007000;
    prog[7] = 0x1000fffd;

    /* Isolated cache: the TCB stores do not reach RAM. */
    sc_isc = 1;
    sc_hle = 0;
    assert(run_syscall(prog, 9) == 0);
    sc_isc = 0;

    /* The branch test of the SYSCALL exception changes a handler NOP once;
       the checks after it see the change. */
    branch_hook = sc_patch_once;
    sc_patched = 0;
    sc_hle = 0;
    assert(run_syscall(prog, 9) == 0 && sc_patched);
    branch_hook = NULL;

    /* Enabled execution breakpoints: never hit; at the first MFC0 of the
       vector code, ignored as by intExecute() outside precise mode */
    sc_dcic = 0xc1800000;
    sc_hle = 0;
    assert(run_syscall(prog, 9) == 0);
    sc_bpc = 0xce0;
    sc_hle = 0;
    assert(run_syscall(prog, 9) == 0 && (psxRegs.CP0.n.DCIC & 3) == 0);
    sc_dcic = 0x41800000;
    sc_hle = 0;
    assert(run_syscall(prog, 9) == 0 && (psxRegs.CP0.n.DCIC & 3) == 0);
    /* Precise mode: a debug exception to 0x80000040, or only the DCIC
       flags, as intExecuteBp() */
    precise_config = 1;
    load_syscall(prog, 9);
    sc_dcic = 0xc1800000;
    sc_hle = 0;
    run_check(0x80010000, ~0u, set_precise);
    assert(sc_hle == 0 && psxRegs.pc == 0x80000040);
    assert((psxRegs.CP0.n.Cause & 0x7c) == R3000E_Bp << 2 && (psxRegs.CP0.n.DCIC & 3) == 3);
    load_syscall(prog, 9);
    sc_dcic = 0x41800000;
    sc_hle = 0;
    run_check(0x80010000, ~0u, set_precise);
    assert(sc_hle >= 2 && (psxRegs.CP0.n.DCIC & 3) == 3);
    rec.env.precise = precise_config = 0;
    sc_dcic = 0;
    sc_bpc = 0x1000;

    /* Precise mode */
    load_syscall(prog, 9);
    rec.stats.vectors = 0;
    sc_hle = 0;
    run_check(0x80010000, ~0u, set_precise);
    assert(sc_hle >= 1 && rec.stats.vectors == 0);
    rec.env.precise = 0;

    /* SYSCALL in a delay slot */
    sc_hle = 0;
    assert(run_syscall(slot_prog, 5) == 0 && !rec.env.precise && sc_tries == 0);

    check_vector_guards(prog);

    syscall_test = 0;
    test_hle = NULL;
    prepare = NULL;
}

/* HLE ops in a block body run through exec_hle() without the decode */
static unsigned hd_hook_calls;
static int hd_stop, hd_dcic, hd_hle_off, hd_irq;

/* An HLE handler that reads and writes the fixed registers, adds cycles,
   and returns to 0x80010010. */
static void hd_hle_op(void)
{
    hd_hook_calls++;
    psxRegs.GPR.n.v0 += psxRegs.GPR.n.a0;
    psxRegs.GPR.n.a0 = 0x55 + (psxRegs.code & 0xff);
    psxRegs.GPR.n.s0 = psxRegs.code & 0xff;
    psxRegs.GPR.n.ra = 0x80010010;
    psxRegs.GPR.n.at = psxRegs.cycle;
    psxRegs.GPR.n.sp += 8;
    psxRegs.cycle += 20;
    psxRegs.pc = 0x80010010;
    if (hd_stop)
        psxRegs.stop = 1;
    /* An enabled IRQ becomes pending. */
    if (hd_irq) {
        psxHu32ref(0x1070) |= SWAP32(1);
        psxHu32ref(0x1074) |= SWAP32(1);
    }
}

/* Nonzero: the word that fetches return for the HLE op instead of RAM */
static u32 hd_fetch_word;

static u32 hd_fetch(psxRegisters *regs, const uintptr_t *lut, u32 pc)
{
    return pc == 0x80010008 ? hd_fetch_word : fetch_program(regs, lut, pc);
}

static void prepare_hd(void)
{
    if (hd_fetch_word)
        psxRegs.ptrs.intFetch = hd_fetch;
    Config.HLE = !hd_hle_off;
    psxRegs.CP0.n.DCIC = hd_dcic;
    psxRegs.CP0.n.BPC = 0x80010008;
    psxRegs.CP0.n.BPCM = ~0u;
    if (hd_irq)
        psxRegs.CP0.n.SR = 0x401;
}

/* li v0, 5; li a0, 7; HLE op; nop (not reached); addu v1, v0, a0;
   addu t0, ra, s0; addu t1, at, sp; loop: addiu t3, 1; b loop; nop.
   t3 shows when an IRQ is taken. */
static u32 hd_prog[10] = {
    0x24020005, 0x24040007, 0, 0, 0x00441821, 0x03f04021, 0x003d4821,
    0x256b0001, 0x1000fffe, 0,
};

static void hd_load(u32 hle)
{
    hd_prog[2] = hle;
    load_words(0x80010000, hd_prog, 10);
    load_words(0x80000080, (const u32[]){0x1000ffff, 0}, 2);
    load_words(0x80000040, (const u32[]){0x1000ffff, 0}, 2);
}

static void hle_exec_one(psxRegisters *regs, u32 code)
{
    exec_one(regs);
}

static void hd_baseline(void)
{
    request_hle = hle_exec_one;
}

static void hd_baseline_precise(void)
{
    request_hle = hle_exec_one;
    rec.env.precise = 1;
}

/* Compiles with the HLE op, then puts back the word that both runs use. */
static u32 hd_patched;
static void hd_compile_old(void)
{
    u32 word = (program_pc & 0x1fffff) / 4, *w = (u32 *)ram + word + 2;

    *w = 0xec000001;
    assert(compile(program_pc, word));
    *w = hd_patched;
}

/* Runs the HLE op program translated, with exec_hle() or (baseline)
   exec_one(). */
static void hd_jit_run(int baseline)
{
    hd_load(0xec000001);
    program_pc = 0x80010000;
    stop_cycle = 300;
    setup_program();
    jit_setup();
    psxRegs.next_interupt = stop_cycle;
    if (baseline)
        hd_baseline();
    hle_calls = exec_calls = 0;
    rec_execute(&psxRegs);
    assert(baseline || hle_calls >= 1);
    psxInt.Shutdown();
}

/* Runs the program with exec_hle() and with exec_one(), both translated,
   and compares; for cases the interpreter reference does not cover. */
static void hd_jit_pair(void)
{
    psxRegisters a;
    static u8 ram_a[sizeof(ram)];

    for (int k = 0; k < 2; k++) {
        hd_jit_run(k);
        if (!k) {
            a = psxRegs;
            memcpy(ram_a, ram, sizeof(ram));
        }
    }
    assert(!memcmp(&a.GPR, &psxRegs.GPR, sizeof(a.GPR)));
    assert(!memcmp(&a.CP0, &psxRegs.CP0, sizeof(a.CP0)));
    assert(a.pc == psxRegs.pc && a.cycle == psxRegs.cycle && a.subCycle == psxRegs.subCycle);
    assert(a.next_interupt == psxRegs.next_interupt && a.code == psxRegs.code);
    assert(!memcmp(ram_a, ram, sizeof(ram)));
}

/* execIHle() on prepared states against execI() on the same state. */
static int hs_mode;
static u32 fetch_addiu(psxRegisters *regs, const uintptr_t *lut, u32 pc)
{
    return 0x24420001;	/* addiu v0, 1 */
}

static void hs_prepare(void)
{
    switch (hs_mode) {
    case 1:	/* both load slots pending */
        psxRegs.dloadReg[0] = 3;
        psxRegs.dloadVal[0] = 0x1111;
        psxRegs.dloadReg[1] = 8;
        psxRegs.dloadVal[1] = 0x2222;
        psxRegs.dloadSel = 1;
        break;
    case 2:	/* fractional step across the cycle wrap */
        psxRegs.subCycleStep = 0x1c000;
        psxRegs.subCycle = 0xf000;
        psxRegs.cycle = 0xfffffffe;
        break;
    case 3:	/* a fetch other than the RAM word */
        psxRegs.ptrs.intFetch = fetch_addiu;
        break;
    }
}

static void hs_case(u32 word, int mode, int dcic, int hle_off, int expect)
{
    static u8 ram0[sizeof(ram)], ram_ref[sizeof(ram)];
    psxRegisters s0, ref;
    int got;

    hd_prog[2] = word;
    load_words(0x80010000, hd_prog, 10);
    hs_mode = mode;
    hd_dcic = dcic;
    hd_hle_off = hle_off;
    program_pc = 0x80010008;
    stop_cycle = 1000;
    setup_program();
    hs_prepare();
    s0 = psxRegs;
    memcpy(ram0, ram, sizeof(ram));
    execI(&psxRegs);
    ref = psxRegs;
    memcpy(ram_ref, ram, sizeof(ram));
    psxRegs = s0;
    memcpy(ram, ram0, sizeof(ram));
    got = execIHle(&psxRegs, 0xec000001);
    assert(got == expect);
    assert(!memcmp(&psxRegs, &ref, sizeof(ref)));
    assert(!memcmp(ram, ram_ref, sizeof(ram)));
    psxInt.Shutdown();
    hs_mode = hd_dcic = hd_hle_off = 0;
}

static void check_hle_step(void)
{
    hs_case(0xec000001, 0, 0, 0, 1);	/* the HLE op runs directly */
    hs_case(0x24420001, 0, 0, 0, 0);	/* another RAM word */
    hs_case(0xec000001, 3, 0, 0, 0);	/* the fetch returns another word */
    hs_case(0xec000001, 1, 0, 0, 1);	/* pending loads and selector */
    hs_case(0xec000001, 2, 0, 0, 1);	/* fractional step, cycle wrap */
    hs_case(0xec000001, 0, 0xa1800000, 0, 0);	/* breakpoint exception */
    hs_case(0xec000001, 0, 0x21800000, 0, 1);	/* breakpoint flags only */
    hs_case(0xec000001, 0, 0, 1, 1);	/* HLE off: SWC3 */
}

static void check_hle_direct(void)
{
    static const u32 codes[] = {1, 2, 3, 6};

    test_hle = hd_hle_op;
    prepare = prepare_hd;
    any_exc_test = 1;
    check_hle_step();

    /* Direct calls; the handler's fixed register results survive the
       exit, which does not store the stale host copies. */
    for (unsigned c = 0; c < 4; c++) {
        hd_load(0xec000000 | codes[c]);
        stop_cycle = 300;
        hle_calls = exec_calls = hd_hook_calls = 0;
        run_check(0x80010000, 0, NULL);
        assert(hle_calls >= 1 && exec_calls == 0 && hd_hook_calls >= 2);
        assert(psxRegs.GPR.n.v1 == 12 + 0x55 + codes[c]);
    }
    /* The handler raises an IRQ, taken at the next event check. */
    hd_irq = 1;
    hd_load(0xec000001);
    hd_hook_calls = 0;
    run_check(0x80010000, 1, NULL);
    assert(psxRegs.pc == 0x80000080 && hd_hook_calls == 2);
    hd_jit_pair();
    hd_irq = 0;

    /* The handler stops the frame. */
    hd_stop = 1;
    hd_jit_pair();
    assert(psxRegs.stop && psxRegs.pc == 0x80010010);
    hd_stop = 0;

    /* Precise mode, a delay slot and a load drained with it use exec_one(). */
    hd_load(0xec000001);
    hle_calls = 0;
    run_check(0x80010000, 0, set_precise);
    assert(hle_calls == 0);
    rec.env.precise = 0;
    {
        /* b +2; HLE op in the slot */
        u32 slot[9] = {0x24020005, 0x24040007, 0x10000002, 0xec000001,
            0, 0x00441821, 0x1000ffff, 0, 0};
        load_words(0x80010000, slot, 9);
        hle_calls = 0;
        run_check(0x80010000, 0, NULL);
        assert(hle_calls == 0);
        /* lw v0, 0(a0) right before the HLE op: the load is pending in
           the interpreter slots at the op, whose HLE path flushes it */
        u32 drain[9] = {0x3c048002, 0x8c820000, 0xec000001, 0, 0x00441821,
            0x03f04021, 0x003d4821, 0x1000ffff, 0};
        load_words(0x80010000, drain, 9);
        hle_calls = 0;
        run_check(0x80010000, 0, NULL);
        assert(hle_calls >= 1);
    }

    /* HLE off and an op past the table run as SWC3 in both paths. */
    hd_hle_off = 1;
    hd_load(0xec000001);
    hd_hook_calls = 0;
    run_check(0x80010000, ~0u, NULL);
    assert(hd_hook_calls == 0);
    hd_hle_off = 0;
    hd_load(0xec000000 | (hleop_count_ + 3));
    hd_hook_calls = 0;
    run_check(0x80010000, ~0u, NULL);
    assert(hd_hook_calls == 0);

    /* A word replaced after translation without invalidation: the
       dispatcher runs the word in RAM. */
    hd_patched = 0x24420064;	/* addiu v0, 100 */
    hd_load(hd_patched);
    hle_calls = exec_calls = hd_hook_calls = 0;
    run_check(0x80010000, 0, hd_compile_old);
    assert(hle_calls == 0 && exec_calls >= 1 && hd_hook_calls == 0);
    /* Replaced by another HLE op: that op runs. */
    hd_patched = 0xec000002;
    hd_load(hd_patched);
    hle_calls = hd_hook_calls = 0;
    run_check(0x80010000, 0, hd_compile_old);
    assert(hle_calls >= 1 && hd_hook_calls >= 1);
    /* RAM has the HLE op, the fetch another word: the fetched word runs. */
    hd_fetch_word = 0x24420064;	/* addiu v0, 100 */
    hd_load(0xec000001);
    hle_calls = hd_hook_calls = 0;
    run_check(0x80010000, 0, NULL);
    assert(hle_calls >= 1 && hd_hook_calls == 0);
    hd_fetch_word = 0;

    /* Execution breakpoints at the HLE op. exec_hle(): an exception, or
       flags only, as execIHle(). */
    hd_dcic = 0xa1800000;	/* trap, KSEG0 addresses */
    hd_jit_run(0);
    assert(psxRegs.pc == 0x80000040 && (psxRegs.CP0.n.DCIC & 3) == 3);
    hd_dcic = 0x21800000;
    hd_jit_run(0);
    assert((psxRegs.CP0.n.DCIC & 3) == 3 && psxRegs.GPR.n.v1 == 12 + 0x56);
    /* exec_one(): ignored as by intExecute(); in precise mode, as
       intExecuteBp(). */
    for (int precise = 0; precise < 2; precise++) {
        precise_config = precise;
        hd_dcic = 0xa1800000;
        hd_load(0xec000001);
        run_check(0x80010000, ~0u, precise ? hd_baseline_precise : hd_baseline);
        assert(precise ? psxRegs.pc == 0x80000040 && (psxRegs.CP0.n.DCIC & 3) == 3
            : (psxRegs.CP0.n.DCIC & 3) == 0);
        hd_dcic = 0x21800000;
        hd_load(0xec000001);
        run_check(0x80010000, ~0u, precise ? hd_baseline_precise : hd_baseline);
        assert((psxRegs.CP0.n.DCIC & 3) == (precise ? 3 : 0));
        rec.env.precise = 0;
    }
    precise_config = 0;
    hd_dcic = 0;

    any_exc_test = 0;
    prepare = NULL;
    test_hle = NULL;
}

/* BIOS callbacks. The HLE op runs a copy of softCall() for each function
   in cb_funcs; the reference run uses the interpreter's ExecuteBlock and
   the JIT run psxCpu->ExecuteBlock. Every ExecuteBlock result is logged. */
#define JAL(a)		(0x0c000000 | ((a) >> 2 & 0x3ffffff))
#define JR(rs)		((rs) << 21 | 8)
#define BNE(rs, rt, off)	(0x14000000 | (rs) << 21 | (rt) << 16 | ((off) & 0xffff))
#define LWC2(rt, off, base)	(0xc8000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define SWC2(rt, off, base)	(0xe8000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define ADD(rd, rs, rt)	((rs) << 21 | (rt) << 16 | (rd) << 11 | 0x20)
#define LW(rt, off, base)	(0x8c000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define SWL(rt, off, base)	(0xa8000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define CB_RA		0x80001000
static u32 cb_funcs[4];
static unsigned cb_nfuncs, cb_run, cb_prepares, cb_lim_max = 64;
static struct { u32 pc, cycle, sub; } cb_log[2][1024];
static unsigned cb_n[2], cb_nested;
/* A nested HLE op unmasks a pending IRQ instead of calling a function */
static int cb_hle_irq;
/* HLE ops are off while the callback runs */
static int cb_hle_off;
/* The deadline after the load notification is the next event, as a
   branch test would set it */
static int cb_future;
/* softCallInException() instead of softCall() */
static int cb_exc;
/* Called at the end of prepare_cb() */
static void (*cb_prepare)(void);

/* psxBiosSoftcallEnded() */
static int cb_ended(void)
{
    return psxRegs.pc == CB_RA || psxRegs.pc == psxRegs.GPR.n.k0
        || psxRegs.pc == 0x80000080;
}

static void cb_soft_call(u32 pc)
{
    u32 sra = psxRegs.GPR.n.ra, ssr = psxRegs.CP0.n.SR, lim = 0;

    /* softCallInException() does not nest on its own return address. */
    if (cb_exc) {
        assert(sra != CB_RA);
        if (sra == CB_RA)
            return;
    }
    psxRegs.pc = pc;
    psxRegs.GPR.n.ra = CB_RA;
    if (cb_hle_off)
        Config.HLE = 0;
    if (!cb_exc)
        psxRegs.CP0.n.SR &= ~0x404;
    psxRegs.cpuInRecursion++;
    psxCpu->Notify(R3000ACPU_NOTIFY_AFTER_LOAD, (void *)1);
    if (cb_future)
        psxRegs.next_interupt = stop_cycle;
    while (!cb_ended() && ++lim < cb_lim_max) {
        unsigned n = cb_n[cb_run]++;

        if (cb_run)
            psxCpu->ExecuteBlock(&psxRegs, EXEC_CALLER_HLE);
        else
            psxInt.ExecuteBlock(&psxRegs, EXEC_CALLER_HLE);
        assert(n < 1024);
        cb_log[cb_run][n].pc = psxRegs.pc;
        cb_log[cb_run][n].cycle = psxRegs.cycle;
        cb_log[cb_run][n].sub = psxRegs.subCycle;
    }
    psxCpu->Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, (void *)1);
    Config.HLE = 1;
    psxRegs.cpuInRecursion--;
    if (cb_exc) {
        if (psxRegs.pc == CB_RA)
            psxRegs.GPR.n.ra = sra;
        return;
    }
    psxRegs.GPR.n.ra = sra;
    psxRegs.CP0.n.SR |= ssr & 0x404;
}

static void cb_hle_op(void)
{
    /* An HLE op inside a callback calls the function at 0x80030200 after
       a load notification that drops all code. */
    if (psxRegs.cpuInRecursion) {
        u32 pc = psxRegs.pc;

        cb_nested++;
        psxRegs.GPR.n.v1 += 1;
        if (cb_hle_irq) {
            psxRegs.CP0.n.DCIC = 0;
            psxRegs.CP0.n.SR = 0x401;
            psxHu32ref(0x1070) |= SWAP32(8);
            psxHu32ref(0x1074) |= SWAP32(8);
            return;
        }
        if (psxRegs.cpuInRecursion == 1) {
            psxCpu->Notify(R3000ACPU_NOTIFY_AFTER_LOAD, NULL);
            cb_soft_call(0x80030200);
            psxRegs.pc = pc;
        }
        return;
    }
    u32 pc = psxRegs.pc, ra = psxRegs.GPR.n.ra;

    for (unsigned f = 0; f < cb_nfuncs; f++) {
        /* A call that ends at k0 keeps ra; the caller restores it. */
        psxRegs.GPR.n.ra = ra;
        cb_soft_call(cb_funcs[f]);
    }
    /* As HLE calls, return after the op. */
    psxRegs.pc = pc;
}

static void prepare_cb(void)
{
    cb_run = cb_prepares++ & 1;
    cb_n[cb_run] = 0;
    Config.HLE = 1;
    if (cb_prepare)
        cb_prepare();
}

static void cb_vsync_check(void)
{
    psxRegs.biosBranchCheck = 0x80030040;
}

static void cb_hooked(void)
{
    psxRegs.biosFuncsHooked = 1;
}

static void cb_cu2(void)
{
    psxRegs.CP0.n.SR |= 0x40000000;
    psxInt.ApplyConfig();
}

static void cb_dcic_gate(void)
{
    psxRegs.CP0.n.DCIC = 1u << 23;
}

/* An IRQ pending and enabled in I_MASK, masked in SR */
static void cb_pending_irq(void)
{
    psxHu32ref(0x1070) |= SWAP32(8);
    psxHu32ref(0x1074) |= SWAP32(8);
}

static void cb_irq(void)
{
    psxRegs.CP0.n.SR = 0x401;
    psxHu32ref(0x1070) |= SWAP32(1);
    psxHu32ref(0x1074) |= SWAP32(1);
}

static u32 cb_dcic, cb_bpc;
static int cb_precise;

static void cb_debug(void)
{
    Config.PreciseExceptions = cb_precise;
    psxInt.ApplyConfig();
    psxRegs.CP0.n.DCIC = cb_dcic;
    psxRegs.CP0.n.BPC = cb_bpc;
    psxRegs.CP0.n.BPCM = ~0u;
}

/* An HLE op that unmasks a pending IRQ, at the top level */
static void irq_hle_op(void)
{
    psxRegs.CP0.n.SR = 0x401;
    psxHu32ref(0x1070) |= SWAP32(8);
    psxHu32ref(0x1074) |= SWAP32(8);
}

static void fail_first(void)
{
    publish_left = 1;
}

static void hle_on(void)
{
    Config.HLE = 1;
}

/* A load to t0 pending in the slot that the next instruction applies
   second; BEFORE_SAVE then runs the instruction that reads t0 and drains
   into the HLE op. The reference run notifies in setup, the JIT run after
   it; both resume at the same state. */
static unsigned ns_prepares;

static void ns_pending(void)
{
    Config.HLE = 1;
    psxRegs.dloadSel = 0;
    psxRegs.dloadReg[1] = 8;
    psxRegs.dloadVal[1] = 0x1234;
    if (!(ns_prepares++ & 1))
        psxCpu->Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
}

static void ns_notify(void)
{
    psxCpu->Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
}

/* The JIT run compiles cb_compile first and counts exits from then on. */
static u32 cb_compile;

static void cb_precompile(void)
{
    u32 word;

    assert(ram_word(cb_compile, &word) && compile(cb_compile, word));
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
}

/* The JIT run compiles 0x80030000 with an HLE op at 0x80030004, then
   puts back the RAM word that both runs use. */
static void cb_compile_hle(void)
{
    u32 word, *w, old;

    assert(ram_word(0x80030000, &word));
    w = (u32 *)ram + word + 1;
    old = *w;
    *w = 0xec000001;
    assert(compile(0x80030000, word));
    *w = old;
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
}

/* The JIT run fails its cb_publish-th publication after the setup. */
static unsigned cb_publish;
static void (*cb_before)(void);

static void cb_fail(void)
{
    publish_left = cb_publish;
}

/* Runs the main program, whose HLE op calls the functions, in both
   modes and compares the ExecuteBlock results. */
static void cb_check(const u32 *funcs, unsigned n, const u32 *code, unsigned count)
{
    /* li v0, 5; HLE op; nop; addiu v1, 1; b .; nop */
    const u32 main[] = {ADDIU(2, 0, 5), 0xec000001, 0, ADDIU(3, 3, 1),
        BEQ(0, 0, -1), 0};

    memcpy(cb_funcs, funcs, n * 4);
    cb_nfuncs = n;
    load_words(0x80010000, main, 6);
    load_words(0x80030000, code, count);
    load_words(0x80000080, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    load_words(0x80000040, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    /* Reads v0, so a pending v0 load runs it at BEFORE_SAVE. */
    load_words(CB_RA, (const u32[]){ADDU(3, 2, 0), 0, BEQ(0, 0, -1), 0}, 4);
    stop_cycle = 4000;
    cb_prepares = 0;
    rec.stats.cb_code = rec.stats.cb_int = rec.stats.cb_req = 0;
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
    memset(rec.stats.direct, 0, sizeof(rec.stats.direct));
    run_check(0x80010000, ~0u, cb_before);
    assert(cb_prepares == 2 && cb_n[0] == cb_n[1]);
    assert(!memcmp(cb_log[0], cb_log[1], cb_n[0] * sizeof(cb_log[0][0])));
}

static void check_callbacks(void)
{
    /* Loops, a load and its delay, a store, calls with JR hits, and a
       branch that reads a register before its load completes */
    static const u32 a[] = {
        ADDU(17, 31, 0),	/* s1 = ra */
        ADDIU(8, 0, 5),	/* t0 = 5 */
        LUI(10, 0x8002),
        LW(9, 0, 10),	/* t1 */
        ADDIU(8, 8, -1),	/* loop */
        ADDU(11, 11, 9),
        BNE(8, 0, -3),
        0,
        SW(11, 4, 10),
        JAL(0x80030050),
        ADDIU(12, 12, 1),
        LW(13, 0, 10),
        BEQ(13, 0, 2),	/* t5 is still 0 */
        ADDIU(14, 14, 1),
        ADDIU(14, 14, 10),
        JAL(0x80030050),
        0,
        ADDU(31, 17, 0),
        JR(31),
        ADDIU(15, 15, 1),
        ADDIU(24, 24, 3),	/* 0x80030050: sub */
        JR(31),
        ADDIU(25, 25, 1),
    };
    static u32 b[160];
    unsigned n;

    prepare = prepare_cb;
    test_hle = cb_hle_op;

    cb_check((const u32[]){0x80030000}, 1, a, 23);
    assert(rec.stats.cb_code >= 8);
    /* Called twice, so the second call finds compiled code */
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, a, 23);

    /* A straight run past the block size: the CUT is not a block end. */
    for (n = 0; n < 140; n++)
        b[n] = ADDIU(8, 8, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);

    /* An overflow exception ends the call at the vector. */
    n = 0;
    b[n++] = LUI(8, 0x7fff);
    b[n++] = ORI(8, 8, 0xffff);
    b[n++] = ADD(9, 8, 8);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);

    /* An overflow in a delay slot ends the ExecuteBlock (branchSeen); one
       outside a slot (above) continues at the vector. */
    n = 0;
    b[n++] = LUI(8, 0x7fff);
    b[n++] = ORI(8, 8, 0xffff);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = ADD(9, 8, 8);
    b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(exception_calls >= 1 && cb_n[1] == 1);

    /* A nested HLE op calls another function after dropping all code;
       the outer call then continues in rebuilt code. Ops past the HLE
       table run as SWCx. */
    memset(b, 0, sizeof(b));
    n = 0;
    b[n++] = ADDU(17, 31, 0);
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = 0xec000001;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = 0xec000020;	/* past the table, an aligned SWCx address */
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = ADDU(31, 17, 0);
    b[n++] = JR(31);
    b[n++] = 0;
    b[0x200 / 4] = ADDIU(9, 9, 2);
    b[0x200 / 4 + 1] = BNE(9, 0, 1);
    b[0x200 / 4 + 2] = ADDIU(10, 10, 1);
    b[0x200 / 4 + 3] = JR(31);
    b[0x200 / 4 + 4] = 0;
    cb_nested = 0;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, 0x200 / 4 + 5);
    assert(cb_nested == 4 && psxRegs.GPR.r[8] == 6);
    assert(rec.stats.cb_req >= 4 && rec.stats.cb_code >= 1);
    /* The same with a failed publication, before or after the drop */
    {
        unsigned failed = 0;

        for (unsigned k = 1; k <= 6; k++) {
            cb_publish = k;
            publish_failed = 0;
            cb_before = cb_fail;
            cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, 0x200 / 4 + 5);
            cb_before = NULL;
            publish_left = 0;
            failed += publish_failed;
        }
        assert(failed >= 1);
        rec.failed = 0;
    }

    /* A pending load at a request inside a callback */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = LW(8, 0, 10);
    b[n++] = 0x0000000c;	/* syscall: uses every register */
    b[n++] = JR(31);
    b[n++] = 0;
    any_exc_test = 1;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    any_exc_test = 0;
    assert(exception_calls >= 1 && rec.stats.cb_req >= 1);

    /* Requests for a branch and its slot: the interpreter runs both and
       ends the call; a slot SYSCALL ends it at the vector. */
    for (int k = 0; k < 2; k++) {
        n = 0;
        b[n++] = ADDIU(8, 8, 1);
        b[n++] = BEQ(0, 0, 1);
        b[n++] = k ? 0x0000000c : 0x40086000;	/* syscall; mfc0 t0, SR */
        b[n++] = ADDIU(9, 9, 1);
        b[n++] = JR(31);
        b[n++] = 0;
        any_exc_test = k;
        cb_check((const u32[]){0x80030000}, 1, b, n);
        any_exc_test = 0;
        assert(rec.stats.cb_req >= 1 && rec.stats.cb_int >= 1);
        assert(rec.stats.reason[RV32REC_X_SLOT] >= 1);
        assert(!k || exception_calls >= 1);
    }

    /* A delay slot load is pending at the start of the next call, whose
       first instruction is a branch: its step block ends the call. */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = LW(8, 0, 10);	/* slot load */
    b[n++] = BEQ(8, 0, 1);	/* 0x8003000c: old t0 */
    b[n++] = ADDU(9, 8, 0);	/* the slot sees the load */
    b[n++] = ADDU(11, 9, 8);
    b[n++] = JR(31);
    b[n++] = 0;
    rec.stats.steps = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(rec.stats.steps >= 1);

    /* The same with an HLE op first: the interpreter runs it, and its
       return ends the call. */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = LW(8, 0, 10);
    b[n++] = 0xec000001;	/* 0x8003000c */
    b[n++] = ADDU(9, 8, 0);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_nested = 0;
    rec.stats.step_int = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(cb_nested == 2 && rec.stats.step_int >= 1);

    /* The callback stores into its own code ahead of it. */
    n = 0;
    b[n++] = LUI(8, 0x8003);
    b[n++] = ORI(8, 8, 4 * 6);
    b[n++] = LUI(9, 0x25ce);
    b[n++] = ORI(9, 9, 0x0064);	/* addiu t6, 100 */
    b[n++] = SW(9, 0, 8);
    b[n++] = 0;
    b[n++] = ADDIU(14, 14, 1);	/* replaced */
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(psxRegs.GPR.r[14] == 100);

    /* A load in the slot of the return is pending at the end. */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = JR(31);
    b[n++] = LW(2, 0, 10);
    cb_check((const u32[]){0x80030000}, 1, b, n);

    /* softCallInException(): jr k0 ends the call through the JR lookup,
       a miss, then a hit with the target compiled first. */
    cb_exc = 1;
    memset(b, 0, sizeof(b));
    n = 0;
    b[n++] = LUI(26, 0x8003);
    b[n++] = ORI(26, 26, 0x100);
    b[n++] = JR(26);
    b[n++] = ADDIU(8, 8, 1);
    b[0x100 / 4] = BEQ(0, 0, -1);
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, 0x100 / 4 + 2);
    assert(rec.stats.reason[RV32REC_X_JUMP] >= 2);
    cb_compile = 0x80030100;
    cb_before = cb_precompile;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, 0x100 / 4 + 2);
    assert(rec.stats.reason[RV32REC_X_JUMP] == 0 && rec.stats.reason[RV32REC_X_DUE] >= 2);
    cb_before = NULL;
    n = 0;
    b[n++] = LUI(26, 0x8003);
    b[n++] = LUI(8, 0x7fff);
    b[n++] = ORI(8, 8, 0xffff);
    b[n++] = ADD(9, 8, 8);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(exception_calls >= 1);
    /* An IRQ taken at a branch test ends it at the vector too. */
    cb_prepare = cb_irq;
    n = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = BEQ(0, 0, -2);
    b[n++] = 0;
    any_exc_test = 1;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    any_exc_test = 0;
    assert(exception_calls >= 1);
    cb_prepare = NULL;
    cb_exc = 0;

    /* A pending IRQ that the callback unmasks with MTC0 SR is taken at the
       next branch test. */
    cb_prepare = cb_pending_irq;
    n = 0;
    b[n++] = LUI(8, 0);
    b[n++] = ORI(8, 8, 0x401);
    b[n++] = 0x40886000;	/* mtc0 t0, SR */
    b[n++] = ADDIU(9, 9, 1);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = 0;
    any_exc_test = 1;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(exception_calls >= 1 && rec.stats.cb_req >= 1);
    /* An HLE op that unmasks one: after the first branch has set a
       future deadline, the branch after the op takes it. */
    cb_prepare = NULL;
    cb_hle_irq = 1;
    n = 0;
    b[n++] = ADDIU(9, 9, 1);
    b[n++] = BEQ(0, 0, 0);
    b[n++] = 0;
    b[n++] = 0xec000001;
    b[n++] = BEQ(0, 0, 0);
    b[n++] = ADDIU(9, 9, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(exception_calls >= 1 && cb_n[1] == 3 && cb_log[1][2].pc == 0x80000080);
    /* The first call runs in the interpreter for DCIC; its HLE op clears
       DCIC and unmasks an IRQ, and the next call runs generated code. */
    cb_prepare = cb_dcic_gate;
    cb_future = 1;
    n = 0;
    b[n++] = 0xec000001;
    b[n++] = BEQ(0, 0, 0);
    b[n++] = ADDIU(9, 9, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(cb_n[1] == 2 && cb_log[1][1].pc == 0x80000080);
    cb_prepare = NULL;
    /* The same after a call that starts with a pending load, which the
       interpreter finishes. */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = LW(2, 0, 10);	/* pending at the end of the call */
    b[n++] = 0xec000001;
    b[n++] = BEQ(0, 0, 0);
    b[n++] = ADDIU(9, 9, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(cb_n[1] == 3 && cb_log[1][2].pc == 0x80000080);
    cb_future = 0;
    cb_hle_irq = 0;
    any_exc_test = 0;

    /* The first test: a call to the return address runs nothing. */
    cb_check((const u32[]){CB_RA}, 1, b, n);
    assert(cb_n[0] == 0);
    /* A constant branch to the new k0 ends the call. */
    n = 0;
    b[n++] = LUI(26, 0x8003);
    b[n++] = ORI(26, 26, 0x10);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = 0;
    b[n++] = ADDIU(8, 8, 1);	/* 0x80030010 */
    b[n++] = BEQ(0, 0, -1);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    /* A loop that never returns stops at the limit. */
    n = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = BEQ(0, 0, -2);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(cb_n[1] == cb_lim_max - 1);

    /* A branch to the HLE vsync check: no link, the check runs there. */
    cb_prepare = cb_vsync_check;
    n = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = BEQ(0, 0, 0x40 / 4 - 2);	/* to 0x80030040 */
    b[n++] = ADDIU(8, 8, 1);
    while (n < 0x40 / 4)
        b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(bios_hits == 1);
    cb_prepare = NULL;

    /* A slot store invalidates code of its own page; the branch ends. */
    n = 0;
    b[n++] = LUI(8, 0x8003);
    b[n++] = ORI(8, 8, 4 * 5);
    b[n++] = LUI(9, 0x25ce);
    b[n++] = BEQ(0, 0, 1);	/* to 5 */
    b[n++] = SW(9, 0, 8);	/* addiu t6, 0 over 5 */
    b[n++] = ADDIU(14, 14, 7);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(psxRegs.GPR.r[14] == 0);

    /* With BIOS calls hooked, JR to 0xa0 runs the hook, then the call. */
    cb_prepare = cb_hooked;
    load_words(0x800000a0, (const u32[]){JR(31), 0}, 2);
    n = 0;
    b[n++] = LUI(10, 0x8000);
    b[n++] = ORI(10, 10, 0xa0);
    b[n++] = JR(10);
    b[n++] = 0;
    bios_jump_calls = 0;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, n);
    assert(bios_jump_calls == 2 && psxRegs.GPR.r[6] == 0x55);
    cb_prepare = NULL;

    /* jr ra to a compiled block at the return address: the JR hit ends
       the call at its event check. */
    n = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_compile = CB_RA;
    cb_before = cb_precompile;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, n);
    assert(rec.stats.reason[RV32REC_X_JUMP] == 0);
    cb_before = NULL;

    /* With HLE off, the op in the callback runs as SWCx. */
    n = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = 0xec000004;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_hle_off = 1;
    cb_nested = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    cb_hle_off = 0;
    assert(cb_nested == 0 && psxRegs.GPR.r[8] >= 2);

    /* GTE commands in a callback, in the body and in a delay slot */
    cb_prepare = cb_cu2;
    n = 0;
    b[n++] = RTPS;
    b[n++] = NCLIP;
    b[n++] = BEQ(0, 0, 1);
    b[n++] = RTPS;
    b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = NCLIP;
    gte_calls = 0;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, n);
    cb_prepare = NULL;
    assert(gte_calls >= 6 && rec.stats.cb_req == 0 && rec.stats.cb_code >= 2);
    /* LWC2 and SWC2, in the body and in delay slots */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = LWC2(1, 0, 10);
    b[n++] = SWC2(1, 0x40, 10);
    b[n++] = BEQ(0, 0, 1);
    b[n++] = LWC2(2, 4, 10);
    b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = SWC2(15, 0x44, 10);	/* the SXY FIFO: the helper */
    cop2_mem_calls = 0;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, n);
    assert(cop2_mem_calls == 2 && rec.stats.cb_req == 0 && rec.stats.cb_code >= 2);
    /* SWL and SWR, in the body and in delay slots */
    n = 0;
    b[n++] = LUI(10, 0x8002);
    b[n++] = 0xa9490041;	/* swl t1, 0x41(t2) */
    b[n++] = 0xb9490046;	/* swr t1, 0x46(t2) */
    b[n++] = BEQ(0, 0, 1);
    b[n++] = 0xa949004a;	/* swl t1, 0x4a(t2) */
    b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = 0xb949004f;	/* swr t1, 0x4f(t2) */
    partial_calls = 0;
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, b, n);
    assert(partial_calls >= 8 && rec.stats.cb_req == 0 && rec.stats.cb_code >= 2);

    /* The callback starts with a request: the MFC0 load is pending at the
       next instruction, which a step block runs; generated code ends the
       call. */
    n = 0;
    b[n++] = 0x40086000;	/* mfc0 t0, SR */
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    rec.stats.steps = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(rec.stats.cb_req >= 1 && rec.stats.steps >= 1);
    assert(rec.stats.cb_code >= 1 && rec.stats.cb_int == 0);
    /* The callback block only makes the request: it runs directly, never
       entering the block. */
    assert(rec.stats.direct[RV32REC_X_COP0] >= 1 && rec.stats.reason[RV32REC_X_COP0] == 0);

    /* An HLE op in the code, another word in RAM: the RAM word runs. */
    n = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = ADDIU(9, 9, 100);	/* compiled as the HLE op */
    b[n++] = ADDIU(8, 8, 1);
    b[n++] = JR(31);
    b[n++] = 0;
    cb_nested = 0;
    cb_before = cb_compile_hle;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    cb_before = NULL;
    assert(rec.stats.reason[RV32REC_X_HLE] >= 1 && cb_nested == 0);
    assert(psxRegs.GPR.r[9] == 100 && rec.stats.cb_code >= 1);

    /* MTC0 DCIC enables an execution breakpoint later in the call. It is
       ignored outside precise mode, as by intExecuteBlock(); precise mode
       runs callbacks in the interpreter. */
    for (int k = 0; k < 2; k++) {
        n = 0;
        b[n++] = LUI(8, 0xa180);
        b[n++] = 0x40883800;	/* mtc0 t0, DCIC */
        b[n++] = ADDIU(9, 9, 1);
        b[n++] = ADDIU(9, 9, 1);	/* 0x8003000c: BPC */
        b[n++] = JR(31);
        b[n++] = 0;
        cb_dcic = 0;
        cb_bpc = 0x8003000c;
        cb_precise = k;
        any_exc_test = 1;
        cb_prepare = cb_debug;
        cb_before = k ? set_precise : NULL;
        cb_check((const u32[]){0x80030000}, 1, b, n);
        cb_before = NULL;
        cb_prepare = NULL;
        any_exc_test = 0;
        assert((psxRegs.CP0.n.DCIC & 3) == (k ? 3 : 0));
        assert(k || rec.stats.cb_req >= 1);
    }
    cb_precise = 0;
    rec.env.precise = 0;
    Config.PreciseExceptions = 0;

    /* Execution breakpoints: trap, flags only and a miss, with and
       without precise mode. Generated code has no breakpoint checks, so
       these calls run in the interpreter. */
    for (unsigned k = 0; k < 6; k++) {
        static const u32 dcic[] = {0xa1800000, 0x21800000, 0xa1800000};

        cb_dcic = dcic[k % 3];
        cb_bpc = k % 3 == 2 ? 0x80030100 : 0x80030000;
        cb_precise = k >= 3;
        n = 0;
        b[n++] = ADDIU(2, 0, 7);
        b[n++] = JR(31);
        b[n++] = 0;
        any_exc_test = 1;
        cb_prepare = cb_debug;
        cb_before = cb_precise ? set_precise : NULL;
        cb_check((const u32[]){0x80030000}, 1, b, n);
        cb_before = NULL;
        cb_prepare = NULL;
        any_exc_test = 0;
    }
    cb_dcic = cb_precise = 0;
    rec.env.precise = 0;
    Config.PreciseExceptions = 0;

    /* A failed publication while code is built or linked. A failed
       block falls back to the interpreter; a failed link stops all
       generated code (checked in sim_enter()). */
    {
        unsigned links = 0;

        for (unsigned k = 1; k <= 8; k++) {
            cb_publish = k;
            publish_failed = 0;
            cb_before = cb_fail;
            cb_check((const u32[]){0x80030000, 0x80030000}, 2, a, 23);
            cb_before = NULL;
            publish_left = 0;
            assert(publish_failed);
            links += rec.failed || !rec.enabled;
        }
        assert(links >= 1);
    }


    /* The first block fails to publish, so interpret_block() runs the HLE
       op that unmasks an IRQ; the next generated branch takes it. */
    {
        /* v1 counts loop iterations until the IRQ. */
        const u32 main[] = {ADDIU(2, 0, 5), 0xec000001, 0, ADDIU(3, 3, 1),
            BEQ(0, 0, -2), 0};

        prepare = hle_on;
        test_hle = irq_hle_op;
        load_words(0x80010000, main, 6);
        load_words(0x80000080, (const u32[]){BEQ(0, 0, -1), 0}, 2);
        stop_cycle = 4000;
        any_exc_test = 1;
        publish_failed = 0;
        run_check(0x80010000, ~0u, fail_first);
        publish_left = 0;
        any_exc_test = 0;
        assert(publish_failed && exception_calls >= 1 && psxRegs.GPR.r[3] < 10);
    }

    /* A save outside callbacks: BEFORE_SAVE runs an HLE op that unmasks
       an IRQ; the resumed generated code takes it at its next branch. */
    {
        const u32 main[] = {ADDU(2, 8, 0), 0xec000001, 0, ADDIU(3, 3, 1),
            BEQ(0, 0, -2), 0};

        prepare = ns_pending;
        ns_prepares = 0;
        test_hle = irq_hle_op;
        load_words(0x80010000, main, 6);
        stop_cycle = 4000;
        any_exc_test = 1;
        run_check(0x80010000, ~0u, ns_notify);
        any_exc_test = 0;
        assert(ns_prepares == 2 && exception_calls >= 1);
        assert(psxRegs.GPR.r[2] == 0 && psxRegs.GPR.r[8] == 0x1234 && psxRegs.GPR.r[3] < 10);
    }
    test_hle = NULL;
    prepare = NULL;
}

/* Direct overflow exceptions. Branch tests log pc, cycle, Target, Cause
   and branchSeen. The interpreter tests at every branch and generated
   code only when an event is due, so the runs compare the tests of the
   exception: one, and a second for a delay slot. */
static struct { u32 pc, cycle, target, cause, seen; } ov_log[2][1024];
static unsigned ov_n[2], ov_run, ov_prepares;
static u32 ov_dcic, ov_bpc;
static int ov_precise;

static void ov_hook(psxRegisters *regs)
{
    unsigned n = ov_n[ov_run]++;

    assert(n < 1024);
    ov_log[ov_run][n].pc = regs->pc;
    ov_log[ov_run][n].cycle = regs->cycle;
    ov_log[ov_run][n].target = regs->CP0.n.Target;
    ov_log[ov_run][n].cause = regs->CP0.n.Cause;
    ov_log[ov_run][n].seen = regs->branchSeen;
}

static void ov_prepare(void)
{
    ov_run = ov_prepares++ & 1;
    ov_n[ov_run] = 0;
    Config.PreciseExceptions = ov_precise;
    psxInt.ApplyConfig();
    psxRegs.CP0.n.DCIC = ov_dcic;
    psxRegs.CP0.n.BPC = ov_bpc;
    psxRegs.CP0.n.BPCM = ~0u;
}

static void ov_before(void)
{
    rec.env.precise = ov_precise;
}

static void ov_check(const u32 *src, unsigned count, unsigned tests)
{
    exec_calls = 0;
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
    load_words(0x80010000, src, count);
    load_words(0x80000080, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    load_words(0x80000040, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    stop_cycle = 300;
    ov_prepares = 0;
    any_exc_test = 1;
    run_check(0x80010000, ~0u, ov_before);
    any_exc_test = 0;
    assert(ov_prepares == 2 && ov_n[0] >= tests && ov_n[1] >= tests);
    assert(!memcmp(ov_log[0], ov_log[1], tests * sizeof(ov_log[0][0])));
}

/* As ov_check() with the vector at 0x80000040 already loaded */
static void ov_check_vec(const u32 *src, unsigned count)
{
    load_words(0x80010000, src, count);
    stop_cycle = 300;
    ov_prepares = 0;
    any_exc_test = 1;
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
    run_check(0x80010000, ~0u, ov_before);
    any_exc_test = 0;
}

static void check_ov_direct(void)
{
    /* t0 = 0x7fffffff; then the branch at 0x80010008 */
    static const u32 slots[][2] = {
        {BEQ(0, 0, 3), 0},	/* taken */
        {BNE(0, 0, 3), 0},	/* not taken */
        {0x08004008, 0},	/* j 0x80010020 */
        {0x0c004008, 0},	/* jal 0x80010020 */
        {0x07f10003, 0},	/* bgezal ra (ra = 0) */
        {0x07f00003, 0},	/* bltzal ra */
        {JR(10), 0},	/* t2 = 0x80010020 */
        {0x01405009, 0},	/* jalr t2, t2 */
    };
    static const u32 dcic[] = {0xa1800000, 0x21800000, 0xa1800000};
    u32 src[16];

    prepare = ov_prepare;
    branch_hook = ov_hook;
    for (unsigned precise = 0; precise < 2; precise++)
    for (unsigned d = 0; d < 4; d++) {
        /* d 3: no breakpoints; 0-2: trap, flags only, miss (precise only) */
        if (d < 3 && !precise)
            continue;
        ov_precise = precise;
        ov_dcic = d < 3 ? dcic[d] : 0;
        for (unsigned s = 0; s < 16; s++) {
            unsigned n = 0;

            /* s >= 8: the breakpoint is at the slot, which the
               interpreter does not check */
            ov_bpc = d == 2 ? 0x80010100 : s >= 8 ? 0x8001000c : 0x80010008;
            src[n++] = LUI(8, 0x7fff);
            src[n++] = ORI(8, 8, 0xffff);
            src[n++] = slots[s % 8][0];
            src[n++] = ADD(9, 8, 8);	/* overflows in the slot */
            src[n++] = LUI(10, 0x8001);
            src[n++] = ORI(10, 10, 0x20);
            src[n++] = 0;
            src[n++] = 0;
            src[n++] = BEQ(0, 0, -1);	/* 0x80010020 */
            src[n++] = 0;
            /* JR and JALR need t2 before the branch. */
            if (s % 8 >= 6) {
                src[2] = LUI(10, 0x8001);
                src[3] = ORI(10, 10, 0x20);
                src[4] = slots[s % 8][0];
                src[5] = ADD(9, 8, 8);
                ov_bpc = d == 2 ? 0x80010100 : s >= 8 ? 0x80010014 : 0x80010010;
            }
            /* A trap breakpoint at the branch raises before it, without a
               branch test. */
            ov_check(src, n, d == 0 && s < 8 ? 0 : 2);
            /* No interpreter replay outside precise mode */
            if (!precise)
                assert(exec_calls == 0 && rec.stats.reason[RV32REC_X_OVBD] == 1);
        }
        /* Outside a slot: ADD, ADDI, SUB with fixed, pool and zero rd */
        for (unsigned a = 0; a < 3; a++)
            for (unsigned rd = 0; rd < 3; rd++) {
                static const u8 rds[] = {2, 9, 0};
                unsigned n = 0;
                u32 w = a == 0 ? ADD(rds[rd], 8, 8)
                    : a == 1 ? (0x20000000 | 8 << 21 | rds[rd] << 16 | 1)
                    : (8 << 21 | 11 << 16 | rds[rd] << 11 | 0x22);

                /* The breakpoint is at the faulting instruction. */
                ov_bpc = d == 2 ? 0x80010100 : 0x80010010;
                src[n++] = LUI(8, 0x7fff);
                src[n++] = ORI(8, 8, 0xffff);
                src[n++] = LUI(11, 0x8000);	/* t3 = INT_MIN for SUB */
                src[n++] = a == 2 ? ORI(8, 0, 1) : 0;	/* t0 = 1: 1 - INT_MIN */
                src[n++] = w;	/* 0x80010010 */
                src[n++] = BEQ(0, 0, -1);
                src[n++] = 0;
                ov_check(src, n, d == 0 ? 0 : 1);
                if (!precise)
                    assert(exec_calls == 0 && rec.stats.reason[RV32REC_X_OV] == 1);
            }
    }

    /* Loads before the fault: lw t0; b; add t0 overflow in the slot (the
       load is written at once), and lw t0; add t0 overflow (a request,
       the interpreter drains the load). t1 = 0x7fffffff. */
    ov_precise = 0;
    ov_dcic = 0;
    {
        const u32 slot_load[] = {LUI(9, 0x7fff), ORI(9, 9, 0xffff), LW(8, 0, 4),
            BEQ(0, 0, 2), ADD(8, 9, 9), 0, BEQ(0, 0, -1), 0};
        const u32 body_load[] = {LUI(9, 0x7fff), ORI(9, 9, 0xffff), LW(8, 0, 4),
            ADD(8, 9, 9), BEQ(0, 0, -1), 0};

        ov_check(slot_load, 8, 2);
        assert(psxRegs.GPR.r[8] == 0x1234);
        ov_check(body_load, 6, 1);
        assert(psxRegs.GPR.r[8] == 0x1234);
    }

    /* A breakpoint at an instruction that does not overflow, and MTC0
       DCIC turning breakpoints on and off: generated code runs again
       after they are off. */
    for (unsigned d = 0; d < 3; d++) {
        unsigned n = 0;

        ov_precise = 1;
        ov_dcic = dcic[d];
        ov_bpc = d == 2 ? 0x80010100 : 0x80010004;
        src[n++] = ADDIU(2, 2, 1);
        src[n++] = ADDIU(2, 2, 1);	/* breakpoint */
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        ov_check(src, n, 0);
    }
    {
        unsigned n = 0;

        ov_precise = 1;
        ov_dcic = 0;
        ov_bpc = 0x80010010;
        src[n++] = LUI(8, 0xa180);	/* t0 = DCIC with trap */
        src[n++] = 0x40883800;	/* mtc0 t0, DCIC */
        src[n++] = 0;
        src[n++] = 0;
        src[n++] = ADDIU(2, 2, 1);	/* 0x80010010: breakpoint */
        src[n++] = 0x40803800;	/* mtc0 zero, DCIC */
        src[n++] = ADDIU(3, 3, 1);	/* loop */
        src[n++] = BEQ(0, 0, -2);
        src[n++] = 0;
        /* The trap vector turns breakpoints off and continues. */
        load_words(0x80000040, (const u32[]){0x40803800, 0x08004005, 0}, 3);
        ov_check_vec(src, n);
        assert(psxRegs.CP0.n.DCIC == 0 && rec.stats.reason[RV32REC_X_DUE] >= 1);
    }
    ov_precise = 0;
    ov_dcic = 0;
    rec.env.precise = 0;
    Config.PreciseExceptions = 0;
    branch_hook = NULL;
    prepare = NULL;
}

/* Loads pending in generated code (stage 3b). a0 = 0x80020000 holds
   0x1234 and 0x80ff7f80. Each program ends in b . and matches the
   interpreter. */
static void dl_check(const u32 *src, unsigned count, int requests)
{
    exec_calls = 0;
    load_words(0x80010000, src, count);
    load_words(0x80000080, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    stop_cycle = 300;
    any_exc_test = 1;
    run_check(0x80010000, ~0u, NULL);
    any_exc_test = 0;
    if (!requests)
        assert(exec_calls == 0);
}

static void check_dload(void)
{
    /* Reads the old value, then the new one */
    dl_check((const u32[]){LW(8, 0, 4), ADDU(9, 8, 0), ADDU(10, 8, 0),
        BEQ(0, 0, -1), 0}, 5, 0);
    assert(psxRegs.GPR.r[10] == 0x1234 && psxRegs.GPR.r[9] != 0x1234);
    /* A write cancels it; a load to the same register replaces it */
    dl_check((const u32[]){LW(8, 0, 4), ADDIU(8, 8, 1), ADDU(10, 8, 0),
        BEQ(0, 0, -1), 0}, 5, 0);
    dl_check((const u32[]){LW(8, 0, 4), LW(8, 4, 4), ADDU(10, 8, 0),
        ADDU(11, 8, 0), BEQ(0, 0, -1), 0}, 6, 0);
    assert(psxRegs.GPR.r[11] == 0x80ff7f80);
    /* Two pending loads; the second uses the old value as its base */
    dl_check((const u32[]){ADDU(8, 4, 0), LW(8, 0, 8), LW(9, 4, 8),
        ADDU(10, 9, 8), ADDU(11, 9, 0), BEQ(0, 0, -1), 0}, 7, 0);
    assert(psxRegs.GPR.r[11] == 0x80ff7f80 && psxRegs.GPR.r[8] == 0x1234);
    /* A fixed register; a store of the old value */
    dl_check((const u32[]){LW(2, 0, 4), ADDU(9, 2, 0), ADDU(10, 2, 0),
        BEQ(0, 0, -1), 0}, 5, 0);
    dl_check((const u32[]){LW(8, 0, 4), SW(8, 8, 4), LW(10, 8, 4),
        ADDU(11, 8, 0), BEQ(0, 0, -1), 0}, 6, 0);
    /* A branch reads the old value; its slot sees the new one */
    dl_check((const u32[]){ADDIU(8, 0, 0), LW(8, 0, 4), BEQ(8, 0, 2),
        ADDU(9, 8, 0), ADDIU(10, 0, 1), BEQ(0, 0, -1), 0}, 7, 0);
    assert(psxRegs.GPR.r[9] == 0x1234 && psxRegs.GPR.r[10] == 0);
    /* JAL flushes the load to ra, then links */
    dl_check((const u32[]){LW(31, 0, 4), JAL(0x80010010), 0, 0,
        ADDU(10, 31, 0), BEQ(0, 0, -1), 0}, 7, 0);
    assert(psxRegs.GPR.r[10] == 0x8001000c);
    /* JALR reads its old base before the flush; rd is the loaded one */
    dl_check((const u32[]){LUI(10, 0x8001), ORI(10, 10, 0x18), LW(9, 0, 4),
        0x01404809 | 0, 0, 0, ADDU(11, 9, 0), BEQ(0, 0, -1), 0}, 9, 0);
    /* JALR rd == rs == the loaded register: old target, then the link */
    dl_check((const u32[]){LUI(9, 0x8001), ORI(9, 9, 0x14), LW(9, 0, 4),
        0x01204809, 0, ADDU(11, 9, 0), BEQ(0, 0, -1), 0}, 8, 0);
    assert(psxRegs.GPR.r[11] == 0x80010014);
    /* LWR then LWL to the same register takes the pending value */
    dl_check((const u32[]){LWR(8, 0, 4), LWL(8, 3, 4), ADDU(10, 8, 0), 0,
        BEQ(0, 0, -1), 0}, 6, 0);
    dl_check((const u32[]){LW(8, 4, 4), LWL(8, 1, 4), LWR(8, 2, 4),
        ADDU(10, 8, 0), 0, BEQ(0, 0, -1), 0}, 7, 0);
    /* A load two instructions before a branch target is a request. */
    dl_check((const u32[]){LW(8, 0, 4), ADDU(10, 8, 0), BEQ(0, 0, -1), 0},
        4, 1);
    assert(exec_calls >= 1);
    /* An overflow while the load is pending: the flush commits it */
    dl_check((const u32[]){LUI(11, 0x7fff), ORI(11, 11, 0xffff), LW(8, 0, 4),
        ADD(8, 11, 11), ADDU(10, 8, 0), BEQ(0, 0, -1), 0}, 7, 0);
    assert(psxRegs.GPR.r[8] == 0x1234 && psxRegs.pc == 0x80000080);
    /* Three in a row, each with the old base of the one before */
    dl_check((const u32[]){ADDU(8, 4, 0), LW(8, 0, 8), LW(9, 4, 8),
        LW(10, 0, 9), ADDU(11, 10, 9), ADDU(12, 10, 8), 0,
        BEQ(0, 0, -1), 0}, 9, 0);
    /* lw r, 0(r); a load to r0 */
    dl_check((const u32[]){ADDU(8, 4, 0), LW(8, 0, 8), ADDU(9, 8, 0),
        ADDU(10, 8, 0), 0, BEQ(0, 0, -1), 0}, 7, 0);
    dl_check((const u32[]){LW(0, 0, 4), ADDU(9, 0, 0), ADDU(10, 0, 0),
        BEQ(0, 0, -1), 0}, 5, 0);
    /* The next load to another register is pending too when the one
       after writes it: that write cancels it. */
    dl_check((const u32[]){LW(8, 0, 4), LW(9, 0, 8), ADDIU(9, 0, 5),
        ADDU(10, 9, 8), 0, BEQ(0, 0, -1), 0}, 7, 0);
    assert(psxRegs.GPR.r[9] == 5 && psxRegs.GPR.r[10] == 0x1239);
    /* MFC2 to the pending register cancels it; to another register both
       are pending (SR.CU2 set) */
    initial_sr = 0x40000000;
    prepare = prepare_cop2;
    dl_check((const u32[]){LW(8, 0, 4), MFC2(8, 7), ADDU(10, 8, 0),
        ADDU(11, 8, 0), 0, BEQ(0, 0, -1), 0}, 7, 0);
    dl_check((const u32[]){LW(8, 0, 4), MFC2(9, 7), ADDU(10, 8, 9),
        ADDU(11, 9, 0), 0, BEQ(0, 0, -1), 0}, 7, 0);
    prepare = NULL;
    initial_sr = 0;
    /* Ready and delayed loads at a request: lw t0; lw t1, 0(t0); syscall */
    dl_check((const u32[]){ADDU(8, 4, 0), LW(8, 0, 8), LW(9, 4, 8),
        0x0000000c, 0, BEQ(0, 0, -1), 0}, 7, 1);
    /* BGEZAL compares the old value, then links */
    dl_check((const u32[]){ADDIU(8, 0, -1), LW(8, 0, 4), 0x05110002, 0,
        ADDIU(10, 0, 1), ADDU(11, 31, 8), 0, BEQ(0, 0, -1), 0}, 9, 0);
    assert(psxRegs.GPR.r[10] == 1 && psxRegs.GPR.r[8] == 0x1234);
    /* A branch reading the pending load, with a load in its slot */
    dl_check((const u32[]){LW(8, 0, 4), BEQ(8, 0, 2), LW(9, 4, 4),
        ADDU(10, 9, 8), ADDU(11, 9, 8), 0, BEQ(0, 0, -1), 0}, 8, 0);
    /* A store that invalidates code ahead while a load is pending: the
       exit leaves it in the slot the next step applies. */
    dl_check((const u32[]){LUI(8, 0x8001), ORI(8, 8, 0x18), LUI(10, 0x2463),
        ORI(10, 10, 1), LW(8, 0, 4), SW(10, 0, 8), ADDU(11, 8, 0),
        ADDU(12, 8, 0), 0, BEQ(0, 0, -1), 0}, 11, 1);
    assert(psxRegs.GPR.r[3] == 1 && psxRegs.GPR.r[12] == 0x1234);
    /* A request with a pending load: SYSCALL uses every register */
    dl_check((const u32[]){LW(8, 0, 4), 0x0000000c, ADDU(10, 8, 0),
        BEQ(0, 0, -1), 0}, 5, 1);
    /* The block size cut after the next instruction */
    {
        static u32 src[136];
        unsigned n = 0;

        while (n < 126)
            src[n++] = ADDIU(12, 12, 1);
        src[n++] = LW(8, 0, 4);
        src[n++] = ADDU(9, 8, 0);	/* 127: last of the block */
        src[n++] = ADDU(10, 8, 0);
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        dl_check(src, n, 1);
        assert(psxRegs.GPR.r[10] == 0x1234);
    }

    /* A store that stops the frame while the load is pending: both
       leave old t0 and the load in the slot the next step applies, store
       the old value, and BEFORE_SAVE runs the next instruction, which
       reads t0, then flushes. */
    {
        const u32 src[] = {LUI(9, 0x8002), LW(8, 0, 9), SW(8, 0, 4),
            ADDU(10, 8, 0), BEQ(0, 0, -1), 0};
        psxRegisters ref, ref_saved;
        u32 icr;

        load_words(0x80010000, src, 6);
        program_pc = 0x80010000;
        stop_cycle = 100;
        dma_irq_test = 1;
        stop_after_dma_write = 1;
        setup_program();
        psxRegs.GPR.r[8] = 0x11;
        psxInt.Execute(&psxRegs);
        ref = psxRegs;
        icr = psxHu32(0x10f4);
        psxInt.Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
        ref_saved = psxRegs;
        psxInt.Shutdown();
        setup_program();
        psxRegs.GPR.r[8] = 0x11;
        jit_setup();
        psxRegs.next_interupt = stop_cycle;
        exec_calls = 0;
        psxRec.Execute(&psxRegs);
        dma_irq_test = 0;
        stop_after_dma_write = 0;
        assert(exec_calls == 0 && psxHu32(0x10f4) == icr);
        assert(psxRegs.stop && psxRegs.pc == ref.pc && ref.pc == 0x8001000c);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(psxRegs.cycle == ref.cycle && psxRegs.subCycle == ref.subCycle);
        assert(ref.dloadReg[ref.dloadSel] == 8 && !ref.dloadReg[ref.dloadSel ^ 1]);
        assert(psxRegs.dloadReg[psxRegs.dloadSel] == 8
            && psxRegs.dloadVal[psxRegs.dloadSel] == ref.dloadVal[ref.dloadSel]
            && !psxRegs.dloadReg[psxRegs.dloadSel ^ 1]);
        assert(psxRegs.GPR.r[8] == 0x11);
        psxRec.Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
        assert(!memcmp(&psxRegs.GPR, &ref_saved.GPR, sizeof(ref_saved.GPR)));
        assert(psxRegs.pc == ref_saved.pc && psxRegs.cycle == ref_saved.cycle);
        assert(psxRegs.GPR.r[10] == 0x1234 && psxRegs.GPR.r[8] == 0x1234);
        assert(!psxRegs.dloadReg[0] && !psxRegs.dloadReg[1]);
        jit_free();
        psxInt.Shutdown();
    }

    /* An SWL that stops the frame: the pending load stays, as in the
       interpreter. Starts: the LW with no load pending, the SWL and the
       LW with both slots pending. */
    for (unsigned start = 0; start < 3; start++) {
        const u32 src[] = {LW(8, 0, 9), SWL(8, 3, 4), ADDU(10, 8, 0),
            BEQ(0, 0, -1), 0};
        psxRegisters ref;

        load_words(0x80010000, src, 5);
        ((u32 *)ram)[0x20000 / 4] = 0x1234;
        program_pc = 0x80010000 + (start == 1 ? 4 : 0);
        stop_cycle = 100;
        dma_irq_test = 1;
        stop_after_dma_write = 1;
        for (int k = 0; k < 2; k++) {
            setup_program();
            psxRegs.GPR.r[8] = 0x11;
            psxRegs.GPR.r[9] = 0x80020000;
            if (start) {
                psxRegs.dloadSel = 1;
                psxRegs.dloadReg[1] = 3;
                psxRegs.dloadVal[1] = 0x3333;
                psxRegs.dloadReg[0] = 8;
                psxRegs.dloadVal[0] = 0x5678;
            }
            if (!k) {
                psxInt.Execute(&psxRegs);
                ref = psxRegs;
                psxInt.Shutdown();
                continue;
            }
            jit_setup();
            psxRegs.next_interupt = stop_cycle;
            exec_calls = partial_calls = 0;
            psxRec.Execute(&psxRegs);
        }
        dma_irq_test = 0;
        stop_after_dma_write = 0;
        assert(exec_calls == 0 && partial_calls == 1);
        assert(ref.stop && ref.pc == 0x80010008 && !ref.GPR.r[10]);
        assert(start || ref.cycle == 3);
        assert(psxRegs.stop && psxRegs.pc == ref.pc);
        assert(psxRegs.cycle == ref.cycle && psxRegs.subCycle == ref.subCycle);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(psxHu32(0x10f4) == (ref.GPR.r[8] & 0x00ff803f));
        /* Slots by age: the next step applies slot[sel]. */
        for (unsigned a = 0; a < 2; a++) {
            unsigned r = ref.dloadSel ^ a, j = psxRegs.dloadSel ^ a;

            assert(psxRegs.dloadReg[j] == ref.dloadReg[r]);
            assert(!ref.dloadReg[r] || psxRegs.dloadVal[j] == ref.dloadVal[r]);
        }
        assert(ref.dloadReg[ref.dloadSel] == 8 && !ref.dloadReg[ref.dloadSel ^ 1]);
        jit_free();
        psxInt.Shutdown();
    }
}

/* Entry with loads pending in the interpreter slots (stage 3b-2): the
   step block or one interpreter instruction runs the first instruction.
   Layouts: 0 ready in slot[sel], 1 delayed in slot[sel ^ 1], 2 both. */
static unsigned en_layout, en_sel, en_reg[2];

static void en_prepare(void)
{
    unsigned s = en_sel;

    psxRegs.GPR.r[8] = 0x80020000;	/* t0: a base */
    psxRegs.GPR.r[2] = 0x22;	/* v0 */
    psxRegs.GPR.r[11] = 0x7fffffff;
    psxRegs.GPR.r[10] = 0x80010010;	/* t2: a JR target */
    psxRegs.GPR.n.lo = 0x55;
    psxRegs.dloadSel = s;
    if (en_layout != 1) {
        psxRegs.dloadReg[s] = en_reg[0];
        psxRegs.dloadVal[s] = 0x1111;
    }
    if (en_layout != 0) {
        psxRegs.dloadReg[s ^ 1] = en_reg[1];
        psxRegs.dloadVal[s ^ 1] = 0x2222;
    }
}

/* Enters pc with a pending load, as run_step() is entered. */
static void step_at(u32 pc)
{
    psxRegs.pc = pc;
    psxRegs.dloadSel = 0;
    psxRegs.dloadReg[1] = 9;
    psxRegs.dloadVal[1] = 0x99;
    run_exit(&psxRegs, run_step(&psxRegs));
    psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
}

static void check_entry(void)
{
    static const u32 firsts[][2] = {
        {ADDU(9, 8, 2), 0},	/* reads both */
        {ADDIU(8, 0, 7), 0},	/* writes t0 */
        {ADDIU(2, 0, 7), 0},	/* writes v0 (fixed) */
        {LW(8, 0, 4), 0},	/* load to t0 */
        {LW(9, 0, 4), 0},	/* load to another register */
        {LWL(8, 1, 4), 0},	/* forward to t0 */
        {LW(8, 0, 8), 0},	/* old t0 as the base */
        {SW(8, 8, 4), 0},	/* stores the old t0 */
        {BEQ(8, 0, 2), ADDU(12, 8, 2)},	/* old compare, slot new */
        {JR(10), ADDU(12, 8, 2)},
        {0x0c004004, ADDU(12, 8, 31)},	/* jal 0x80010010 */
        {ADD(12, 11, 11), 0},	/* overflow: flush */
        {0x00004012, 0},	/* mflo t0 */
        {0x40096000, 0},	/* mfc0 t1, SR: the interpreter */
        /* Branches whose slot reads the pending register through the
           register cache: the condition is old, the slot new. */
        {BEQ(8, 9, 2), SW(8, 0x10, 4)},
        {BEQ(2, 9, 2), 0x00480018},	/* mult v0, t0 */
        {BNE(8, 0, 2), LW(9, 0, 8)},
    };
    static const unsigned regs[][2] = {{8, 2}, {2, 8}, {31, 8}, {8, 31}};

    /* One step block against one interpreter instruction: the slots,
       their selector, GPRs, pc and cycle match exactly. */
    {
        static const u32 ones[][2] = {
            {ADDU(9, 8, 2), 0}, {LW(9, 0, 4), 0}, {LW(8, 0, 4), 0},
            {BEQ(8, 9, 2), SW(8, 0x10, 4)}, {BNE(0, 8, 2), LW(9, 0, 4)},
            {0x0c004004, 0}, {JR(10), ADDU(12, 8, 2)},
        };

        for (unsigned o = 0; o < sizeof(ones) / sizeof(*ones); o++)
        for (en_layout = 0; en_layout < 3; en_layout++)
        for (en_sel = 0; en_sel < 2; en_sel++) {
            psxRegisters ref;
            static u8 ram_ref[sizeof(ram)];

            en_reg[0] = 2;
            en_reg[1] = 8;
            load_words(0x80010000, (const u32[]){ones[o][0], ones[o][1], 0, 0}, 4);
            program_pc = 0x80010000;
            setup_program();
            en_prepare();
            execIOne(&psxRegs);
            ref = psxRegs;
            memcpy(ram_ref, ram, sizeof(ram));
            psxInt.Shutdown();
            load_words(0x80010000, (const u32[]){ones[o][0], ones[o][1], 0, 0}, 4);
            setup_program();
            en_prepare();
            jit_setup();
            psxRegs.next_interupt = 0x40000000;
            rec.stats.steps = 0;
            run_exit(&psxRegs, run_step(&psxRegs));
            assert(rec.stats.steps == 1);
            assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
            assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
            assert(psxRegs.dloadSel == ref.dloadSel);
            assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
            assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
            assert(!memcmp(ram, ram_ref, sizeof(ram)));
            jit_free();
            psxInt.Shutdown();
        }
    }

    /* An instruction that needs the interpreter is cached as such until
       its word changes. */
    {
        u32 word;

        load_words(0x80010000, (const u32[]){0x40096000, BEQ(0, 0, -1), 0}, 3);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        for (int k = 0; k < 2; k++) {
            psxRegs.pc = 0x80010000;
            psxRegs.dloadSel = 0;
            psxRegs.dloadReg[1] = 9;
            psxRegs.dloadVal[1] = 0x99;
            rec.stats.steps = rec.stats.step_int = 0;
            run_exit(&psxRegs, run_step(&psxRegs));
            assert(k ? rec.stats.steps == 1 : rec.stats.step_int == 1);
            psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
            assert(ram_word(0x80010000, &word));
            ((u32 *)ram)[word] = ADDIU(3, 3, 1);
            rec_clear(0x80010000, 1);
        }
        jit_free();
        psxInt.Shutdown();
    }

    /* A failed publication is tried again; an unsupported slot that
       changes makes a step block; another pc and a mirror get their own
       entries. */
    {
        u32 word;

        load_words(0x80010000, (const u32[]){ADDIU(3, 3, 1), BEQ(0, 0, -1), 0}, 3);
        load_words(0x80010400, (const u32[]){BEQ(0, 0, 1), 0x40096000,
            0, BEQ(0, 0, -1), 0}, 5);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        for (int k = 0; k < 7; k++) {
            static const u32 pcs[] = {0x80010000, 0x80010000, 0x80010400,
                0x80010400, 0x80010000, 0xa0010000, 0x80010400};

            psxRegs.pc = pcs[k];
            psxRegs.dloadSel = 0;
            psxRegs.dloadReg[1] = 9;
            psxRegs.dloadVal[1] = 0x99;
            rec.stats.steps = rec.stats.step_int = 0;
            publish_left = k == 0;
            run_exit(&psxRegs, run_step(&psxRegs));
            publish_left = 0;
            psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
            /* 0: publication fails; 2: MFC0 in the slot, the interpreter;
               3: the slot is now ADDU */
            assert(k == 0 || k == 2 ? rec.stats.step_int == 1 : rec.stats.steps == 1);
            if (k == 2) {
                assert(ram_word(0x80010404, &word));
                ((u32 *)ram)[word] = ADDU(12, 9, 0);
                rec_clear(0x80010404, 1);
            }
        }
        assert(psxRegs.GPR.r[3] == 4 && step_find(0x80010000) && step_find(0x80010400)
            && step_find(0xa0010000));
        jit_free();
        psxInt.Shutdown();
    }

    /* Step blocks at the last word of three pages, entered in turn, are
       each translated once. */
    {
        static const u32 pcs[] = {0x80010ffc, 0x80011ffc, 0x80012ffc};
        u32 compiles;

        for (int k = 0; k < 3; k++)
            load_words(pcs[k], (const u32[]){ADDIU(3, 3, 1)}, 1);
        program_pc = pcs[0];
        setup_program();
        jit_setup();
        psxRegs.GPR.r[3] = 0;
        compiles = rec.compiles;
        rec.stats.steps = 0;
        for (int k = 0; k < 9; k++) {
            psxRegs.pc = pcs[k % 3];
            psxRegs.dloadSel = 0;
            psxRegs.dloadReg[1] = 9;
            psxRegs.dloadVal[1] = 0x99;
            run_exit(&psxRegs, run_step(&psxRegs));
            psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
        }
        assert(rec.stats.steps == 9 && rec.compiles - compiles == 3 && psxRegs.GPR.r[3] == 9);
        jit_free();
        psxInt.Shutdown();
    }

    /* Three pcs of one set: the entry used least recently is replaced, a
       hit counts as use, an entry dropped by a store is used first, and a
       miss that flushes the code cache leaves only the new entry. */
    {
        static const u32 pcs[] = {0x80010ffc, 0x80030ffc, 0x80050ffc};
        static const int order[] = {0, 1, 0, 2};
        u32 compiles, word, flushes;

        for (int k = 0; k < 3; k++)
            load_words(pcs[k], (const u32[]){ADDIU(3, 3, 1)}, 1);
        program_pc = pcs[0];
        setup_program();
        jit_setup();
        assert(step_set(pcs[0]) == step_set(pcs[1]) && step_set(pcs[0]) == step_set(pcs[2]));
        compiles = rec.compiles;
        for (int k = 0; k < 4; k++)
            step_at(pcs[order[k]]);
        assert(rec.compiles - compiles == 3);
        assert(step_find(pcs[0]) && !step_find(pcs[1]) && step_find(pcs[2]));
        step_at(pcs[0]);
        step_at(pcs[1]);
        assert(rec.compiles - compiles == 4);
        assert(step_find(pcs[0]) && step_find(pcs[1]) && !step_find(pcs[2]));
        assert(ram_word(pcs[0], &word));
        ((u32 *)ram)[word] = ADDIU(3, 3, 7);
        rec_clear(pcs[0] & 0x1fffffff, 1);
        assert(!step_find(pcs[0]) && step_find(pcs[1]));
        step_at(pcs[2]);
        assert(step_find(pcs[1]) && step_find(pcs[2]));
        rec.code_ptr = rec.code_end - 1;
        flushes = rec.full_flushes;
        step_at(pcs[0]);
        assert(rec.full_flushes == flushes + 1);
        assert(step_find(pcs[0]) && !step_find(pcs[1]) && !step_find(pcs[2]));
        jit_free();
        psxInt.Shutdown();
    }

    /* Precise mode: a native first instruction gets a step block, a load
       the interpreter; a pc outside RAM the interpreter. A mirror pc
       gets its own entry; a store to the page drops both. */
    {
        u32 word;

        load_words(0x80010000, (const u32[]){ADDIU(3, 3, 1), LW(9, 0, 4),
            BEQ(0, 0, -1), 0}, 4);
        program_pc = 0x80010000;
        setup_program();
        Config.PreciseExceptions = 1;
        psxInt.ApplyConfig();
        jit_setup();
        rec.env.precise = 1;
        for (int k = 0; k < 2; k++) {
            psxRegs.pc = 0x80010000 + 4 * k;
            psxRegs.dloadSel = 0;
            psxRegs.dloadReg[1] = 12;
            psxRegs.dloadVal[1] = 0x99;
            rec.stats.steps = rec.stats.step_int = 0;
            run_exit(&psxRegs, run_step(&psxRegs));
            psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
            assert(k ? rec.stats.step_int == 1 : rec.stats.steps == 1);
        }
        rec.env.precise = 0;
        Config.PreciseExceptions = 0;
        psxInt.ApplyConfig();
        flush_all();
        psxRegs.pc = 0xbfc00000;	/* BIOS ROM */
        bios[0] = bios[1] = bios[2] = bios[3] = 0;
        psxRegs.dloadReg[1] = 12;
        rec.stats.steps = rec.stats.step_int = 0;
        assert(run_step(&psxRegs) < 0 && rec.stats.step_int == 1);
        psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
        for (int k = 0; k < 2; k++) {
            psxRegs.pc = k ? 0x00010000 : 0x80010000;
            psxRegs.dloadReg[1] = 12;
            run_exit(&psxRegs, run_step(&psxRegs));
            psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
        }
        assert(step_find(0x80010000) && step_find(0x00010000));
        assert(ram_word(0x80010000, &word));
        ((u32 *)ram)[word] = ADDIU(3, 3, 7);
        rec_clear(0x00010000, 1);
        for (unsigned s = 0; s < STEPS; s++)
            assert(!rec.steps[s].valid || (rec.steps[s].pc & 0x1fffff) != 0x10000);
        jit_free();
        psxInt.Shutdown();
    }

    /* A store that stops the frame at an entry with a pending load, in a
       step block and, in precise mode, in the interpreter. */
    for (int precise = 0; precise < 2; precise++) {
        psxRegisters ref;

        load_words(0x80010000, (const u32[]){SW(8, 0, 4), ADDU(10, 8, 0),
            BEQ(0, 0, -1), 0}, 4);
        program_pc = 0x80010000;
        stop_cycle = 100;
        dma_irq_test = 1;
        stop_after_dma_write = 1;
        setup_program();
        Config.PreciseExceptions = precise;
        psxInt.ApplyConfig();
        psxRegs.GPR.r[8] = 0x11;
        psxRegs.dloadSel = 1;
        psxRegs.dloadReg[0] = 8;
        psxRegs.dloadVal[0] = 0x1234;
        psxInt.Execute(&psxRegs);
        ref = psxRegs;
        psxInt.Shutdown();
        setup_program();
        Config.PreciseExceptions = precise;
        psxInt.ApplyConfig();
        psxRegs.GPR.r[8] = 0x11;
        psxRegs.dloadSel = 1;
        psxRegs.dloadReg[0] = 8;
        psxRegs.dloadVal[0] = 0x1234;
        jit_setup();
        rec.env.precise = precise;
        psxRegs.next_interupt = stop_cycle;
        rec.stats.steps = rec.stats.step_int = 0;
        psxRec.Execute(&psxRegs);
        dma_irq_test = 0;
        stop_after_dma_write = 0;
        assert(precise ? rec.stats.step_int == 1 : rec.stats.steps == 1);
        assert(psxRegs.stop && psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(psxRegs.dloadSel == ref.dloadSel);
        assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
        assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
        jit_free();
        psxInt.Shutdown();
        Config.PreciseExceptions = 0;
    }

    /* A step block is dropped with its page: the new word runs. */
    {
        const u32 old_word = ADDIU(3, 3, 1), new_word = ADDIU(3, 3, 100);
        u32 word;

        load_words(0x80010000, (const u32[]){old_word, BEQ(0, 0, -1), 0}, 3);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        for (int k = 0; k < 2; k++) {
            psxRegs.pc = 0x80010000;
            psxRegs.dloadSel = 0;
            psxRegs.dloadReg[1] = 9;
            psxRegs.dloadVal[1] = 0x99;
            assert(run_step(&psxRegs) >= 0);
            assert(psxRegs.pc == 0x80010004 && psxRegs.dloadReg[1] == 9);
            psxRegs.dloadReg[1] = 0;
            assert(ram_word(0x80010000, &word));
            ((u32 *)ram)[word] = new_word;
            rec_clear(0x80010000, 1);
        }
        assert(psxRegs.GPR.r[3] == 101);
        jit_free();
        psxInt.Shutdown();
    }

    for (unsigned f = 0; f < sizeof(firsts) / sizeof(*firsts); f++)
    for (unsigned r = 0; r < 4; r++)
    for (en_layout = 0; en_layout < 3; en_layout++)
    for (en_sel = 0; en_sel < 2; en_sel++) {
        const u32 src[] = {firsts[f][0], firsts[f][1], ADDU(13, 8, 2),
            ADDU(14, 8, 31), ADDU(15, 8, 2), 0, BEQ(0, 0, -1), 0};

        en_reg[0] = regs[r][0];
        en_reg[1] = regs[r][1];
        prepare = en_prepare;
        load_words(0x80010000, src, 8);
        load_words(0x80000080, (const u32[]){BEQ(0, 0, -1), 0}, 2);
        stop_cycle = 300;
        any_exc_test = 1;
        rec.stats.steps = rec.stats.step_int = 0;
        run_check(0x80010000, ~0u, NULL);
        any_exc_test = 0;
        prepare = NULL;
        /* MFC0 runs in the interpreter (its own load then enters the
           next instruction in a step block); the others in step blocks. */
        if (f == 13)
            assert(rec.stats.step_int == 1 && rec.stats.steps >= 1);
        else if (f > 13)
            assert(rec.stats.steps >= 1);
        else
            assert(rec.stats.steps >= 1 && rec.stats.step_int == 0);
        /* The slot steps switch the slots as the interpreter does. */
    }
}

/* GTE commands run in the GTE helper outside precise mode with SR.CU2
   set: in the block body, delay slots and step blocks. */
#define GTE(bits, f)	(0x4a000000 | (bits) | (f))

/* gteBusyCycle - cycle after the setup, or 0 to keep it */
static u32 gte_busy;

/* check_gte_wrap(): busy for the interpreter and generated code */
static u32 wrap_int, wrap_busy;

static void wrap_int_busy(void)
{
    psxRegs.gteBusyCycle = wrap_int;
}

/* Called at the end of prepare_gte() */
static void (*gte_setup)(void);

static void prepare_gte(void)
{
    if (wrap_base)
        prepare_wrap();
    if (gte_busy)
        psxRegs.gteBusyCycle = psxRegs.cycle + gte_busy;
    psxInt.ApplyConfig();
    if (gte_setup)
        gte_setup();
}

/* Runs cop2_src (without an end) in both modes with SR.CU2 set; returns
   the GTE helper calls of the translated run. */
/* SR for run_gte() */
static u32 gte_sr = 0x40000000;

static unsigned run_gte(void (*before)(void), unsigned exceptions)
{
    emit_word(0x1000ffff);	/* b . */
    emit_word(0);
    initial_sr = gte_sr;
    prepare = prepare_gte;
    gte_calls = cop2_mem_calls = partial_calls = exec_calls = 0;
    load_words(0x80010000, cop2_src, cop2_n);
    run_check(0x80010000, exceptions, before);
    prepare = NULL;
    initial_sr = 0;
    return gte_calls;
}

/* Every data and control register from seed */
static void gte_regs(unsigned seed)
{
    for (unsigned r = 0; r < 32; r++) {
        emit_li(8, 0x80017ff3u * (r + seed) ^ 0x5a5a00ffu);
        emit_word(MTC2(8, r));
        emit_li(8, 0x9e3779b9u * (r + seed + 3) ^ 0x00ff8001u);
        emit_word(CTC2(8, r));
    }
}

static u32 gte_rand(u32 *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

/* cop2_cmd() before the handler was chosen at translation */
static void cop2_cmd_dispatch(psxRegisters *regs, u32 code, u32 n)
{
    u32 cycle = regs->cycle, next = regs->next_interupt;

    add_insns(regs, n);
    if (!Config.DisableStalls)
        gteCheckStall(code & 0x3f);
    gteDispatch(&regs->CP2, code);
    add_insns(regs, -(s32)n);
    if (regs->cycle != cycle || regs->next_interupt != next)
        rec_budget = budget(regs);
}

/* Command words: funct f with lm, cv, v, mx and sf from v (8 bits) and
   one of the unused bits 20-24 from bit 8 */
static u32 gte_code(u32 f, u32 v)
{
    return 0x4a000000 | f | (v & 1) << 10 | (v >> 1 & 0x7f) << 13
        | (v >> 8 & 1) << (20 + f % 5);
}

/* Every funct and field combination: the handler chosen at translation
   against gteDispatch(), on random registers, with and without stalls;
   then in translated code against the interpreter. */
static void check_gte_handlers(void)
{
    u32 s = 7;
    unsigned none = 0;

    for (int stalls = 0; stalls < 2; stalls++)
    for (u32 f = 0; f < 64; f++)
    for (u32 v = 0; v < 512; v++) {
        u32 code = gte_code(f, v), n = 1 + gte_rand(&s) % 200;
        psxRegisters before, expected;
        s32 budget_expected;

        Config.DisableStalls = stalls;
        /* Values as MTC2 and CTC2 store them */
        for (unsigned r = 0; r < 32; r++) {
            (MTC2)(&psxRegs.CP2, gte_rand(&s) >> (gte_rand(&s) & 24), r);
            (CTC2)(&psxRegs.CP2, gte_rand(&s) >> (gte_rand(&s) & 24), r);
        }
        psxRegs.cycle = gte_rand(&s);
        psxRegs.subCycle = gte_rand(&s) & 0xffff;
        psxRegs.subCycleStep = 0x10000 + (gte_rand(&s) & 0x7fff);
        psxRegs.gteBusyCycle = psxRegs.cycle + 60 - gte_rand(&s) % 80;
        psxRegs.next_interupt = psxRegs.cycle + gte_rand(&s) % 400;
        rec_budget = 0x12345;
        before = psxRegs;
        cop2_cmd_dispatch(&psxRegs, code, n);
        expected = psxRegs;
        budget_expected = rec_budget;
        psxRegs = before;
        rec_budget = 0x12345;
        none += !gteGetHandler(code);
        cop2_cmd(&psxRegs, code, n, gte_select(code));
        assert(!memcmp(&psxRegs.CP2, &expected.CP2, sizeof(expected.CP2)));
        assert(psxRegs.cycle == expected.cycle && psxRegs.subCycle == expected.subCycle);
        assert(psxRegs.gteBusyCycle == expected.gteBusyCycle);
        assert(rec_budget == budget_expected);
    }
    /* Functs without a command go to gteDispatch(). */
    assert(none > 0 && none < 2 * 64 * 512);
    Config.DisableStalls = 0;

    /* In translated code: 8 field values of every funct per run */
    for (int stalls = 0; stalls < 2; stalls++)
    for (u32 v0 = 0; v0 < 512; v0 += 8) {
        disable_stalls = stalls;
        cop2_n = 0;
        gte_regs(v0 + stalls);
        for (u32 v = v0; v < v0 + 8; v++)
            for (u32 f = 0; f < 64; f++)
                emit_word(gte_code(f, v));
        stop_cycle = 40000;
        assert(run_gte(NULL, 0) == 512 && exec_calls == 0);
    }
    disable_stalls = 0;
}

/* psxDma6() from the core (test_rv32rec.py) */
#include "psxdma.h"
#include "real-dma6.inc"

/* The core's branch test at cycle c with GTE busy cycle b; returns the
   busy cycle after it */
static u32 busy_branch(u32 c, u32 b)
{
    psxRegs.cycle = psxRegs.psxNextsCounter = c;
    psxRegs.gteBusyCycle = b;
    psxBranchTest(&psxRegs);
    return psxRegs.gteBusyCycle;
}

/* In the interpreter with CU2 at 100%: DMA6 starts without a branch, each
   adding up to bcr cycles, until the cycle is target, then MFC2. Returns
   the cycle after MFC2. */
static u32 dma6_mfc2(u32 target, u32 bcr)
{
    static u32 code[0x30000];
    u32 total = target - psxRegs.cycle, pairs = (total - 3) / (bcr + 2);
    u32 last = total - pairs * (bcr + 2) - 3, n = pairs * 2 + 4;

    assert(last > 0 && last <= bcr && n <= sizeof(code) / sizeof(*code));
    for (u32 k = 0; k < pairs; k++) {
        code[k * 2] = SW(9, 0xe8, 12);	/* CHCR: stop */
        code[k * 2 + 1] = SW(10, 0xe8, 12);	/* CHCR: start, BCR cycles */
    }
    code[pairs * 2] = SW(11, 0xe4, 12);	/* BCR = last */
    code[pairs * 2 + 1] = SW(9, 0xe8, 12);
    code[pairs * 2 + 2] = SW(10, 0xe8, 12);
    code[pairs * 2 + 3] = MFC2(15, 0);
    load_words(0x80040000, code, n);
    /* No load still pending from earlier code */
    psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
    psxRegs.GPR.r[9] = 2;
    psxRegs.GPR.r[10] = 0x11000002;
    psxRegs.GPR.r[11] = last;
    psxRegs.GPR.r[12] = 0x1f801000;
    psxRegs.pc = 0x80040000;
    psxRegs.stop = 0;
    HW_DMA6_MADR = SWAP32(4);	/* the table stops at the RAM start */
    HW_DMA6_BCR = SWAP32(bcr);
    HW_DMA6_CHCR = 0;
    HW_DMA_PCR = SWAP32(8u << 24);
    dma6_test = 1;
    for (u32 i = 0; i + 1 < n; i++)
        execIOne(&psxRegs);
    assert(psxRegs.cycle == target);
    execIOne(&psxRegs);
    dma6_test = 0;
    return psxRegs.cycle;
}

/* The core moves a GTE busy cycle more than 2^30 cycles old up to the
   cycle in the branch test and before adding many cycles. In the
   interpreter, MFC2 2^32 - 20 cycles after a transfer then does not
   stall, after branch tests 2^29 cycles apart or 2^30 + 1 and 2^31 - 21
   cycles apart, or after DMA6 starts with no branch (65535, 2^31 or
   2^32 - 323 cycles each); the old busy cycle would be 20 cycles ahead
   there. */
static void check_gte_refresh(void)
{
    const u32 code = MFC2(10, 0);
    u32 b = 100;

    cycle_mult = 100;
    initial_sr = 0x40000000;	/* CU2 */
    load_words(0x80010000, &code, 1);
    program_pc = 0x80010000;
    setup_program();
    psxInt.ApplyConfig();
    psxRegs.psxNextCounter = 0x40000000;
    /* Bounds: 44 ahead and 2^30 back stay; 2^30 + 1 and 2^31 + 1 back
       move; a busy cycle ahead stays across the 2^32 wrap. */
    assert(busy_branch(0x12345678, 0x12345678 + 44) == 0x12345678 + 44);
    assert(busy_branch(0x12345678, 0x12345678 - (1u << 30)) == 0x12345678 - (1u << 30));
    assert(busy_branch(0x12345678, 0x12345678 - (1u << 30) - 1) == 0x12345678);
    assert(busy_branch(0x12345678, 0x12345678 - (1u << 31) - 1) == 0x12345678);
    assert(busy_branch(0xfffffff0, 0xfffffff0 + 30) == 0xfffffff0 + 30);
    psxRegs.gteBusyCycle = psxRegs.cycle + 30;
    psxGteBusyRefresh(&psxRegs, 10);
    assert(psxRegs.gteBusyCycle == 0xfffffff0 + 30);
    /* Gaps of 2^30 + 1 and 2^31 - 21 cycles between branch tests, from a
       busy cycle 2^30 old: MFC2 at the end does not stall. */
    b = busy_branch(100 + (1u << 30), 100);
    assert(b == 100);
    b = busy_branch(100 + (1u << 31) + 1, b);
    assert(b == 100 + (1u << 31) + 1);
    psxRegs.cycle = 100 - 20;
    psxRegs.pc = 0x80010000;
    psxRegs.stop = 0;
    execIOne(&psxRegs);
    assert(psxRegs.cycle == 100 - 19);
    b = 100;
    for (u32 k = 1; k < 8; k++)
        b = busy_branch(100 + k * (1u << 29), b);
    assert(b == 100 + 6 * (1u << 29));
    psxRegs.cycle = 100 - 20;
    psxRegs.pc = 0x80010000;
    psxRegs.stop = 0;
    execIOne(&psxRegs);
    assert(psxRegs.cycle == 100 - 19);

    for (int k = 0; k < 3; k++) {
        psxRegs.cycle = 400;
        psxRegs.gteBusyCycle = 100;
        assert(dma6_mfc2(100 - 20, k ? k > 1 ? 0xfffffff0 : 1u << 31 : 65535) == 100 - 19);
    }
    /* The refresh puts the busy cycle at the cycle after the addition. */
    psxRegs.cycle = 1000;
    psxRegs.gteBusyCycle = 900;
    psxGteBusyRefresh(&psxRegs, 0xffffffe0);
    assert(psxRegs.gteBusyCycle == 1000 + 0xffffffe0);
    psxInt.Shutdown();
    initial_sr = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* A GTE command calls its handler from generated code when it does not
   stall, and takes the helper when it does. Busy time around the stall
   limit, with and without stalls. */
static void check_gte_direct(void)
{
    unsigned outcomes[2] = {0};

    for (int stalls = 0; stalls < 2; stalls++)
        for (u32 busy = 1; busy <= 60; busy++) {
            disable_stalls = !stalls;
            gte_busy = busy;
            stop_cycle = 400;
            cop2_n = 0;
            emit_word(NCLIP);
            gte_helper_calls = gte_direct_calls = 0;
            assert(run_gte(NULL, 0) == 1 && exec_calls == 0);
            assert(gte_helper_calls + gte_direct_calls == 1);
            if (!stalls)
                assert(gte_direct_calls == 1);
            else
                outcomes[gte_helper_calls]++;
        }
    /* Both paths ran with stalls. */
    assert(outcomes[0] && outcomes[1]);
    disable_stalls = 0;
    gte_busy = 0;
}

/* The stall routines at the budget cap with a long block after it: a
   block of 105 adds links to one of 120 adds, MTC2 and NCLIP, which links
   back, until the frame ends. With the cap, a transfer's count stays
   below about s4 + 230; without it, it grows past 2^32 / step. Up to
   RV32REC_STEP32, the 32-bit routines run; above it, the 64-bit ones. */
static void check_gte_timing(void)
{
    static const int mults[] = {100, 175, 6400, 6500, 30000};

    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++) {
        u32 step = 0x10000u * (u32)mults[m] / 100;

        cycle_mult = mults[m];
        cop2_n = 0;
        for (unsigned k = 0; k < 105; k++)
            emit_word(ADDIU(9, 9, 1));
        emit_word(BEQ(0, 0, 1));
        emit_word(0);
        for (unsigned k = 0; k < 120; k++)
            emit_word(ADDIU(9, 9, 1));
        emit_word(MTC2(9, 9));
        emit_word(NCLIP);
        emit_word(BEQ(0, 0, -230));
        emit_word(0);
        stop_cycle = 600000;
        gte_helper_calls = gte_direct_calls = 0;
        assert(run_gte(NULL, 0) > 4 && exec_calls == 0);
        /* Each transfer here is checked: busy is equal bit for bit. */
        assert(psxRegs.gteBusyCycle == run_expected.gteBusyCycle);
        assert(rec.env.stall == rec.env.stall_at[step > RV32REC_STEP32]);
        assert(rec.env.stall_cmd == rec.env.stall_cmd_at[step > RV32REC_STEP32]);

        /* A step across RV32REC_STEP32 through ApplyConfig picks the other
           routines and drops the blocks. */
        setup_program();
        jit_setup();
        {
            u32 flushes = rec.stats.flushes;
            int wide = step > RV32REC_STEP32;

            Config.cycle_multiplier = wide ? 100 : 30000;
            psxRec.ApplyConfig();
            assert(rec.env.stall == rec.env.stall_at[!wide]);
            assert(rec.env.stall_cmd == rec.env.stall_cmd_at[!wide]);
            assert(rec.stats.flushes == flushes + 1);
        }
        jit_free();
        psxInt.Shutdown();
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* Stall routine calls of COP2 transfers in the last translated run */
static unsigned transfer_checks(void)
{
    return contract_calls[RV32_CALL_STALL];
}

static unsigned run_gte_checks(void (*before)(void))
{
    memset(contract_calls, 0, sizeof(contract_calls));
    run_gte(before, 0);
    return transfer_checks();
}

static void step1_off(void)
{
    rec.env.step1 = 0;
}

/* Starts a program: the first entry has no budget, so it leaves at the
   first branch; the code after this one runs as one block. */
static void gte_start(void)
{
    stop_cycle = 400;
    cop2_n = 0;
    emit_word(BEQ(0, 0, 1));
    emit_word(0);
}

/* COP2 transfers skip the stall check where translation shows no stall:
   after another transfer, and gte_cycletab cycles or more words after a
   command. Joins and steps under a cycle per instruction keep it. */
static void check_gte_static(void)
{
    static const u32 busy[] = {1, 20, 44, 45, 60, (u32)-100};

    ff_on = 0;
    for (int m = 0; m < 2; m++) {
        cycle_mult = m ? 175 : 100;
        /* Transfers after a transfer, also in a delay slot and after the
           branch (a load in the slot would end the block). busy is ahead
           or past at the first one. */
        for (unsigned b = 0; b < sizeof(busy) / sizeof(*busy); b++) {
            gte_busy = busy[b];
            gte_start();
            emit_word(MTC2(9, 0));
            emit_word(MTC2(9, 1));
            emit_word(MFC2(10, 0));
            emit_word(LWC2(2, 0, 4));
            emit_word(SWC2(0, 8, 4));
            emit_word(BNE(9, 0, 3));
            emit_word(CTC2(9, 0));
            emit_word(MFC2(12, 1));
            emit_word(ADDIU(9, 9, 1));
            assert(run_gte_checks(NULL) == 1);
        }
        gte_busy = 0;
        /* MTC2, NCLIP (8 cycles), d - 1 adds, MFC2: MFC2 is checked
           when d < 8 */
        for (unsigned d = 1; d <= 10; d++) {
            gte_start();
            emit_word(MTC2(9, 0));
            emit_word(NCLIP);
            for (unsigned k = 1; k < d; k++)
                emit_word(ADDIU(9, 9, 1));
            emit_word(MFC2(10, 24));
            assert(gte_cycletab[NCLIP & 0x3f] == 8);
            assert(run_gte_checks(NULL) == 1 + (d < 8));
            /* Without a cycle per instruction, the check stays. */
            assert(run_gte_checks(step1_off) == 2);
        }
        /* A join after a transfer, reached from a branch 3 words after
           NCLIP: the check stays and stalls on that path. */
        gte_start();
        emit_word(ADDIU(9, 0, 1));
        emit_word(NCLIP);
        emit_word(BNE(9, 0, 2));
        emit_word(0);
        emit_word(MTC2(9, 0));
        emit_word(MFC2(10, 24));
        assert(run_gte_checks(NULL) == 1);
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
    /* ApplyConfig across a cycle per instruction drops the blocks. */
    setup_program();
    jit_setup();
    for (int k = 0; k < 2; k++) {
        u32 flushes = rec.stats.flushes;

        Config.cycle_multiplier = k ? 100 : 50;
        psxRec.ApplyConfig();
        assert(rec.env.step1 == k && rec.stats.flushes == flushes + 1);
    }
    jit_free();
    psxInt.Shutdown();
    ff_on = 1;
}

static void wrap_jit_busy(void)
{
    psxRegs.gteBusyCycle = wrap_busy;
}

/* The core's branch test at cycle c with busy cycle b; returns the busy
   cycle after it */
static u32 wrap_branch(u32 c, u32 b)
{
    psxRegs.cycle = psxRegs.psxNextsCounter = c;
    psxRegs.gteBusyCycle = b;
    psxBranchTest(&psxRegs);
    return psxRegs.gteBusyCycle;
}

/* A transfer without the check leaves gteBusyCycle behind the
   interpreter's. Branch tests move a busy cycle more than 2^30 cycles
   old up to the cycle, so 2^32 cycles later a check does not take it as
   0..44 cycles ahead, in generated code or in the interpreter that
   continues a JIT run. */
static void check_gte_wrap(void)
{
    psxRegisters from_jit, from_int;
    u32 jit_busy, int_busy, code = MFC2(10, 0), out[2];

    cycle_mult = 100;

    /* MTC2, 40 adds, MTC2 without the check */
    stop_cycle = 400;
    cop2_n = 0;
    gte_busy = (u32)-100;
    emit_word(MTC2(9, 0));
    for (unsigned k = 0; k < 40; k++)
        emit_word(ADDIU(9, 9, 1));
    emit_word(MTC2(9, 1));
    assert(run_gte_checks(NULL) == 1);
    jit_busy = psxRegs.gteBusyCycle;
    int_busy = run_expected.gteBusyCycle;
    assert(int_busy - jit_busy == 41);
    from_jit = psxRegs;
    from_int = run_expected;

    /* Both states continue in the interpreter without GTE use, with a
       branch test every 2^29 cycles, or through DMA6 starts with no branch,
       then run MFC2 2^32 - 20 cycles after the JIT busy cycle: no stall in
       either. Unmoved, the JIT busy cycle would be 20 cycles ahead there. */
    psxRec.Shutdown();
    psxCpu = &psxInt;
    assert(psxInt.Init() == 0);
    psxInt.ApplyConfig();
    load_words(0x80020000, &code, 1);
    for (unsigned k = 0; k < 2; k++) {
        psxRegs = k ? from_jit : from_int;
        psxRegs.psxNextCounter = 0x40000000;
        for (u32 t = 1; t < 8; t++)
            wrap_branch(jit_busy + t * (1u << 29), psxRegs.gteBusyCycle);
        psxRegs.cycle = jit_busy - 20;
        psxRegs.pc = 0x80020000;
        psxRegs.stop = 0;
        execIOne(&psxRegs);
        out[k] = psxRegs.cycle;
    }
    assert(out[0] == jit_busy - 19 && out[1] == out[0]);
    /* The same with DMA6 starts and no branch test in the interval */
    for (unsigned k = 0; k < 2; k++) {
        psxRegs = k ? from_jit : from_int;
        out[k] = dma6_mfc2(jit_busy - 20, k ? 65535 : 1u << 31);
    }
    psxInt.Shutdown();
    assert(out[0] == jit_busy - 19 && out[1] == out[0]);

    /* Branch tests every 2^29 cycles without GTE use */
    setup_program();
    jit_setup();
    psxRegs.gteBusyCycle = jit_busy;
    psxRegs.psxNextCounter = 0x40000000;
    for (u32 k = 1; k < 8; k++) {
        psxRegs.cycle = psxRegs.psxNextsCounter = jit_busy + k * (1u << 29);
        branch_test(&psxRegs);
    }
    assert(psxRegs.gteBusyCycle == jit_busy + 6 * (1u << 29));
    wrap_busy = psxRegs.gteBusyCycle;
    jit_free();
    psxInt.Shutdown();

    /* MFC2 at 2^32 - 20 cycles after jit_busy: the interpreter's busy is
       61 cycles ahead modulo 2^32, the unmoved one would be 20. */
    cop2_n = 0;
    gte_busy = 0;
    gte_setup = wrap_int_busy;
    wrap_int = int_busy;
    wrap_base = jit_busy - 20;
    stop_cycle = wrap_base + 400;
    emit_word(MFC2(10, 0));
    assert(run_gte_checks(wrap_jit_busy) == 1);
    gte_setup = NULL;
    wrap_base = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
}

static void check_gte(void)
{
    /* sf, lm, the MVMVA fields and other bits of the command word */
    static const u32 bits[] = {
        0, 1u << 19 | 1u << 10, 3u << 17 | 3u << 15 | 3u << 13,
        0x01f00000 | 1u << 19 | 2u << 17 | 1u << 15 | 2u << 13 | 1u << 10,
    };
    static const int mults[] = {100, 133, 175};

    /* Every funct with each bit set, defined or not, with and without
       stalls. */
    for (int stalls = 0; stalls < 2; stalls++) {
        disable_stalls = stalls;
        cop2_n = 0;
        gte_regs(1 + stalls);
        for (unsigned b = 0; b < 4; b++)
            for (unsigned f = 0; f < 64; f++) {
                if (f % 16 == 0) {
                    emit_li(8, 0x00400040 + 0x10001 * f + b);
                    emit_word(MTC2(8, 0));	/* VXY0 */
                    emit_word(MTC2(8, 9));	/* IR1 */
                }
                emit_word(GTE(bits[b], f));
            }
        stop_cycle = 20000;
        assert(run_gte(NULL, 0) == 256 && exec_calls == 0);
    }

    /* The stall: busy time behind the cycle count, at the 44-cycle limit
       and past it; integer and fractional steps; the cycle count wraps. */
    for (int stalls = 0; stalls < 2; stalls++)
    for (unsigned m = 0; m < 3; m++)
    for (unsigned w = 0; w < 2; w++)
    for (u32 busy = 39; busy <= 52; busy++) {
        disable_stalls = stalls;
        cycle_mult = mults[m];
        wrap_base = w ? 0xffffffa0 : 0;
        gte_busy = busy == 39 ? ~0u : busy;
        stop_cycle = wrap_base + 400;
        cop2_n = 0;
        emit_word(RTPS);
        emit_word(NCLIP);	/* waits for RTPS */
        emit_word(MFC2(2, 14));
        emit_word(0);
        emit_word(SW(2, 0, 4));
        assert(run_gte(NULL, 0) == 2 && exec_calls == 0);
    }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
    wrap_base = gte_busy = 0;

    /* GTE commands in delay slots: taken and not taken branches, JAL, JR
       and a loop. */
    {
        const u32 src[] = {
            LUI(9, 0x8001), ORI(9, 9, 0x40),
            BEQ(0, 0, 1), RTPS,	/* to 4 */
            BNE(0, 0, 1), NCLIP,	/* not taken */
            JAL(0x80010030), RTPS,
            JR(9), NCLIP,	/* to 16 */
            0, 0,
            JR(31), NCLIP,	/* 12: f */
            0, 0,
            BEQ(0, 0, -1), RTPS,	/* 16 */
        };

        for (int stalls = 0; stalls < 2; stalls++) {
            disable_stalls = stalls;
            cop2_n = 0;
            for (unsigned k = 0; k < sizeof(src) / sizeof(*src); k++)
                emit_word(src[k]);
            stop_cycle = 2000;
            memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
            assert(run_gte(NULL, 0) >= 7 && exec_calls == 0);
            assert(rec.stats.reason[RV32REC_X_SLOT] == 0);
        }
        disable_stalls = 0;
    }

    /* Loads pending across GTE commands: the command fields name t8. */
    {
        const u32 src[] = {
            LUI(9, 0x8002), LW(24, 0, 9), RTPS, ADDU(10, 24, 0),
            LW(8, 0, 9), NCLIP, ADDU(11, 8, 0),
            LW(12, 0, 9), RTPS, RTPS, ADDU(13, 12, 0),
            LW(24, 4, 9), GTE(0, 0x3f), ADDIU(24, 24, 1),
            SW(10, 0, 4), SW(11, 4, 4), SW(13, 8, 4), SW(24, 12, 4),
        };

        cop2_n = 0;
        for (unsigned k = 0; k < sizeof(src) / sizeof(*src); k++)
            emit_word(src[k]);
        stop_cycle = 400;
        assert(run_gte(NULL, 0) == 5 && exec_calls == 0);
    }

    /* Precise mode and SR.CU2 clear keep the requests. */
    cop2_n = 0;
    emit_word(RTPS);
    emit_word(NCLIP);
    stop_cycle = 400;
    assert(run_gte(set_precise, 0) == 0 && exec_calls >= 1);
    rec.env.precise = 0;
    load_words(0x80000080, (const u32[]){0x1000ffff, 0}, 2);
    stop_cycle = 400;
    gte_calls = 0;
    check_program((const u32[]){RTPS, 0, 0x1000ffff, 0}, 4, 0x80010000, 1);
    assert(gte_calls == 0 && psxRegs.pc == 0x80000080);
    gte_calls = 0;
    check_program((const u32[]){BEQ(0, 0, 1), RTPS, 0, 0x1000ffff, 0}, 5, 0x80010000, 1);
    assert(gte_calls == 0 && psxRegs.pc == 0x80000080 && (s32)psxRegs.CP0.n.Cause < 0);
    /* A step block entry: the interpreter raises it. */
    load_words(0x80010000, (const u32[]){RTPS, 0, 0x1000ffff, 0}, 4);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    psxRegs.dloadReg[1] = 9;
    rec.stats.steps = rec.stats.step_int = 0;
    gte_calls = 0;
    assert(run_step(&psxRegs) < 0 && rec.stats.step_int == 1 && gte_calls == 0);
    assert(psxRegs.pc == 0x80000080 && (psxRegs.CP0.n.Cause >> 2 & 31) == R3000E_CpU);
    jit_free();
    psxInt.Shutdown();

    /* MTC0 clears SR.CU2 between two calls of a translated command. */
    {
        const u32 src[] = {
            JAL(0x80010020), 0,
            0x40806000, 0,	/* mtc0 zero, sr */
            JAL(0x80010020), 0,
            0x1000ffff, 0,
            RTPS, ADDIU(3, 3, 1), JR(31), 0,	/* 8: f */
        };

        cop2_n = 0;
        for (unsigned k = 0; k < sizeof(src) / sizeof(*src); k++)
            emit_word(src[k]);
        stop_cycle = 2000;
        initial_sr = 0x40000000;
        prepare = prepare_gte;
        gte_calls = 0;
        check_program(cop2_src, cop2_n, 0x80010000, 1);
        prepare = NULL;
        initial_sr = 0;
        assert(gte_calls == 1 && psxRegs.GPR.r[3] == 1 && psxRegs.pc == 0x80000080);
    }

    /* Step blocks: a command entered with loads pending, alone and in
       delay slots, against one interpreter instruction. */
    {
        static const u32 ones[][2] = {
            {RTPS, 0}, {GTE(1u << 19, 0x12), 0}, {BEQ(8, 9, 2), RTPS},
            {BNE(0, 8, 2), NCLIP}, {JR(10), RTPS},
        };

        for (unsigned o = 0; o < sizeof(ones) / sizeof(*ones); o++)
        for (en_layout = 0; en_layout < 3; en_layout++)
        for (en_sel = 0; en_sel < 2; en_sel++) {
            psxRegisters ref;

            en_reg[0] = 2;
            en_reg[1] = 8;
            for (int k = 0; k < 2; k++) {
                load_words(0x80010000, (const u32[]){ones[o][0], ones[o][1], 0, 0}, 4);
                program_pc = 0x80010000;
                setup_program();
                psxRegs.CP0.n.SR = 0x40000000;
                psxInt.ApplyConfig();
                en_prepare();
                psxRegs.CP2D.r[0] = 0x00200030;	/* VXY0 */
                psxRegs.CP2C.r[29] = 0x155;	/* ZSF3 */
                psxRegs.gteBusyCycle = psxRegs.cycle + 20;
                if (!k) {
                    execIOne(&psxRegs);
                    ref = psxRegs;
                    psxInt.Shutdown();
                    continue;
                }
                jit_setup();
                rec.env.cu2 = 1;
                psxRegs.next_interupt = 0x40000000;
                rec.stats.steps = 0;
                gte_calls = 0;
                run_exit(&psxRegs, run_step(&psxRegs));
            }
            assert(rec.stats.steps == 1 && gte_calls == 1);
            assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
            assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
            assert(psxRegs.gteBusyCycle == ref.gteBusyCycle);
            assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
            assert(psxRegs.subCycle == ref.subCycle);
            assert(psxRegs.dloadSel == ref.dloadSel);
            assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
            assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
            jit_free();
            psxInt.Shutdown();
        }
    }
}

/* LWC2 and SWC2 outside precise mode, with any SR.CU2: in the block
   body, delay slots and step blocks. */

/* The I/O accesses of the interpreter run */
static struct io_access io_ref[64];
static unsigned io_ref_n;

static void io_split(void)
{
    memcpy(io_ref, io_log, sizeof(io_log));
    io_ref_n = io_n;
    io_n = 0;
}

/* Runs cop2_src as run_gte() does and compares the I/O accesses; before
   then runs as run_check() has it. */
static void (*io_before)(void);

static void io_split_before(void)
{
    io_split();
    if (io_before)
        io_before();
}

static unsigned run_gte_io_before(void (*before)(void))
{
    unsigned n;

    io_logging = 1;
    io_n = 0;
    io_before = before;
    n = run_gte(io_split_before, 0);
    io_before = NULL;
    io_logging = 0;
    assert(io_n == io_ref_n && !memcmp(io_log, io_ref, io_n * sizeof(*io_log)));
    return n;
}

static unsigned run_gte_io(unsigned exceptions)
{
    unsigned n;

    io_logging = 1;
    io_n = 0;
    n = run_gte(io_split, exceptions);
    io_logging = 0;
    assert(io_n == io_ref_n && !memcmp(io_log, io_ref, io_n * sizeof(*io_log)));
    return n;
}

/* Scratchpad word k is 0x5c000000 + k at the setup. */
static void gte_scratch(void)
{
    for (u32 k = 0; k < 256; k++) {
        u32 v = 0x5c000000 + k;

        memcpy(hw_regs + 4 * k, &v, 4);
    }
}

static u32 scratch_ref[256];

/* Runs cop2_src (with its end) in the interpreter only and keeps the
   scratchpad. */
static void gte_scratch_ref(void)
{
    load_words(0x80010000, cop2_src, cop2_n);
    program_pc = 0x80010000;
    initial_sr = gte_sr;
    prepare = prepare_gte;
    setup_program();
    psxInt.Execute(&psxRegs);
    memcpy(scratch_ref, hw_regs, sizeof(scratch_ref));
    psxInt.Shutdown();
    prepare = NULL;
    initial_sr = 0;
}

/* The JIT run compiles the block at 0x80010030 first, for SR.CU2 set so
   that the first env_check() keeps it. */
static void gte_compile_12(void)
{
    u32 word;

    rec.env.cu2 = 1;
    assert(ram_word(0x80010030, &word) && compile(0x80010030, word));
}

/* gte_setup for an isolated cache */
static void gte_isolate(void)
{
    psxRegs.CP0.n.SR |= 1u << 16;
    map_test_ram(1);
}

static void check_gte_mem(void)
{
    static const int mults[] = {100, 133, 175};
    u32 data[64];

    for (unsigned k = 0; k < 64; k++)
        data[k] = 0x9e3779b9u * (k + 1) ^ 0x00ff00ffu;

    /* Every data register from memory and back, with and without stalls
       and SR.CU2; t0 is the base. Generated code runs plain registers in
       the first 2 MiB of KSEG0 (SWC2: a page_code byte of 0) and in the
       KUSEG scratchpad; LWC2 15 and 28 and SWC2 15, 28 and 29 call the
       helper, as does every other address. */
    static const struct { u32 base; unsigned calls; } bases[] = {
        { 0x80020100, 2 + 3 },	/* KSEG0 */
        { 0x00020100, 64 },	/* KUSEG */
        { 0xa0020100, 64 },	/* KSEG1 */
        { 0x1f800000, 2 + 3 },	/* scratchpad */
        { 0x9f800000, 64 },	/* scratchpad through KSEG0 */
        { 0x80020102, 64 },	/* misaligned */
    };

    for (unsigned b = 0; b < sizeof(bases) / sizeof(*bases); b++)
    for (int stalls = 0; stalls < 2; stalls++)
    for (int cu2 = 0; cu2 < 2; cu2++) {
        disable_stalls = stalls;
        gte_sr = cu2 ? 0x40000000 : 0;
        cop2_n = 0;
        emit_li(8, bases[b].base);
        for (unsigned r = 0; r < 32; r++)
            emit_word(LWC2(r, 4 * r, 8));
        for (unsigned r = 0; r < 32; r++)
            emit_word(SWC2(r, 0x100 + 4 * r, 8));
        load_words(0x80020100, data, 64);
        memcpy(hw_regs, data, sizeof(data));
        stop_cycle = 2000;
        assert(run_gte(NULL, 0) == 0 && exec_calls == 0);
        assert(cop2_mem_calls == bases[b].calls);
    }

    /* The same with the cache isolated: SWC2 to RAM takes the helper
       (page_code bytes); KSEG1 and the scratchpad stay writable. */
    static const struct { u32 base; unsigned calls; } isolated[] = {
        { 0x80020100, 2 + 32 },
        { 0xa0020100, 64 },
        { 0x1f800000, 2 + 3 },
    };

    gte_setup = gte_isolate;
    for (unsigned b = 0; b < sizeof(isolated) / sizeof(*isolated); b++) {
        cop2_n = 0;
        emit_li(8, isolated[b].base);
        for (unsigned r = 0; r < 32; r++)
            emit_word(LWC2(r, 4 * r, 8));
        for (unsigned r = 0; r < 32; r++)
            emit_word(SWC2(r, 0x100 + 4 * r, 8));
        load_words(0x80020100, data, 64);
        memcpy(hw_regs, data, sizeof(data));
        stop_cycle = 2000;
        assert(run_gte(NULL, 0) == 0 && exec_calls == 0);
        assert(cop2_mem_calls == isolated[b].calls);
    }
    gte_setup = NULL;
    map_test_ram(0);
    gte_sr = 0x40000000;

    /* The stall at the access: busy time behind, at and past the limit;
       fractional steps; the cycle count wraps. */
    for (int stalls = 0; stalls < 2; stalls++)
    for (unsigned m = 0; m < 3; m++)
    for (unsigned w = 0; w < 2; w++)
    for (u32 busy = 39; busy <= 52; busy++) {
        disable_stalls = stalls;
        cycle_mult = mults[m];
        wrap_base = w ? 0xffffffa0 : 0;
        gte_busy = busy == 39 ? ~0u : busy;
        stop_cycle = wrap_base + 400;
        cop2_n = 0;
        emit_word(LWC2(9, 0, 4));
        emit_word(RTPS);
        emit_word(SWC2(14, 4, 4));	/* waits for RTPS */
        emit_word(LWC2(0, 8, 4));
        /* A stall runs the helper: the SWC2 after RTPS, and the first LWC2
           while busy is at most 44 cycles ahead of it */
        assert(run_gte(NULL, 0) == 1 && exec_calls == 0);
        assert(cop2_mem_calls == (stalls ? 0 : 1 + (busy >= 40 && busy <= 45)));
    }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
    wrap_base = gte_busy = 0;

    /* I/O: the timer read sees the cycle of the access; the address is
       passed unaligned; a write that adds cycles and one that schedules
       an event; RAM unaligned as the memory stubs have it. */
    for (int stalls = 0; stalls < 2; stalls++) {
        disable_stalls = stalls;
        cop2_n = 0;
        emit_li(9, 0x1f801100);
        emit_word(RTPS);
        emit_word(LWC2(1, 0, 9));	/* IO_TIMER */
        emit_word(LWC2(2, 1, 9));	/* IO_TIMER + 1 */
        emit_li(10, 40);
        emit_word(MTC2(10, 3));
        emit_word(SWC2(3, 4, 9));	/* IO_BUMP */
        emit_word(LWC2(4, 0, 9));
        emit_word(SWC2(3, 8, 9));	/* IO_EVENT in 40 cycles */
        emit_word(ADDIU(11, 11, 1));
        emit_word(BEQ(0, 0, 1));
        emit_word(0);
        emit_word(LWC2(5, 0, 9));
        emit_word(LWC2(6, 1, 4));	/* RAM, unaligned */
        emit_word(SWC2(6, 0x23, 4));
        stop_cycle = 400;
        assert(run_gte_io(0) == 1 && cop2_mem_calls == 8 && exec_calls == 0);
        assert(io_n >= 6);
    }
    disable_stalls = 0;

    /* Delay slots: taken and not taken branches, JAL, JR, JALR with rd ==
       rs, and a loop; a load pending at the base register. */
    {
        const u32 src[] = {
            LUI(9, 0x8001), ORI(9, 9, 0x40),
            BEQ(0, 0, 1), LWC2(1, 0, 4),	/* to 4 */
            BNE(0, 0, 1), SWC2(1, 0x10, 4),	/* not taken */
            JAL(0x80010030), LWC2(2, 4, 4),
            JR(9), SWC2(2, 0x14, 4),	/* to 16 */
            0, 0,
            JR(31), SWC2(1, 0x18, 4),	/* 12: f */
            0, 0,
            /* 16: jalr t2, t2 to 24; the slot base is the link */
            LUI(10, 0x8001), ORI(10, 10, 0x60),
            0x01405009, SWC2(1, -0x48, 10),
            0, 0, 0, 0,
            /* 24: lw t3; lwc2 with the old t3 */
            LW(11, 0, 4), LWC2(7, 0x20, 11), SWC2(7, 0x30, 4),
            BEQ(0, 0, -1), SWC2(7, 0x34, 4),
        };

        for (int stalls = 0; stalls < 2; stalls++) {
            disable_stalls = stalls;
            cop2_n = 0;
            for (unsigned k = 0; k < sizeof(src) / sizeof(*src); k++)
                emit_word(src[k]);
            load_words(0x80020000, data, 64);
            stop_cycle = 2000;
            memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
            /* The helper runs the LWC2 from the old t3 (KUSEG RAM) and the
               SWC2 into the code page. */
            assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 2 && exec_calls == 0);
            assert(rec.stats.reason[RV32REC_X_SLOT] == 0);
        }
        disable_stalls = 0;
    }

    /* SWC2 to a data page in the delay slot of a loop: no exit. */
    cop2_n = 0;
    emit_li(9, 0x80020200);
    emit_word(ADDIU(13, 0, 4));
    emit_word(ADDIU(13, 13, -1));	/* loop */
    emit_word(BNE(13, 0, -2));
    emit_word(SWC2(1, 0, 9));
    stop_cycle = 400;
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
    assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 0 && exec_calls == 0);
    assert(!rec.stats.reason[RV32REC_X_DIRTY]);

    /* SWC2 over its own code ahead: the new word runs. */
    cop2_n = 0;
    emit_li(9, 0x80010000 + 4 * 8);
    emit_li(10, ADDIU(14, 14, 100));
    emit_word(MTC2(10, 0));	/* VXY0 */
    emit_word(0);
    emit_word(SWC2(0, 0, 9));
    emit_word(0);
    emit_word(ADDIU(14, 14, 1));	/* word 8: replaced */
    emit_word(SW(14, 0, 4));
    stop_cycle = 400;
    assert(run_gte(NULL, 0) == 0 && exec_calls == 0 && psxRegs.GPR.r[14] == 100);

    /* A slot SWC2 over the target of a conditional branch, translated in
       the same block: the branch exits, the new word runs. */
    cop2_n = 0;
    emit_li(9, 0x80010000 + 4 * 7);
    emit_li(10, ADDIU(14, 14, 100));
    emit_word(MTC2(10, 0));
    emit_word(BNE(10, 0, 1));	/* to 7 */
    emit_word(SWC2(0, 0, 9));
    emit_word(ADDIU(14, 14, 1));	/* word 7: replaced */
    emit_word(SW(14, 0, 4));
    stop_cycle = 400;
    assert(run_gte(NULL, 0) == 0 && exec_calls == 0 && psxRegs.GPR.r[14] == 100);

    /* A slot SWC2 or JR slot SWC2 that stops the frame after a branch
       test has set a future deadline: the target does not run. */
    dma_irq_test = 1;
    stop_after_dma_write = 1;
    for (int jr = 0; jr < 2; jr++) {
        cop2_n = 0;
        emit_li(25, IO_EVENT);
        emit_word(ADDIU(24, 0, 5));
        emit_word(SW(24, 0, 25));	/* event in 5 cycles */
        emit_word(ADDIU(13, 0, 3));
        emit_word(ADDIU(13, 13, -1));	/* 5: loop */
        emit_word(BNE(13, 0, -2));
        emit_word(0);
        emit_li(10, 0x80010000 + 4 * 12);
        emit_word(jr ? JR(10) : BNE(10, 0, 1));	/* to 12 */
        emit_word(SWC2(0, 0, 4));	/* a0 = DMA ICR */
        emit_word(ADDIU(14, 14, 1));	/* 12 */
        stop_cycle = 400;
        /* JR finds the compiled target. */
        assert(run_gte(jr ? gte_compile_12 : NULL, 0) == 0 && cop2_mem_calls == 1);
        assert(psxRegs.stop && psxRegs.pc == 0x80010030 && psxRegs.GPR.r[14] == 0);
    }
    dma_irq_test = stop_after_dma_write = 0;

    /* A load to t0 pending at LWC2 with rt field 8: CP2 register 8, not
       t0, so the load stays and the next instruction sees it. */
    cop2_n = 0;
    emit_word(LUI(9, 0x8002));
    emit_word(LW(8, 0, 9));
    emit_word(LWC2(8, 4, 9));
    emit_word(ADDU(10, 8, 0));
    emit_word(SW(10, 0, 4));
    load_words(0x80020000, data, 64);
    stop_cycle = 400;
    assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 0 && exec_calls == 0);
    assert(psxRegs.GPR.r[10] == 0x1234);	/* run_check() data */

    /* SWC2 to DMA ICR raises an enabled IRQ after a branch test has set
       a future deadline; the next branch takes it. */
    dma_irq_test = 1;
    gte_sr = 0x40000401;
    load_words(0x80000080, (const u32[]){0x1000ffff, 0}, 2);
    cop2_n = 0;
    emit_word(ORI(2, 0, 0x8000));
    emit_word(MTC2(2, 0));
    emit_word(ADDIU(13, 0, 3));
    emit_word(ADDIU(13, 13, -1));	/* 3: loop */
    emit_word(BNE(13, 0, -2));
    emit_word(0);
    emit_word(SWC2(0, 0, 4));	/* a0 = DMA ICR */
    emit_word(ADDIU(11, 11, 1));
    emit_word(BEQ(0, 0, -1));
    emit_word(ADDIU(12, 12, 1));
    stop_cycle = 400;
    assert(run_gte(NULL, 1) == 0 && cop2_mem_calls == 1 && psxRegs.pc == 0x80000080);
    dma_irq_test = 0;
    gte_sr = 0x40000000;

    /* Precise mode keeps the requests: the generator flag alone, and with
       the interpreter in precise mode too. */
    for (int k = 0; k < 2; k++) {
        precise_config = k;
        cop2_n = 0;
        emit_word(LWC2(1, 0, 4));
        emit_word(SWC2(1, 4, 4));
        stop_cycle = 400;
        assert(run_gte(set_precise, 0) == 0 && cop2_mem_calls == 0 && exec_calls >= 1);
        assert(!k || Config.PreciseExceptions);
        rec.env.precise = precise_config = 0;
    }

    /* The scratchpad in its three mirrors, offsets ignoring the low bits;
       the expected words are checked in both runs. */
    {
        u32 want[256], jit[256];
        psxCP2Data cp2;

        gte_setup = gte_scratch;
        cop2_n = 0;
        emit_li(9, 0x1f800000);
        emit_li(10, 0x9f800000);
        emit_li(11, 0xbf800000);
        emit_word(LWC2(0, 0x10, 9));	/* word 4 */
        emit_word(LWC2(2, 0x14, 10));	/* word 5 */
        emit_word(LWC2(4, 0x1b, 11));	/* word 6 */
        emit_word(LWC2(6, 0x3fc, 9));	/* word 255 */
        emit_word(SWC2(0, 0x20, 10));	/* word 8 */
        emit_word(SWC2(2, 0x27, 11));	/* word 9 */
        emit_word(SWC2(4, 0x3fd, 9));	/* word 255 */
        emit_word(LWC2(24, 0x22, 9));	/* MAC0 = word 8 */
        stop_cycle = 400;
        /* The aligned KUSEG ones run in generated code. */
        assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 6 && exec_calls == 0);
        memcpy(jit, hw_regs, sizeof(jit));
        cp2 = psxRegs.CP2D;
        /* run_gte() added the end */
        gte_scratch_ref();
        gte_setup = NULL;
        for (u32 k = 0; k < 256; k++)
            want[k] = 0x5c000000 + k;
        want[8] = 0x5c000004;
        want[9] = 0x5c000005;
        want[255] = 0x5c000006;
        assert(!memcmp(scratch_ref, want, sizeof(want)));
        assert(!memcmp(jit, want, sizeof(want)));
        assert(cp2.r[0] == 0x5c000004 && cp2.r[2] == 0x5c000005);
        assert(cp2.r[4] == 0x5c000006 && cp2.r[6] == 0x5c0000ff);
        assert(cp2.r[24] == 0x5c000004);
        assert(!memcmp(&cp2, &psxRegs.CP2D, sizeof(cp2)));
    }

    /* SWC2 to DMA ICR stops the frame with a load pending: GPRs, CP2 and
       the slots as in the interpreter; BEFORE_SAVE then matches too. The
       generator treats the rt field as a GPR use, so the load to v1
       stays pending. */
    for (unsigned start = 0; start < 2; start++) {
        const u32 src[] = {LW(3, 0, 9), SWC2(3, 0, 4), ADDU(10, 3, 0),
            BEQ(0, 0, -1), 0};
        psxRegisters ref, saved;

        load_words(0x80010000, src, 5);
        ((u32 *)ram)[0x20000 / 4] = 0x1234;
        program_pc = 0x80010000 + 4 * start;
        stop_cycle = 100;
        dma_irq_test = 1;
        stop_after_dma_write = 1;
        for (int k = 0; k < 2; k++) {
            setup_program();
            psxRegs.CP0.n.SR = 0x40000000;
            psxInt.ApplyConfig();
            psxRegs.CP2D.r[3] = 0x00ff0004;
            psxRegs.GPR.r[8] = 0x11;
            psxRegs.GPR.r[9] = 0x80020000;
            if (start) {
                psxRegs.dloadSel = 1;
                psxRegs.dloadReg[1] = 8;
                psxRegs.dloadVal[1] = 0x3333;
                psxRegs.dloadReg[0] = 3;
                psxRegs.dloadVal[0] = 0x5678;
            }
            if (!k) {
                psxInt.Execute(&psxRegs);
                ref = psxRegs;
                psxInt.Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
                saved = psxRegs;
                psxInt.Shutdown();
                continue;
            }
            jit_setup();
            psxRegs.next_interupt = stop_cycle;
            cop2_mem_calls = exec_calls = 0;
            psxRec.Execute(&psxRegs);
        }
        dma_irq_test = 0;
        stop_after_dma_write = 0;
        assert(cop2_mem_calls == 1 && exec_calls == 0);
        assert(ref.stop && psxRegs.stop && psxRegs.pc == ref.pc && ref.pc == 0x80010008);
        assert(psxRegs.cycle == ref.cycle && psxRegs.subCycle == ref.subCycle);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
        assert(psxRegs.gteBusyCycle == ref.gteBusyCycle);
        for (unsigned a = 0; a < 2; a++) {
            unsigned r = ref.dloadSel ^ a, j = psxRegs.dloadSel ^ a;

            assert(psxRegs.dloadReg[j] == ref.dloadReg[r]);
            assert(!ref.dloadReg[r] || psxRegs.dloadVal[j] == ref.dloadVal[r]);
        }
        psxRec.Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
        assert(!memcmp(&psxRegs.GPR, &saved.GPR, sizeof(saved.GPR)));
        assert(psxRegs.pc == saved.pc && psxRegs.cycle == saved.cycle);
        jit_free();
        psxInt.Shutdown();
    }

    /* Step blocks with loads pending, against one interpreter
       instruction, with and without a stall; the base is the pending
       register in some. */
    {
        static const u32 ones[][2] = {
            {LWC2(1, 0, 4), 0}, {LWC2(2, 0, 8), 0}, {SWC2(14, 0x10, 8), 0},
            {BEQ(8, 9, 2), LWC2(3, 4, 4)}, {BNE(0, 8, 2), SWC2(3, 0x14, 4)},
            {JR(10), SWC2(14, 0x18, 8)},
        };

        for (unsigned o = 0; o < sizeof(ones) / sizeof(*ones); o++)
        for (unsigned stall = 0; stall < 2; stall++)
        for (en_layout = 0; en_layout < 3; en_layout++)
        for (en_sel = 0; en_sel < 2; en_sel++) {
            psxRegisters ref;
            static u8 ram_ref[sizeof(ram)];

            en_reg[0] = 2;
            en_reg[1] = 8;
            for (int k = 0; k < 2; k++) {
                load_words(0x80010000, (const u32[]){ones[o][0], ones[o][1], 0, 0}, 4);
                load_words(0x80020000, data, 64);
                program_pc = 0x80010000;
                setup_program();
                en_prepare();
                psxRegs.CP2D.r[14] = 0x00200030;
                psxRegs.gteBusyCycle = psxRegs.cycle + (stall ? 20 : -1);
                if (!k) {
                    execIOne(&psxRegs);
                    ref = psxRegs;
                    memcpy(ram_ref, ram, sizeof(ram));
                    psxInt.Shutdown();
                    continue;
                }
                jit_setup();
                psxRegs.next_interupt = 0x40000000;
                rec.stats.steps = 0;
                cop2_mem_calls = 0;
                run_exit(&psxRegs, run_step(&psxRegs));
            }
            /* A stall takes the helper, and without one the SWC2 to
               t0 + 0x18 once t0 has the loaded 0x2222 (misaligned). */
            assert(rec.stats.steps == 1);
            assert(cop2_mem_calls == (stall || (o == 5 && psxRegs.GPR.r[8] == 0x2222)));
            assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
            assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
            assert(psxRegs.gteBusyCycle == ref.gteBusyCycle);
            assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
            assert(psxRegs.subCycle == ref.subCycle);
            assert(psxRegs.dloadSel == ref.dloadSel);
            assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
            assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
            assert(!memcmp(ram, ram_ref, sizeof(ram)));
            jit_free();
            psxInt.Shutdown();
        }
    }
}

/* SWL and SWR run in their helpers outside precise mode (stage E3): the
   writes of doSWL() and doSWR() with the old rt and base. */
#define SWR(rt, off, base)	(0xb8000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))

/* The writes of SWL (r = 0) or SWR (r = 1) at addr of value v: address,
   value and size of each, as the interpreter makes them */
static unsigned swlr_writes(int r, u32 addr, u32 v, u32 out[2][3])
{
    switch (r << 2 | (addr & 3)) {
    case 0: out[0][0] = addr; out[0][1] = v >> 24; out[0][2] = 1; return 1;
    case 1: out[0][0] = addr & ~3; out[0][1] = v >> 16; out[0][2] = 2; return 1;
    case 2:
        out[0][0] = addr & ~3; out[0][1] = (v >> 8) & 0xffff; out[0][2] = 2;
        out[1][0] = addr; out[1][1] = v >> 24; out[1][2] = 1;
        return 2;
    case 3: out[0][0] = addr & ~3; out[0][1] = v; out[0][2] = 4; return 1;
    case 4: out[0][0] = addr; out[0][1] = v; out[0][2] = 4; return 1;
    case 5:
        out[0][0] = addr; out[0][1] = v & 0xff; out[0][2] = 1;
        out[1][0] = addr + 1; out[1][1] = (v >> 8) & 0xffff; out[1][2] = 2;
        return 2;
    case 6: out[0][0] = addr; out[0][1] = v & 0xffff; out[0][2] = 2; return 1;
    }
    out[0][0] = addr; out[0][1] = v & 0xff; out[0][2] = 1;
    return 1;
}

/* SWL at addr with rt v, then SWR, from t1 at t2 + off */
static void check_swlr(void)
{
    const u32 v = 0x11223344;
    u32 want[8], base;

    /* RAM: every offset; the bytes as the merge table has them */
    for (int stalls = 0; stalls < 2; stalls++) {
        disable_stalls = stalls;
        cop2_n = 0;
        emit_li(9, v);
        emit_li(10, 0x80020100);
        for (int r = 0; r < 2; r++)
            for (u32 o = 0; o < 4; o++)
                emit_word((r ? SWR(9, 0, 10) : SWL(9, 0, 10)) | (8 * (4 * r + o) + o));
        for (unsigned k = 0; k < 8; k++)
            want[k] = 0xa0a1a2a3;
        load_words(0x80020100, (const u32[]){0xa0a1a2a3, 0, 0xa0a1a2a3, 0,
            0xa0a1a2a3, 0, 0xa0a1a2a3, 0, 0xa0a1a2a3, 0, 0xa0a1a2a3, 0,
            0xa0a1a2a3, 0, 0xa0a1a2a3, 0}, 16);
        stop_cycle = 400;
        assert(run_gte(NULL, 0) == 0 && partial_calls == 8 && exec_calls == 0);
        for (int r = 0; r < 2; r++)
            for (u32 o = 0; o < 4; o++) {
                u8 m[4], *rb = (u8 *)&v;

                memcpy(m, &want[4 * r + o], 4);
                for (u32 j = 0; j < 4; j++) {
                    if (!r && j <= o)
                        m[j] = rb[3 - o + j];
                    if (r && j >= o)
                        m[j] = rb[j - o];
                }
                assert(!memcmp(ram + 0x20100 + 8 * (4 * r + o), m, 4));
            }
    }
    disable_stalls = 0;

    /* The scratchpad in its mirrors and I/O: the writes in order, with the
       cycle, equal in both runs and as the table has them */
    for (unsigned s = 0; s < 4; s++) {
        static const u32 bases[] = {0x1f800100, 0x9f800120, 0xbf800140, 0x1f801200};
        static u32 model[256];
        unsigned nw = 0;

        base = bases[s];
        gte_setup = gte_scratch;
        cop2_n = 0;
        emit_li(9, v);
        emit_li(10, base);
        for (int r = 0; r < 2; r++)
            for (u32 o = 0; o < 4; o++)
                emit_word((r ? SWR(9, 0, 10) : SWL(9, 0, 10)) | (8 * (4 * r + o) + o));
        /* One more in a delay slot: SWL at 0x41 */
        emit_word(BEQ(0, 0, 1));
        emit_word(SWL(9, 0x41, 10));
        emit_word(0);
        stop_cycle = 400;
        assert(run_gte_io(0) == 0 && partial_calls == 9 && exec_calls == 0);
        gte_setup = NULL;
        for (u32 k = 0; k < 256; k++)
            model[k] = 0x5c000000 + k;
        /* In program order: SWL offsets 0-3, SWR offsets 0-3, the slot SWL */
        for (u32 e = 0; e < 9; e++) {
            int r = e >= 4 && e < 8;
            u32 w[2][3], a = base + (e < 8 ? 8 * e + (e & 3) : 0x41);
            unsigned n = swlr_writes(r, a, v, w);

            for (unsigned k = 0; k < n; k++, nw++) {
                assert(io_log[nw].addr == w[k][0] && io_log[nw].value == w[k][1]);
                assert(io_log[nw].write == w[k][2]);
                if (s < 3)
                    memcpy((u8 *)model + (w[k][0] & (0x400 - w[k][2])), &w[k][1], w[k][2]);
            }
        }
        assert(io_n == nw);
        if (s < 3)
            assert(!memcmp(hw_regs, model, sizeof(model)));
    }

    /* A first write that stops the frame at DMA ICR: the second still
       runs. SWL offset 2 and SWR offset 1. */
    for (int r = 0; r < 2; r++) {
        dma_irq_test = 1;
        stop_after_dma_write = 1;
        cop2_n = 0;
        emit_word(BEQ(0, 0, 1));	/* a branch test before the stop */
        emit_word(0);
        emit_word(0);
        emit_li(9, v);
        emit_word(r ? SWR(9, 1, 4) : SWL(9, 2, 4));	/* a0 = DMA ICR */
        emit_word(ADDIU(14, 14, 1));
        stop_cycle = 400;
        assert(run_gte_io(0) == 0 && partial_calls == 1 && psxRegs.stop);
        assert(io_n == 2 && psxRegs.GPR.r[14] == 0);
        dma_irq_test = stop_after_dma_write = 0;
    }

    /* A slot SWL offset 2 after a conditional branch, and a slot SWR offset
       1 after JR to a compiled target, stop the frame after a branch test
       has set a future deadline: both writes run, the target does not. */
    for (int jr = 0; jr < 2; jr++) {
        dma_irq_test = 1;
        stop_after_dma_write = 1;
        cop2_n = 0;
        emit_li(25, IO_EVENT);
        emit_word(ADDIU(24, 0, 5));
        emit_word(SW(24, 0, 25));	/* event in 5 cycles */
        emit_word(ADDIU(13, 0, 3));
        emit_word(ADDIU(13, 13, -1));	/* 5: loop */
        emit_word(BNE(13, 0, -2));
        emit_word(0);
        emit_li(10, 0x80010000 + 4 * 12);
        emit_word(jr ? JR(10) : BNE(10, 0, 1));	/* to 12 */
        emit_word(jr ? SWR(9, 1, 4) : SWL(9, 2, 4));	/* a0 = DMA ICR */
        emit_word(ADDIU(14, 14, 1));	/* 12 */
        stop_cycle = 400;
        assert(run_gte_io_before(jr ? gte_compile_12 : NULL) == 0 && partial_calls == 1);
        assert(psxRegs.stop && psxRegs.pc == 0x80010030 && psxRegs.GPR.r[14] == 0);
        {
            unsigned icr = 0;

            for (unsigned k = 0; k < io_n; k++)
                icr += io_log[k].write && (io_log[k].addr & ~3) == 0x1f8010f4;
            assert(icr == 2);
        }
        dma_irq_test = stop_after_dma_write = 0;
    }

    /* A first write that adds cycles (16-bit for SWL offset 2, 8-bit for
       SWR offset 1): the second write sees them, as in the interpreter;
       the instruction's own cycle is added once. */
    for (int r = 0; r < 2; r++) {
        cop2_n = 0;
        emit_li(9, v);
        emit_li(10, IO_BUMP_SMALL);
        emit_word(ADDIU(11, 11, 1));
        emit_word(r ? SWR(9, 1, 10) : SWL(9, 2, 10));
        emit_word(ADDIU(11, 11, 1));
        stop_cycle = 400;
        assert(run_gte_io(0) == 0 && partial_calls == 1 && io_n == 2);
        assert(io_log[1].cycle == io_log[0].cycle + 7);
    }

    /* A first write that changes code ahead: the second still runs and
       the merged word runs. 0x25000000 becomes addiu t6, t6, 100. */
    cop2_n = 0;
    emit_li(9, 0xce006400);
    emit_li(10, 0x80010000 + 4 * 7);
    emit_word(SWL(9, 2, 10));
    emit_word(0);
    emit_word(0);
    emit_word(0x25000000);	/* word 7 */
    emit_word(SW(14, 0, 4));
    stop_cycle = 400;
    assert(run_gte(NULL, 0) == 0 && partial_calls == 1 && exec_calls == 0);
    assert(psxRegs.GPR.r[14] == 100);

    /* Sources: rt zero, rt == rs, fixed and pool registers, and the old
       rt and base with loads pending */
    cop2_n = 0;
    emit_li(10, 0x80020200);
    emit_li(2, 0x55667788);	/* v0, fixed */
    emit_li(11, 0x99aabbcc);	/* t3, pool */
    emit_word(SWL(0, 1, 10));
    emit_word(SWR(10, 6, 10));
    emit_word(SWL(2, 9, 10));
    emit_word(SWR(2, 13, 10));
    emit_word(SWL(11, 18, 10));
    emit_word(SWR(11, 23, 10));
    emit_word(LW(11, 0, 4));	/* t3 = 0x1234 pending */
    emit_word(SWL(11, 26, 10));	/* the old t3 */
    emit_word(LW(10, 0, 4));	/* t2 pending */
    emit_word(SWR(11, 29, 10));	/* the old base */
    emit_word(SW(11, 0x40, 10));
    stop_cycle = 400;
    assert(run_gte(NULL, 0) == 0 && partial_calls == 8 && exec_calls == 0);

    /* Delay slots: taken and not taken branches, JAL, JR and JALR with
       rd == rs (the slot base is the link) */
    {
        const u32 src[] = {
            LUI(9, 0x8001), ORI(9, 9, 0x40), LUI(12, 0x8002), ORI(12, 12, 0x300),
            BEQ(0, 0, 1), SWL(9, 1, 12),	/* to 6 */
            BNE(0, 0, 1), SWR(9, 6, 12),
            JAL(0x80010038), SWL(9, 10, 12),
            JR(9), SWR(9, 15, 12),	/* to 16 */
            0, 0,
            JR(31), SWL(9, 19, 12),	/* 14: f */
            /* 16: jalr t2, t2 to 24; the slot base is the link */
            LUI(10, 0x8001), ORI(10, 10, 0x60),
            0x01405009, SWR(9, -0x51, 10),
            0, 0, 0, 0,
            BEQ(0, 0, -1), SWL(9, 23, 12),	/* 24 */
        };

        cop2_n = 0;
        for (unsigned k = 0; k < sizeof(src) / sizeof(*src); k++)
            emit_word(src[k]);
        stop_cycle = 2000;
        memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
        assert(run_gte(NULL, 0) == 0 && partial_calls >= 7 && exec_calls == 0);
        assert(rec.stats.reason[RV32REC_X_SLOT] == 0);
    }

    /* Precise mode keeps the requests. */
    for (int k = 0; k < 2; k++) {
        precise_config = k;
        cop2_n = 0;
        emit_word(SWL(3, 1, 4));
        emit_word(SWR(3, 6, 4));
        stop_cycle = 400;
        partial_calls = 0;
        assert(run_gte(set_precise, 0) == 0 && partial_calls == 0 && exec_calls >= 1);
        rec.env.precise = precise_config = 0;
    }

    /* Step blocks with loads pending, against one interpreter instruction;
       rt or the base is the pending register in some. */
    {
        static const u32 ones[][2] = {
            {SWL(2, 1, 4), 0}, {SWR(8, 2, 4), 0}, {SWL(2, 3, 8), 0},
            {BEQ(8, 9, 2), SWL(8, 3, 4)}, {BNE(0, 8, 2), SWR(2, 1, 4)},
            {JR(10), SWR(8, 1, 4)},
        };

        for (unsigned o = 0; o < sizeof(ones) / sizeof(*ones); o++)
        for (en_layout = 0; en_layout < 3; en_layout++)
        for (en_sel = 0; en_sel < 2; en_sel++) {
            psxRegisters ref;
            static u8 ram_ref[sizeof(ram)];

            en_reg[0] = 2;
            en_reg[1] = 8;
            for (int k = 0; k < 2; k++) {
                load_words(0x80010000, (const u32[]){ones[o][0], ones[o][1], 0, 0}, 4);
                program_pc = 0x80010000;
                setup_program();
                en_prepare();
                if (!k) {
                    execIOne(&psxRegs);
                    ref = psxRegs;
                    memcpy(ram_ref, ram, sizeof(ram));
                    psxInt.Shutdown();
                    continue;
                }
                jit_setup();
                psxRegs.next_interupt = 0x40000000;
                rec.stats.steps = 0;
                partial_calls = 0;
                run_exit(&psxRegs, run_step(&psxRegs));
            }
            assert(rec.stats.steps == 1 && partial_calls == 1);
            assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
            assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
            assert(psxRegs.subCycle == ref.subCycle);
            assert(psxRegs.dloadSel == ref.dloadSel);
            assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
            assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
            assert(!memcmp(ram, ram_ref, sizeof(ram)));
            jit_free();
            psxInt.Shutdown();
        }
    }
}

/* Loads written at once only before an instruction that cannot see them
   pending (stage F): a store that stops the frame at DMA ICR (a test
   hook) right after a load leaves the state of the interpreter, also
   after BEFORE_SAVE. */
#define SB(rt, off, base)	(0xa0000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define SH(rt, off, base)	(0xa4000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define LB(rt, off, base)	(0x80000000 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))

/* Runs src to the stop in both modes and compares, then after
   BEFORE_SAVE. Returns the request count of the JIT run. */
static unsigned early_stop(const u32 *src, unsigned n, u32 pc)
{
    psxRegisters ref, saved;
    static u8 ram_ref[sizeof(ram)];
    unsigned execs;

    load_words(0x80010000, src, n);
    ((u32 *)ram)[0x20000 / 4] = 0x1234;
    ((u32 *)ram)[0x20004 / 4] = 0x5678;
    program_pc = pc;
    stop_cycle = 200;
    dma_irq_test = 1;
    stop_after_dma_write = 1;
    for (int k = 0; k < 2; k++) {
        setup_program();
        psxRegs.CP0.n.SR = 0x40000000;
        psxInt.ApplyConfig();
        psxRegs.CP2D.r[0] = 0x00440055;
        psxRegs.CP2D.r[3] = 0x00660077;
        psxRegs.GPR.r[8] = 0x11;
        psxRegs.GPR.r[9] = 0x80020000;
        psxRegs.GPR.r[3] = 0x33;
        if (!k) {
            psxInt.Execute(&psxRegs);
            ref = psxRegs;
            memcpy(ram_ref, ram, sizeof(ram));
            psxInt.Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
            saved = psxRegs;
            psxInt.Shutdown();
            continue;
        }
        jit_setup();
        rec.env.cu2 = 1;
        psxRegs.next_interupt = stop_cycle;
        exec_calls = 0;
        psxRec.Execute(&psxRegs);
    }
    execs = exec_calls;
    dma_irq_test = 0;
    stop_after_dma_write = 0;
    assert(ref.stop && psxRegs.stop && psxRegs.pc == ref.pc);
    assert(psxRegs.cycle == ref.cycle && psxRegs.subCycle == ref.subCycle);
    assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
    assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
    for (unsigned a = 0; a < 2; a++) {
        unsigned r = ref.dloadSel ^ a, j = psxRegs.dloadSel ^ a;

        assert(psxRegs.dloadReg[j] == ref.dloadReg[r]);
        assert(!ref.dloadReg[r] || psxRegs.dloadVal[j] == ref.dloadVal[r]);
    }
    assert(!memcmp(ram, ram_ref, sizeof(ram)));
    psxRec.Notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
    assert(!memcmp(&psxRegs.GPR, &saved.GPR, sizeof(saved.GPR)));
    assert(psxRegs.pc == saved.pc && psxRegs.cycle == saved.cycle);
    assert(psxRegs.subCycle == saved.subCycle);
    assert(!psxRegs.dloadReg[0] && !psxRegs.dloadReg[1]);
    jit_free();
    psxInt.Shutdown();
    return execs;
}

/* The words that the early write check reads are covered, whether the
   check passes or not: a later change to them drops the block. */
static u32 cov_pc, cov_old, cov_new, cov_covered;

static void cov_compile(void)
{
    u32 word, *w;

    assert(ram_word(cov_pc, &word));
    w = (u32 *)ram + word;
    cov_old = *w;
    *w = cov_new;
    assert(ram_word(0x80010000, &word) && compile(0x80010000, word));
    cov_covered = rec.covered_words;
    *w = cov_old;
    psxRec.Clear(cov_pc, 1);
    rec.stats.steps = 0;
    exec_calls = 0;
}

static void check_early_cover(void)
{
    /* b T; lw t0 in the slot; T: sw, or an addu that reads t0, then nop */
    for (int k = 0; k < 2; k++) {
        const u32 src[] = {BEQ(0, 0, 2), LW(8, 0, 4), 0, 0, ADDU(10, 8, 0),
            BEQ(0, 0, -1), 0};

        load_words(0x80010000, src, 7);
        cov_pc = 0x8001000c;
        cov_new = k ? ADDU(11, 8, 0) : SW(3, 0, 4);
        stop_cycle = 200;
        run_check(0x80010000, 0, cov_compile);
        assert(cov_covered == 4 && rec.stats.steps == 0);
    }
    /* b T; lw t0 in the slot; T: b with a slot mfc0, then nop */
    {
        const u32 src[] = {BEQ(0, 0, 2), LW(8, 0, 4), 0, BEQ(0, 0, 1), 0,
            0, ADDU(10, 8, 0), BEQ(0, 0, -1), 0};

        load_words(0x80010000, src, 9);
        cov_pc = 0x80010010;
        cov_new = 0x40096000;	/* mfc0 t1, SR */
        stop_cycle = 200;
        run_check(0x80010000, 0, cov_compile);
        assert(cov_covered == 5 && rec.stats.steps == 0);
    }
    /* lw t0; N reads t0 at a join, so the load is a request; then N is a
       nop and the load is translated. */
    {
        const u32 src[] = {LW(8, 0, 4), 0, ADDU(10, 8, 0), BEQ(0, 0, -1), 0,
            BEQ(0, 0, -5), 0};

        load_words(0x80010000, src, 7);
        cov_pc = 0x80010004;
        cov_new = ADDU(11, 8, 0);
        stop_cycle = 200;
        run_check(0x80010000, 0, cov_compile);
        assert(cov_covered == 2 && exec_calls == 0);
    }
}

/* L; N, a load that is a request for a join after it: L is still
   written at once, and only N runs in the interpreter. */
static void check_early_load_next(void)
{
    for (int k = 0; k < 2; k++) {
        /* lw t0; lw t1; addu t2, t1 (join at N + 1 or N + 2) */
        const u32 src[] = {LW(8, 0, 4), LW(9, 4, 4), ADDU(10, 9, 0),
            ADDU(11, 8, 9), BEQ(0, 0, -1), 0, BEQ(0, 0, k ? -4 : -5), 0};

        load_words(0x80010000, src, 8);
        stop_cycle = 200;
        exec_calls = 0;
        run_check(0x80010000, 0, NULL);
        assert(exec_calls == 1);
    }
}

/* A block that only makes a request runs it without entering (stage
   M1). Direct runs and generated exits together are the requests. */
static void direct_reset(void)
{
    memset(rec.stats.direct, 0, sizeof(rec.stats.direct));
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
    rec_execs = 0;
}

/* Runs src at pc against the interpreter; returns direct + generated
   requests of reason r, checked against the requests run. */
static unsigned direct_run(const u32 *src, unsigned n, u32 pc, int r, unsigned exc)
{
    load_words(pc & ~0x1fu, src, n);
    stop_cycle = 600;
    run_check(pc, exc, direct_reset);
    if (r == RV32REC_X_EXEC || r == RV32REC_X_COP0 || r == RV32REC_X_END)
        assert(rec.stats.direct[r] + rec.stats.reason[r] == rec_execs);
    return rec.stats.direct[r];
}

static void check_direct(void)
{
    /* mfc0 t1, SR at the loop start; an event due on the way */
    {
        const u32 src[] = {0x3c191f80, 0x37391108, 0x24180005, 0xaf380000,
            0x40096000, ADDIU(3, 3, 1), BEQ(0, 0, -3), 0};

        assert(direct_run(src, 8, 0x80010000, RV32REC_X_COP0, 0) >= 1);
        assert(event_hits == 1);
        /* The same at a KUSEG mirror pc */
        assert(direct_run(src, 8, 0x00010000, RV32REC_X_COP0, 0) >= 1);
    }
    /* An event due when a request exit leads to a block that only makes
       a request: no branch test runs there, as in the interpreter. */
    {
        /* The event is due at once; mtc0 zero, BPC leaves no load. */
        const u32 src[] = {0x3c191f80, 0x37391108, 0x24180000, 0xaf380000,
            0x40801800, 0x40801800, ADDIU(3, 3, 1), BEQ(0, 0, -3), 0};

        assert(direct_run(src, 9, 0x80010000, RV32REC_X_COP0, 0) >= 1);
        assert(event_hits == 1);
    }
    /* lw t0 whose next instruction reads it at a join: a request */
    {
        const u32 src[] = {LW(8, 0, 4), ADDU(9, 8, 0), ADDIU(3, 3, 1),
            BEQ(0, 0, -4), 0, BNE(0, 0, -5), 0};

        assert(direct_run(src, 7, 0x80010000, RV32REC_X_EXEC, 0) >= 1);
    }
    /* A branch whose slot is a request (mtc0 zero, BPC), JR with one,
       BREAK */
    {
        const u32 slot[] = {BEQ(0, 0, 1), 0x40801800, 0, ADDIU(3, 3, 1),
            BEQ(0, 0, -5), 0};
        const u32 jr[] = {LUI(31, 0x8001), ORI(31, 31, 0x10), BEQ(0, 0, 1), 0,
            JR(31), 0x40801800, BEQ(0, 0, -1), 0};
        const u32 brk[] = {0x0000000d, 0, 0x1000ffff, 0};

        assert(direct_run(slot, 6, 0x80010000, RV32REC_X_SLOT, 0) >= 1);
        assert(direct_run(jr, 8, 0x80010000, RV32REC_X_JR, 0) >= 1);
        load_words(0x80000080, (const u32[]){0x1000ffff, 0}, 2);
        any_exc_test = 1;
        assert(direct_run(brk, 4, 0x80010000, RV32REC_X_END, 1) == 1);
        any_exc_test = 0;
    }
    /* MTC0 toggles SR.CU2 at the loop start: every pass drops all code,
       the rebuilt block has its own first word. */
    {
        const u32 src[] = {0x400a6000, LUI(11, 0x4000), 0x014b5026, 0x408a6000,
            ADDIU(3, 3, 1), BEQ(0, 0, -5), 0};

        assert(direct_run(src, 7, 0x80010000, RV32REC_X_COP0, 0) >= 2);
        assert(psxRegs.GPR.r[3] >= 2);
    }
    /* The request word is replaced by a store ahead: the block is dropped
       and the new word runs translated. */
    {
        const u32 src[] = {LUI(11, 0x8001), ORI(11, 11, 0x10), LUI(12, 0x2463),
            ORI(12, 12, 0x0064),	/* addiu v1, 100 */
            0x40096000,	/* 0x80010010: mfc0, then addiu */
            SW(12, 0, 11), ADDIU(3, 3, 1), BEQ(0, 0, -4), 0};

        direct_run(src, 9, 0x80010000, RV32REC_X_COP0, 0);
        assert(psxRegs.GPR.r[3] >= 100);
    }
    /* An HLE op at the block start */
    {
        test_hle = hd_hle_op;
        prepare = prepare_hd;
        hd_load(0xec000001);
        stop_cycle = 300;
        run_check(0x80010008, 0, direct_reset);
        assert(rec.stats.direct[RV32REC_X_HLE] >= 1);
        prepare = NULL;
        test_hle = NULL;
    }
    /* compile() publishes the first word with the block: from the start
       of its space to the end of the code. */
    {
        u8 *start, *body;

        load_words(0x80010000, (const u32[]){0x40096000, 0}, 2);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        start = rec.code_ptr;
        body = compile(0x80010000, 0x10000 / 4);
        assert(body == start + BLOCK_FIRST + RV32REC_BODY);
        assert(block_first(body) == 2 * RV32REC_X_COP0);
        assert(pub_code == start && pub_size > BLOCK_FIRST + RV32REC_BODY);
        assert(pub_code + pub_size <= rec.code_ptr && rec.code_ptr - (pub_code + pub_size) < 4);
        jit_free();
        psxInt.Shutdown();
    }
    /* A linked J and a JR lookup hit reach a request-only block: its
       generated exit runs the request, as two interpreter steps. */
    for (int jr = 0; jr < 2; jr++) {
        const u32 pc = 0x80010000, target = 0x80010400;
        const u32 src[] = {jr ? JR(4) : 0x08004100, 0};	/* j target */
        psxRegisters ref;
        u8 *from;
        int ret;

        load_words(pc, src, 2);
        load_words(target, (const u32[]){0x40801800, 0}, 2);	/* mtc0 zero, BPC */
        program_pc = pc;
        stop_cycle = 10000;
        setup_program();
        psxRegs.GPR.r[4] = target;
        psxRegs.CP0.n.BPC = 0x12345678;
        execIOne(&psxRegs);
        execIOne(&psxRegs);
        ref = psxRegs;
        psxInt.Shutdown();
        setup_program();
        jit_setup();
        psxRegs.next_interupt = stop_cycle;
        psxRegs.GPR.r[4] = target;
        psxRegs.CP0.n.BPC = 0x12345678;
        assert(block_first(compile(target, (target & 0x1fffff) / 4)) == 2 * RV32REC_X_COP0);
        from = compile(pc, (pc & 0x1fffff) / 4);
        assert(from && !block_first(from));
        ret = run_code(&psxRegs, from);
        assert(ret == 2 * RV32REC_X_COP0 && psxRegs.pc == target);
        run_exit(&psxRegs, ret);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(!memcmp(&psxRegs.CP0, &ref.CP0, sizeof(ref.CP0)));
        assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
        assert(psxRegs.subCycle == ref.subCycle);
        jit_free();
        psxInt.Shutdown();
    }

    /* A failed publication of the request-only block: that pass runs in
       the interpreter (block_at() gives no code, so no first word is read);
       the next pass builds it again and runs it directly. */
    {
        const u32 src[] = {0x40096000, ADDIU(3, 3, 1), BEQ(0, 0, -3), 0};

        load_words(0x80010000, src, 4);
        publish_failed = 0;
        stop_cycle = 600;
        run_check(0x80010000, 0, fail_first);
        publish_left = 0;
        assert(publish_failed && rec.stats.direct[RV32REC_X_COP0] >= 1);
    }
}

static void check_early_load(void)
{
    /* Loads to t0: LW, LB, LWL, MFC2 */
    const u32 loads[] = {LW(8, 0, 9), LB(8, 1, 9), LWL(8, 2, 9), MFC2(8, 0)};
    /* Stores to a0 = DMA ICR not reading t0, and reading it */
    const u32 stores[][2] = {
        {SW(3, 0, 4), SW(8, 0, 4)}, {SB(3, 0, 4), SB(8, 0, 4)},
        {SH(3, 0, 4), SH(8, 0, 4)}, {SWC2(3, 0, 4), SWC2(8, 0, 4)},
        {SWL(3, 3, 4), SWL(8, 3, 4)}, {SWR(3, 0, 4), SWR(8, 0, 4)},
    };

    for (unsigned l = 0; l < 4; l++)
    for (unsigned s = 0; s < 6; s++)
    for (unsigned d = 0; d < 2; d++) {
        /* Body: load; store; addu t2, t0 */
        const u32 body[] = {loads[l], stores[s][d], ADDU(10, 8, 0),
            BEQ(0, 0, -1), 0};
        /* Delay slot load before the store at the target: always taken,
           the target not translated; conditional, translated */
        const u32 slot[] = {BEQ(0, 0, 2), loads[l], 0, stores[s][d],
            ADDU(10, 8, 0), BEQ(0, 0, -1), 0};
        const u32 cond[] = {BNE(9, 0, 2), loads[l], 0, stores[s][d],
            ADDU(10, 8, 0), BEQ(0, 0, -1), 0};

        early_stop(body, 5, 0x80010000);
        early_stop(slot, 7, 0x80010000);
        early_stop(cond, 7, 0x80010000);
    }

    /* The store is a join: the load runs in the interpreter. */
    {
        const u32 join[] = {LW(8, 0, 9), SW(3, 0, 4), ADDU(10, 8, 0),
            BEQ(0, 0, -1), 0, BEQ(0, 0, -5), 0};

        assert(early_stop(join, 7, 0x80010000) >= 1);
    }

    /* Safe next instructions keep the early write: no request. */
    {
        const u32 safe[] = {LW(8, 0, 9), ADDU(11, 3, 3), SW(3, 0, 4),
            ADDU(10, 8, 0), BEQ(0, 0, -1), 0};

        assert(early_stop(safe, 6, 0x80010000) == 0);
    }

    /* A store over code ahead after a load that it does not read: the
       DIRTY exit and the rebuilt code continue as the interpreter. */
    {
        const u32 dirty[] = {LUI(11, 0x8001), ORI(11, 11, 0x10), LW(8, 0, 4),
            SW(12, 0, 11), ADDIU(14, 14, 1), ADDU(10, 8, 0), BEQ(0, 0, -1), 0};

        load_words(0x80010000, dirty, 8);
        stop_cycle = 200;
        run_check(0x80010000, 0, NULL);
        assert(psxRegs.GPR.r[14] == 0 && psxRegs.GPR.r[10] == 0x1234);
    }
    check_early_cover();
    check_early_load_next();
}

#ifdef RV32REC_TEST_BIOS
/* psxBiosException(), hleExc0_2_2_syscall(), ReturnFromException() and
   their helpers from psxbios.c, extracted by test_rv32rec.py */
#include "resident-real-bios.inc"

/* The HLE ops of the SYSCALL path; rs_other runs the callback as well */
static u32 rs_other;

static void resident_hle(void)
{
    u32 op = psxRegs.code & 0x3ffffff;

    if (op == hleop_exception)
        psxBiosException();
    else if (op == hleop_exc0_2_2 || (rs_other && op == rs_other))
        hleExc0_2_2_syscall();
    else
        abort();
}

static u32 rs_sr = 0x401, rs_stat, rs_mask, rs_bios = ~0u, rs_rcnt;
/* The exception exit pointer (a jmp_buf address) and a pattern for the
   words there; the standard path returns before it reads them. */
static u32 rs_eexit = A_EEXIT_DEF, rs_jmp;
/* The root counter without its event: only branch tests see it */
static int rs_rcnt_hidden;
extern void (*test_rcnt)(void);

/* The root counter: due rs_rcnt cycles after the start, then every 700,
   also as event PSXINT_RCNT as psxRcntSet() keeps it; each update is
   logged in RAM. */
static void rs_rcnt_update(void)
{
    u32 *log = (u32 *)(ram + 0x41000);

    if (log[0] < 64) {
        log[1 + 2 * log[0]] = psxRegs.cycle;
        log[2 + 2 * log[0]] = psxRegs.pc;
        log[0]++;
    }
    psxRegs.psxNextsCounter = psxRegs.cycle;
    psxRegs.psxNextCounter = 700;
    set_event(PSXINT_RCNT, 700);
}

/* The standard chain and exception exit, as the HLE BIOS sets them up */
static void resident_prepare(void)
{
    Config.HLE = 1;
    psxRegs.CP0.n.SR = rs_sr;
    storeRam32(A_TT_ExCB, 0x7000);
    storeRam32(0x7000, 0x6da8);
    storeRam32(0x6da8, 0);
    storeRam32(0x6dac, 0);
    storeRam32(0x6db0, 0x1a00);
    storeRam32(A_EEXIT_PTR, rs_eexit);
    if (rs_jmp && (rs_eexit & 0x1fffffff) < 0x200000 - 64)
        for (unsigned k = 0; k < 16; k++)
            storeRam32((rs_eexit & 0x1fffff) + 4 * k, rs_jmp * (k + 1));
    storeRam32(A_EXC_SP, 0x80008000);
    psxHu32ref(0x1070) = SWAP32(rs_stat);
    psxHu32ref(0x1074) = SWAP32(rs_mask);
    psxRegs.biosBranchCheck = rs_bios;
    if (rs_rcnt) {
        psxRegs.psxNextsCounter = psxRegs.cycle;
        psxRegs.psxNextCounter = rs_rcnt;
        if (!rs_rcnt_hidden)
            set_event(PSXINT_RCNT, rs_rcnt);
    }
    /* Nonzero GPRs the program does not set, HI/LO and a load selector
       that the path changes */
    for (unsigned i = 1; i < 34; i++)
        if (i != 8 && i != 9 && i != 17 && i != 31)
            psxRegs.GPR.r[i] = 0x10203040u + 0x01010101u * i;
    psxRegs.dloadSel = 0;
}

/* At the first branch test at or after rs_at_cycle: rs_hook_fn */
static u32 rs_at_cycle;
static int rs_done;
static void (*rs_hook_fn)(void);

static void rs_hook(psxRegisters *regs)
{
    if (rs_hook_fn && !rs_done && (s32)(regs->cycle - rs_at_cycle) >= 0) {
        rs_done = 1;
        rs_hook_fn();
    }
}

static int rs_rec_only, rs_warm;
static const u32 *rs_prog;
static unsigned rs_count;

static void rs_load(void)
{
    memset(ram, 0, sizeof(ram));
    memset(loaded, 0, sizeof(loaded));
    sc_pcb = 0x7100;
    sc_tcb = 0x7200;
    load_syscall_bios();
    load_words(0x1a00, (const u32[]){0xec000000 | hleop_exc0_2_2}, 1);
    load_words(0x80010000, rs_prog, rs_count);
    /* A TCB with old contents */
    for (unsigned k = 0; k < 48; k++) {
        u32 w = 0x76543210u ^ k;

        memcpy(ram + (sc_tcb & 0x1fffff) + 4 * k, &w, 4);
    }
}

/* The state after a run: 0 interpreter, 1 translated, 2 with the
   resident routine */
static psxRegisters rs_regs[3];
static u8 rs_ram[3][sizeof(ram)];
static u32 rs_trace[3][64][3];
static unsigned rs_ntrace[3], rs_syscalls[3], rs_vectors[3];

static void rs_run(int mode)
{
    rs_load();
    program_pc = 0x80010000;
    syscall_test = 1;
    any_exc_test = 1;
    test_hle = resident_hle;
    test_rcnt = rs_rcnt_update;
    prepare = resident_prepare;
    branch_hook = rs_hook;
    rs_done = 0;
    setup_program();
    rec_syscalls = 0;
    if (!mode) {
        psxCpu = &psxInt;
        psxInt.Execute(&psxRegs);
        psxCpu = &psxRec;
    } else {
        resident_test = mode == 2;
        jit_setup();
        /* flush_all() set the deadline to now; the frame stop or an
           earlier root counter event */
        psxRegs.next_interupt = stop_cycle;
        if (rs_rcnt && !rs_rcnt_hidden
            && (s32)(psxRegs.event_cycles[PSXINT_RCNT] - stop_cycle) < 0)
            psxRegs.next_interupt = psxRegs.event_cycles[PSXINT_RCNT];
        /* The callback block warm, so that the first SYSCALL can take the
           routine */
        if (rs_warm) {
            u32 word;

            assert(ram_word(0x1a00, &word) && compile(0x1a00, word));
        }
        rec_execute(&psxRegs);
        resident_test = 0;
    }
    rs_regs[mode] = psxRegs;
    memcpy(rs_ram[mode], ram, sizeof(ram));
    memcpy(rs_trace[mode], ev_trace, sizeof(ev_trace));
    rs_ntrace[mode] = ev_n;
    rs_syscalls[mode] = rec_syscalls;
    rs_vectors[mode] = rec.stats.vectors;
    branch_hook = NULL;
    prepare = NULL;
    test_hle = NULL;
    test_rcnt = NULL;
    syscall_test = any_exc_test = 0;
    psxInt.Shutdown();
    if (mode)
        jit_free();
}

/* Guest state equal between runs a and b; next_interupt and branchSeen
   only when both are translated */
static void rs_same(int a, int b)
{
    const psxRegisters *x = &rs_regs[a], *y = &rs_regs[b];

    assert(!memcmp(&x->GPR, &y->GPR, sizeof(x->GPR)));
    assert(!memcmp(&x->CP0, &y->CP0, sizeof(x->CP0)));
    assert(x->pc == y->pc && x->code == y->code);
    assert(x->cycle == y->cycle && x->subCycle == y->subCycle);
    assert(x->interrupt == y->interrupt);
    assert(!memcmp(x->event_cycles, y->event_cycles, sizeof(x->event_cycles)));
    assert(x->stop == y->stop);
    assert(x->dloadSel == y->dloadSel);
    assert(!memcmp(x->dloadReg, y->dloadReg, sizeof(x->dloadReg)));
    assert(!memcmp(x->dloadVal, y->dloadVal, sizeof(x->dloadVal)));
    assert(x->cpuInRecursion == y->cpuInRecursion && x->branching == y->branching);
    assert(!memcmp(rs_ram[a], rs_ram[b], sizeof(ram)));
    assert(rs_ntrace[a] == rs_ntrace[b]
        && !memcmp(rs_trace[a], rs_trace[b], rs_ntrace[a] * sizeof(rs_trace[a][0])));
    /* The interpreter keeps these differently, as run_check() allows. */
    if (a && b)
        assert(x->next_interupt == y->next_interupt && x->branchSeen == y->branchSeen);
}

/* Runs prog in the interpreter, translated, and with the resident routine;
   returns the SYSCALLs that the routine ran. */
static unsigned rs_compare(const u32 *prog, unsigned count)
{
    rs_prog = prog;
    rs_count = count;
    for (int mode = 0; mode < 3; mode++)
        rs_run(mode);
    /* Only translated runs: the interpreter has no cached code, and keeps
       dloadSel differently when the frame stops at the exception. */
    if (!rs_rec_only)
        rs_same(0, 1);
    rs_same(1, 2);
    assert(rs_syscalls[2] <= rs_syscalls[1] && rs_syscalls[0] == 0);
    return rs_syscalls[1] - rs_syscalls[2];
}

/* Main at 0x80010000: t0 = IO_EVENT; sw delay; then jal EnterCritical and
   ExitCritical stubs in a loop, counting in s1. Stubs: li a0, A; syscall;
   jr ra; nop, at 0x100 and 0x120. With first, the jal goes to the syscall
   and sets a0 in its slot: the SYSCALL starts a block. */
static unsigned rs_main(u32 *prog, u32 delay, int first)
{
    const u32 enter = 0x80010100, leave = 0x80010120;

    memset(prog, 0, 0x140);
    prog[0] = 0x3c081f80;
    prog[1] = 0x35081108;
    prog[2] = 0x24090000 | delay;
    prog[3] = 0xad090000;
    prog[4] = 0x0c000000 | ((enter + 4 * first) & 0x0fffffff) >> 2;
    prog[5] = first ? 0x24040001 : 0;
    prog[6] = 0x0c000000 | ((leave + 4 * first) & 0x0fffffff) >> 2;
    prog[7] = first ? 0x24040002 : 0;
    prog[8] = 0x26310001;
    prog[9] = 0x1000fffa;	/* b 4 */
    prog[10] = 0;
    for (int k = 0; k < 2; k++) {
        u32 *st = prog + (k ? leave : enter) % 0x1000 / 4;

        st[0] = 0x24040001 + k;
        st[1] = 0x0000000c;
        st[2] = 0x03e00008;
        st[3] = 0;
    }
    return 0x140 / 4;
}

static void rs_clear_stub(void)
{
    psxRec.Clear(0x80010104, 1);
}

static void rs_clear_callback(void)
{
    psxRec.Clear(0x1a00, 1);
}

static void rs_flush(void)
{
    flush_all();
}

/* The callback word changed without Clear: the cached HLE block stays. */
static void rs_stale_callback(void)
{
    storeRam32(0x1a00, 0xec000000 | rs_other);
}

/* The callback block built from jr ra; nop, then the HLE word restored
   without Clear: the cached block is native code. */
static void rs_native_callback(void)
{
    u32 word;

    if (!rec.enabled)
        return;
    psxRec.Clear(0x1a00, 2);
    storeRam32(0x1a00, 0x03e00008);
    storeRam32(0x1a04, 0);
    assert(ram_word(0x1a00, &word) && compile(0x1a00, word));
    storeRam32(0x1a00, 0xec000000 | hleop_exc0_2_2);
}

static void rs_stale_syscall(void)
{
    storeRam32(0x10104, 0x24040003);
}

static void check_resident(void)
{
    static u32 prog[0x140 / 4];
    unsigned n;

    stop_cycle = 6000;
    /* Events from just after the start to beyond the frame, with the
       SYSCALL first in its block or after li a0 */
    for (int first = 0; first < 2; first++) {
        unsigned hits = 0;

        for (u32 d = 1; d < 3000; d += d < 200 ? 7 : 97) {
            n = rs_main(prog, d, first);
            hits += rs_compare(prog, n);
        }
        assert(hits > 0);
    }
    /* Cycle multipliers */
    n = rs_main(prog, 2999, 0);
    static const int mults[] = {CYCLE_MULT_DEFAULT, 133, 250};
    for (unsigned m = 0; m < 3; m++) {
        cycle_mult = mults[m];
        assert(rs_compare(prog, n) > 0);
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
    /* IRQ requested and masked: not pending. Then pending with IRQs
       disabled: EnterCritical runs the BIOS path; ExitCritical's return
       takes the IRQ. */
    rs_stat = 8;
    assert(rs_compare(prog, n) > 0);
    rs_mask = 8;
    rs_sr = 0x400;
    assert(rs_compare(prog, n) == 0 && rs_syscalls[1] > 0);
    rs_sr = 0x401;
    rs_stat = rs_mask = 0;
    /* IRQs disabled at the start */
    rs_sr = 0x400;
    assert(rs_compare(prog, n) > 0);
    rs_sr = 0x401;
    /* SMC of the stub's SYSCALL word, a callback block dropped (rebuilt
       by the dispatcher), a full flush, a stale callback word */
    rs_at_cycle = 2500;
    rs_hook_fn = rs_clear_stub;
    assert(rs_compare(prog, n) > 0);
    rs_hook_fn = rs_clear_callback;
    assert(rs_compare(prog, n) > 0);
    rs_hook_fn = rs_flush;
    assert(rs_compare(prog, n) > 0);
    rs_other = hleop_exc0_1_1;
    rs_hook_fn = rs_stale_callback;
    rs_compare(prog, n);
    rs_rec_only = 1;
    for (u32 stop = 2500; stop < 4600; stop += 31) {
        stop_cycle = stop;
        rs_compare(prog, n);
    }
    rs_rec_only = 0;
    stop_cycle = 6000;
    rs_other = 0;
    /* The SYSCALL word changed without Clear to li a0, 3: the block keeps
       its SYSCALL exit and the dispatcher runs the live word. */
    rs_hook_fn = rs_stale_syscall;
    rs_compare(prog, n);
    rs_hook_fn = rs_native_callback;
    rs_rec_only = 1;
    rs_compare(prog, n);
    rs_rec_only = 0;
    rs_hook_fn = NULL;
    /* The state right after each path: the frame stops at the first branch
       test after it */
    rs_rec_only = 1;
    for (u32 stop = 1100; stop < 3000; stop += 23) {
        stop_cycle = stop;
        rs_compare(prog, n);
    }
    rs_rec_only = 0;
    stop_cycle = 6000;
    /* The vsync check at the SYSCALL, after it, at the callback, in the
       vector and in the handler */
    {
        static const u32 checks[] = {0x80010104, 0x80010108, 0x1a00, 0x80000084, 0xd00};

        for (unsigned c = 0; c < sizeof(checks) / sizeof(*checks); c++) {
            rs_bios = checks[c];
            rs_compare(prog, n);
        }
        rs_bios = ~0u;
    }
    /* A custom exception exit: the standard path returns from the
       callback's ReturnFromException before psxBiosException reads it
       (longjmp_load() aborts if reached). The value seen on the board,
       other jmp_buf contents, and values outside RAM. */
    {
        static const u32 exits[][2] = {
            {0x800a78ac, 0}, {0x800a78ac, 0x11111111}, {0x800a78ac, 0x9abcdef1},
            {0x6cf8, 0x22222222}, {0, 0}, {0x1fc00000, 0}, {0xdeadbeef, 0},
        };

        for (unsigned k = 0; k < sizeof(exits) / sizeof(exits[0]); k++) {
            rs_eexit = exits[k][0];
            rs_jmp = exits[k][1];
            assert(rs_compare(prog, n) > 0);
            rs_rec_only = 1;
            for (u32 stop = 1100; stop < 2000; stop += 53) {
                stop_cycle = stop;
                rs_compare(prog, n);
            }
            rs_rec_only = 0;
            stop_cycle = 6000;
        }
        rs_eexit = A_EEXIT_DEF;
        rs_jmp = 0;
    }
    /* The root counter due before, during and after paths; also without
       its event, seen only by branch tests (translated runs only: the
       JIT schedules from events) */
    for (int hidden = 0; hidden < 2; hidden++) {
        rs_rcnt_hidden = rs_rec_only = hidden;
        for (u32 c = 1; c < 1400; c += c < 300 ? 3 : 41) {
            rs_rcnt = c;
            rs_compare(prog, n);
        }
    }
    rs_rcnt = 0;
    rs_rcnt_hidden = rs_rec_only = 0;
    /* A warm callback: the routine can run first, with the state from the
       start (load selector 0); right after each path */
    rs_warm = rs_rec_only = 1;
    for (int first = 0; first < 2; first++) {
        n = rs_main(prog, 2999, first);
        for (u32 stop = 1000; stop < 1600; stop += 13) {
            stop_cycle = stop;
            rs_compare(prog, n);
        }
    }
    stop_cycle = 6000;
    rs_warm = rs_rec_only = 0;
}

/* The routine is built once after the stub; flushes keep it. */
static void check_resident_layout(void)
{
    static u8 copy[4096];
    u8 *routine, *start;
    size_t size;

    program_pc = 0x80010000;
    setup_program();
    resident_test = 1;
    jit_setup();
    resident_test = 0;
    routine = code_buf + (rec.env.resident - CODE_ADDR);
    start = rec.code_start;
    size = start - routine;
    assert(routine > code_buf && size > 0 && size <= sizeof(copy) && !(size & 3));
    memcpy(copy, routine, size);
    printf("resident routine: %u bytes, %u instructions\n", (unsigned)size,
        (unsigned)size / 4);
    flush_all();
    assert(rec.code_start == start && rec.code_ptr == start);
    assert(code_buf + (rec.env.resident - CODE_ADDR) == routine);
    assert(!memcmp(copy, routine, size));
    /* A block starting with the SYSCALL is entered (first 0) and its word is
       translated; without the routine it only makes the request. */
    {
        static u32 prog[0x140 / 4];
        u32 word = 0x10104 / 4;
        static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
        unsigned words, covered, nexits;
        int first;
        u8 *body;

        rs_prog = prog;
        rs_count = rs_main(prog, 1, 1);
        rs_load();
        body = compile(0x80010104, word);
        assert(body && !block_first(body));
        assert(rv32rec_translate(rec.code_ptr, rec.code_end - rec.code_ptr, &rec.env,
            0x80010104, (u32 *)ram + word, 2, &words, &covered, exits, &nexits, &first));
        assert(!first && words == 1 && covered >= 1);
        rec.env.resident = 0;
        flush_all();
        body = compile(0x80010104, word);
        assert(body && block_first(body) == RV32REC_X_SYSCALL << 1);
    }
    jit_free();
    psxInt.Shutdown();
}
#endif

/* gteBusyCycle - cycle set by lz_setup() when lz_busy_set, and the
   starting subCycle */
static u32 lz_busy, lz_sub;
static int lz_busy_set;

static void lz_setup(void)
{
    if (lz_busy_set)
        psxRegs.gteBusyCycle = psxRegs.cycle + lz_busy;
    psxRegs.subCycle = lz_sub;
    psxRegs.CP2D.r[30] = 0x00012345;
    psxRegs.CP2D.r[31] = 15;
}

/* LZCR for LZCS v: leading bits equal to the sign bit, 32 for 0 and -1 */
static u32 lz_ref(u32 v)
{
    u32 x = v ^ (u32)((s32)v >> 31);

    return x ? (u32)__builtin_clz(x) : 32;
}

/* Counts the helper calls and GPR loads of the translated run. */
static void lz_count(void)
{
    cop2_calls = 0;
    memset(gpr_reg_loads, 0, sizeof(gpr_reg_loads));
}

/* MFC2 and CFC2 at the last word of a 128-word block run in the
   interpreter: their delay slot is in the next block. */
static unsigned lz_cut_loads(void)
{
    unsigned n = 0;

    for (unsigned w = 127; w < cop2_n; w += 128)
        if ((cop2_src[w] & 0xffa00000) == 0x48000000)
            n++;
    return n;
}

/* MTC2 to LZCS and MFC2 from LZCR run in generated code; a GTE stall
   (gteBusyCycle - cycle <= 44 at the transfer) runs their helper. */
static void check_cop2_lz(void)
{
    static const u32 edge[] = {
        0, ~0u, 1, 2, ~1u, 0x7fffffff, 0x80000000, 0x40000000, 0xbfffffff,
        0x0000ffff, 0xffff0000, 0x00008000, 0xffff7fff, 0x00010000,
    };
    static const int mults[] = {100, 133, 175};
    const unsigned ne = sizeof(edge) / sizeof(*edge), nv = ne + 40;
    u32 seed = 0x2545f491;

    gte_setup = lz_setup;
    gte_busy = 0;

    /* LZCR from edge and random LZCS values; no transfer calls its
       helper. No stall: each transfer follows the last one. */
    for (int off = 0; off < 2; off++) {
        disable_stalls = off;
        lz_busy_set = 0;
        cop2_n = 0;
        for (unsigned i = 0; i < nv; i++) {
            u32 v = i < ne ? edge[i] : (seed = seed * 1664525 + 1013904223);

            emit_li(8, v);
            emit_word(MTC2(8, 30));
            emit_word(MFC2(9, 31));
            emit_word(0);
            emit_word(SW(9, 4 * i, 4));
            emit_word(MFC2(10, 30));
            emit_word(0);
            emit_word(SW(10, 0x200 + 4 * i, 4));
        }
        assert(run_gte(lz_count, 0) == 0);
        assert(cop2_calls == 0 && exec_calls == lz_cut_loads());
        seed = 0x2545f491;
        for (unsigned i = 0; i < nv; i++) {
            u32 v = i < ne ? edge[i] : (seed = seed * 1664525 + 1013904223), lz, cs;

            memcpy(&lz, ram + 0x20000 + 4 * i, 4);
            memcpy(&cs, ram + 0x20200 + 4 * i, 4);
            assert(lz == lz_ref(v) && cs == v);
        }
        seed = 0x2545f491;
    }

    /* The stall as the first GTE op, for MTC2 t0, MFC2 t1, MTC2 zero and
       MFC2 zero: busy - cycle at the transfer from -3 to 48, 0x80000000 and
       busy one cycle behind the start; integer and fractional steps;
       subCycle 0 and 0xffff; the cycle count wraps; 1 to 120 instructions
       before the transfer is counted. Exactly 0 <= busy - cycle <= 44
       runs the helper; rt = 0 keeps the check and the busy store. */
    {
        static const struct { int mult; u32 base, sub; unsigned pad; } runs[] = {
            {100, 0, 0, 0}, {133, 0, 0xffff, 0}, {175, 0, 0, 0},
            {175, 0xfffffff8, 0xffff, 0}, {100, 0xfffffff8, 0, 1},
            {133, 0xfffffff8, 0xffff, 17}, {175, 0, 0xffff, 17},
            {175, 0xfffffff8, 0, 17}, {175, 0, 0, 117},
            {133, 0xfffffff8, 0xffff, 117}, {100, 0, 0xffff, 117},
        };
        static const u32 xfer[] = {MTC2(8, 30), MFC2(9, 31), MTC2(0, 30), MFC2(0, 31)};

        for (int off = 0; off < 2; off++)
        for (unsigned t = 0; t < 4; t++)
        for (unsigned c = 0; c < sizeof(runs) / sizeof(*runs); c++) {
            u32 n = (t ? 0 : 2) + runs[c].pad + 1, step = 0x10000 * runs[c].mult / 100;
            u32 d = (u32)((runs[c].sub + (u64)n * step) >> 16);
            unsigned slow = 0;

            for (u32 b = 0; b < 54; b++) {
                /* busy - cycle at the transfer */
                u32 left = b < 52 ? b - 3 : b == 52 ? 0x80000000 : ~d;

                if (off && left != 0 && left != 44 && left != 45 && left != ~d)
                    continue;
                disable_stalls = off;
                cycle_mult = runs[c].mult;
                wrap_base = runs[c].base;
                stop_cycle = wrap_base + 1000;
                lz_busy_set = 1;
                lz_busy = d + left;
                lz_sub = runs[c].sub;
                cop2_n = 0;
                if (!t)
                    emit_li(8, 0x00f0f0f0);
                for (unsigned k = 0; k < runs[c].pad; k++)
                    emit_word(ADDIU(3, 3, 1));
                emit_word(xfer[t]);
                emit_word(0);
                emit_word(SW(9, 0, 4));
                assert(run_gte(lz_count, 0) == 0 && exec_calls == 0);
                assert(cop2_calls == (!off && left <= 44));
                slow += cop2_calls;
            }
            assert(slow == (off ? 0 : 45));
        }
    }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
    wrap_base = lz_sub = 0;

    /* rt = 0: LZCS 0 gives LZCR 32; MFC2 to zero writes no GPR. */
    lz_busy_set = 0;
    stop_cycle = 400;
    cop2_n = 0;
    emit_word(MTC2(0, 30));
    emit_word(MFC2(0, 31));
    emit_word(0);
    assert(run_gte(lz_count, 0) == 0 && cop2_calls == 0);
    assert(psxRegs.CP2D.r[30] == 0 && psxRegs.CP2D.r[31] == 32 && !psxRegs.GPR.r[0]);

    /* In a delay slot both run in generated code. */
    for (unsigned t = 0; t < 2; t++) {
        cop2_n = 0;
        emit_li(8, 0x00001234);
        emit_word(BEQ(0, 0, 1));
        emit_word(t ? MFC2(9, 31) : MTC2(8, 30));
        emit_word(0);
        emit_word(SW(9, 0, 4));
        assert(run_gte(lz_count, 0) == 0 && cop2_calls == 0 && exec_calls == 0);
    }

    /* A block of 127 native transfers, the first one stalling or not. */
    for (unsigned stall = 0; stall < 2; stall++) {
        u32 d = (u32)((u64)1 * (0x10000 * CYCLE_MULT_DEFAULT / 100) >> 16);

        stop_cycle = 2000;
        lz_busy_set = 1;
        lz_busy = stall ? d + 30 : d - 1;
        cop2_n = 0;
        for (unsigned k = 0; k < 127; k++)
            emit_word(k & 1 ? MFC2(9, 31) : MTC2(k & 2 ? 9 : 0, 30));
        assert(run_gte(lz_count, 0) == 0 && cop2_calls == stall);
    }
    lz_busy_set = 0;

    /* Cached registers: kept on the fast path, reloaded after the slow
       path. */
    for (unsigned stall = 0; stall < 2; stall++)
    for (unsigned t = 0; t < 2; t++) {
        /* The transfer is the 9th instruction: busy - cycle is 20 or 45. */
        u32 d = (u32)((u64)9 * (0x10000 * CYCLE_MULT_DEFAULT / 100) >> 16);

        stop_cycle = 400;
        lz_busy_set = 1;
        lz_busy = d + (stall ? 20 : 45);
        cop2_n = 0;
        for (unsigned r = 10; r < 15; r++)
            emit_word(ADDIU(r, 0, 3 * r));
        emit_li(8, 0x00345678);
        emit_word(ADDIU(5, 5, 1));
        emit_word(t ? MFC2(9, 31) : MTC2(8, 30));
        emit_word(0);
        for (unsigned r = 10; r < 15; r++)
            emit_word(ADDU(r, r, r));
        for (unsigned r = 9; r < 15; r++)
            emit_word(SW(r, 4 * r, 4));
        assert(run_gte(lz_count, 0) == 0 && cop2_calls == stall);
        for (unsigned r = 10; r < 15; r++)
            assert(gpr_reg_loads[r] == stall);
    }

    /* A pending load, then MTC2 of its register: the old value without a
       nop in between. */
    for (unsigned late = 0; late < 2; late++) {
        lz_busy_set = 0;
        stop_cycle = 400;
        cop2_n = 0;
        emit_li(8, 1);
        emit_word(LW(8, 4, 4));		/* 0x80ff7f80 */
        if (late)
            emit_word(0);
        emit_word(MTC2(8, 30));
        emit_word(MFC2(9, 31));
        emit_word(0);
        emit_word(SW(9, 0x40, 4));
        assert(run_gte(lz_count, 0) == 0 && cop2_calls == 0);
        assert(psxRegs.CP2D.r[30] == (late ? 0x80ff7f80 : 1));
        assert(psxRegs.CP2D.r[31] == (late ? 1 : 31));
    }

    /* A stall that passes an event deadline: the slow path reloads the
       budget. */
    for (unsigned t = 0; t < 2; t++)
    for (unsigned m = 0; m < 3; m++)
    for (unsigned delay = 1; delay <= 24; delay += 3) {
        lz_busy_set = 0;
        cycle_mult = mults[m];
        stop_cycle = 2000;
        cop2_n = 0;
        emit_word(0x10000001);	/* b +1 */
        emit_word(0);
        emit_word(0);
        emit_li(9, IO_EVENT);
        emit_word(ADDIU(10, 0, delay));
        emit_word(SW(10, 0, 9));	/* event in delay cycles */
        emit_word(RTPS);
        emit_word(t ? MFC2(2, 31) : MTC2(8, 30));	/* stalls until RTPS ends */
        emit_word(0);
        emit_word(ADDIU(3, 3, 1));
        assert(run_gte(lz_count, 0) == 1 && cop2_calls == 1);
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
    gte_setup = NULL;
    lz_busy_set = 0;

    /* Room: one instruction's room holds a transfer with its slow path;
       MFC2 at the cut stays pending, as a load does. Step blocks fit. */
    {
        static const u32 one[][2] = {{MFC2(2, 31), 0}, {MTC2(8, 30), 0}};
        static u32 many[128];
        static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
        unsigned words, covered, nexits;
        size_t room, size;

        for (unsigned k = 0; k < 96; k++)
            many[k] = k % 3 == 0 ? MTC2(8, 30) : k % 3 == 1 ? MFC2(9, 31) : ADDU(10, 9, 8);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        rec.env.cu2 = 1;
        assert(rec.env.stalls && !rec.env.precise);
        room = RV32REC_BODY + RV32REC_INSN_ROOM;
        size = rv32rec_translate(rec.code_start, room, &rec.env, program_pc,
            one[0], 2, &words, &covered, exits, &nexits, NULL);
        assert(size && size <= room && words == 1 && covered == 2 && nexits == 0);
        size = rv32rec_translate(rec.code_start, room, &rec.env, program_pc,
            one[1], 2, &words, &covered, exits, &nexits, NULL);
        assert(size && size <= room && words >= 1);
        for (room = RV32REC_BODY + RV32REC_INSN_ROOM;
             room <= RV32REC_BODY + 6 * RV32REC_INSN_ROOM; room += 4) {
            size = rv32rec_translate(rec.code_start, room, &rec.env, program_pc,
                many, 96, &words, &covered, exits, &nexits, NULL);
            assert(size && size <= room && words >= 1);
        }
        /* 127 native transfers in one block: one slow path each */
        for (unsigned k = 0; k < 127; k++)
            many[k] = k & 1 ? MFC2(9, 31) : MTC2(9, 30);
        many[127] = ADDU(10, 9, 8);
        size = rv32rec_translate(rec.code_start, rec.code_end - rec.code_start, &rec.env,
            program_pc, many, 128, &words, &covered, exits, &nexits, NULL);
        assert(size && words == 128);
        for (unsigned k = 0; k < 2; k++) {
            size = rv32rec_translate_step(rec.code_start, 4 * RV32REC_INSN_ROOM, &rec.env,
                program_pc, one[k], 2, &words, &covered);
            assert(size && size <= 4 * RV32REC_INSN_ROOM);
        }
        jit_free();
        psxInt.Shutdown();
    }

    /* One step block against one interpreter instruction, entered with
       loads pending: slots, GPRs, CP2, busy time, pc and cycle match;
       the helper runs only for a stall. */
    {
        static const u32 ones[][2] = {
            {MTC2(8, 30), 0}, {MFC2(9, 31), 0}, {MFC2(8, 31), 0},
        };

        for (unsigned o = 0; o < sizeof(ones) / sizeof(*ones); o++)
        for (unsigned stall = 0; stall < 2; stall++)
        for (en_layout = 0; en_layout < 3; en_layout++)
        for (en_sel = 0; en_sel < 2; en_sel++) {
            psxRegisters ref;
            static u8 ram_ref[sizeof(ram)];

            en_reg[0] = 8;
            en_reg[1] = 2;
            lz_busy_set = 1;
            /* busy - cycle at the instruction: 10, or busy behind it */
            lz_busy = stall ? (u32)((0x10000 * CYCLE_MULT_DEFAULT / 100) >> 16) + 10 : ~0u;
            for (int run = 0; run < 2; run++) {
                load_words(0x80010000, (const u32[]){ones[o][0], ones[o][1], 0, 0}, 4);
                program_pc = 0x80010000;
                setup_program();
                en_prepare();
                psxRegs.CP0.n.SR = 0x40000000;
                psxInt.ApplyConfig();
                lz_setup();
                if (!run) {
                    execIOne(&psxRegs);
                    ref = psxRegs;
                    memcpy(ram_ref, ram, sizeof(ram));
                    psxInt.Shutdown();
                    continue;
                }
                jit_setup();
                rec.env.cu2 = 1;	/* as SR */
                psxRegs.next_interupt = 0x40000000;
                rec.stats.steps = 0;
                cop2_calls = 0;
                run_exit(&psxRegs, run_step(&psxRegs));
                assert(rec.stats.steps == 1 && cop2_calls == stall);
                assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
                assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
                assert(psxRegs.gteBusyCycle == ref.gteBusyCycle);
                assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
                assert(psxRegs.subCycle == ref.subCycle);
                assert(psxRegs.dloadSel == ref.dloadSel);
                assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
                assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
                assert(!memcmp(ram, ram_ref, sizeof(ram)));
                jit_free();
                psxInt.Shutdown();
            }
        }
        lz_busy_set = 0;
    }
}

/* COP2 transfers in generated code: edge values through every register,
   the MFC2 write-back of the 16-bit registers, the CTC2 sign extension,
   and the GTE stall at each distance for each kind of transfer. */
static void check_cop2_inline(void)
{
    static const u32 vals[] = {0x00008000, 0xffff7fff, 0x12348765, 0x80000001};
    static const struct { int mult; u32 base, sub; unsigned pad; } runs[] = {
        {100, 0, 0, 0}, {133, 0, 0xffff, 0}, {175, 0xfffffff8, 0xffff, 17},
    };
    /* MFC2 s16, u16 and plain; MFC2 to zero with the write-back; CFC2;
       MTC2 plain and to the read-only LZCR; CTC2 s16 and plain */
    static const u32 xfer[] = {
        MFC2(9, 9), MFC2(9, 17), MFC2(9, 0), MFC2(0, 11), CFC2(9, 5),
        MTC2(8, 0), MTC2(8, 31), CTC2(8, 4), CTC2(8, 0),
    };

    /* SXYP and IRGB/ORGB through their helper: SXYP differs from SXY2,
       and IR1 changes after IRGB */
    for (int off = 0; off < 2; off++) {
        disable_stalls = off;
        cop2_n = 0;
        emit_li(8, 0x00120034);
        emit_li(9, 0x00560078);
        emit_word(MTC2(8, 15));
        emit_word(MTC2(9, 14));
        emit_word(MFC2(10, 15));
        emit_word(0);
        emit_word(SW(10, 0, 4));
        emit_li(8, 0x00007fff);
        emit_word(MTC2(8, 28));
        emit_word(MTC2(9, 9));
        emit_word(MFC2(10, 28));
        emit_word(0);
        emit_word(SW(10, 4, 4));
        emit_word(MFC2(10, 29));
        emit_word(0);
        emit_word(SW(10, 8, 4));
        /* MTC2 15 and 28; MFC2 15, 28 and 29 */
        assert(run_cop2() == 5 && exec_calls == 0);
    }

    for (int off = 0; off < 2; off++)
        for (unsigned v = 0; v < 4; v++) {
            disable_stalls = off;
            cop2_n = 0;
            for (unsigned r = 0; r < 32; r++) {
                emit_li(8, vals[v] ^ r << 24);
                emit_word(MTC2(8, r));
                emit_li(8, vals[v] ^ r << 20);
                emit_word(CTC2(8, r));
            }
            for (unsigned r = 0; r < 32; r++) {
                emit_word(MFC2(9, r));
                emit_word(0);
                emit_word(SW(9, 4 * r, 4));
                emit_word(CFC2(9, r));
                emit_word(0);
                emit_word(SW(9, 0x80 + 4 * r, 4));
            }
            /* The SXYP, IRGB, ORGB and FLAG transfers call their helper;
               the CFC2 at word 255 runs in the interpreter. */
            assert(run_cop2() == 6 && exec_calls == 1);
        }

    gte_setup = lz_setup;
    for (int off = 0; off < 2; off++)
    for (unsigned t = 0; t < sizeof(xfer) / sizeof(*xfer); t++)
    for (unsigned c = 0; c < sizeof(runs) / sizeof(*runs); c++) {
        u32 n = 2 + runs[c].pad + 1, step = 0x10000 * runs[c].mult / 100;
        u32 d = (u32)((runs[c].sub + (u64)n * step) >> 16);
        unsigned slow = 0;

        for (u32 b = 0; b < 54; b++) {
            /* busy - cycle at the transfer */
            u32 left = b < 52 ? b - 3 : b == 52 ? 0x80000000 : ~d;

            if (off && left != 0 && left != 44 && left != 45 && left != ~d)
                continue;
            disable_stalls = off;
            cycle_mult = runs[c].mult;
            wrap_base = runs[c].base;
            stop_cycle = wrap_base + 1000;
            lz_busy_set = 1;
            lz_busy = d + left;
            lz_sub = runs[c].sub;
            cop2_n = 0;
            emit_li(8, 0x00f08001);
            for (unsigned k = 0; k < runs[c].pad; k++)
                emit_word(ADDIU(3, 3, 1));
            emit_word(xfer[t]);
            emit_word(0);
            emit_word(SW(9, 0, 4));
            assert(run_gte(lz_count, 0) == 0 && exec_calls == 0);
            assert(cop2_calls == (!off && left <= 44));
            slow += cop2_calls;
        }
        assert(slow == (off ? 0 : 45));
    }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
    wrap_base = lz_sub = 0;
    lz_busy_set = 0;
    gte_setup = NULL;
}

#define BGTZ(rs, off)	(0x1c000000 | (rs) << 21 | ((off) & 0xffff))

/* COP2 transfers in delay slots run in generated code. MFC2 and CFC2 keep
   their load delay: the instruction after the slot sees the old value. */
static void check_cop2_slot(void)
{
    static const struct { int mult; u32 base, sub; unsigned pad; } runs[] = {
        {100, 0, 0, 0}, {133, 0, 0xffff, 0}, {175, 0xfffffff8, 0xffff, 17},
    };
    static const u32 xfer[] = {
        MFC2(9, 9), MFC2(9, 17), MFC2(9, 0), MFC2(0, 11), CFC2(9, 5),
        MTC2(8, 0), MTC2(8, 31), CTC2(8, 4), CTC2(8, 0),
    };
    static const int mults[] = {100, 133, 175};

    for (int off = 0; off < 2; off++) {
        u32 f, g, at;

        disable_stalls = off;
        cop2_n = 0;
        emit_li(8, 0x12348765);
        emit_word(MTC2(8, 24));
        emit_word(MTC2(8, 9));
        emit_word(MTC2(8, 19));
        emit_word(MTC2(8, 7));
        emit_word(CTC2(8, 26));
        /* f: the JAL slot load is old, then new; JR returns with MFC2 in
           its slot. g: CTC2 in the JR slot. */
        emit_word(BEQ(0, 0, 6));
        emit_word(0);
        f = 0x80010000 + 4 * cop2_n;
        emit_word(ADDU(3, 2, 0));
        emit_word(ADDU(5, 2, 0));
        emit_word(JR(31));
        emit_word(MFC2(2, 24));
        g = 0x80010000 + 4 * cop2_n;
        emit_word(JR(31));
        emit_word(CTC2(15, 4));
        /* Taken: the target reads the old value, the next the new one. */
        emit_li(2, 0x11111111);
        emit_word(BEQ(0, 0, 1));
        emit_word(MFC2(2, 24));
        emit_word(ADDU(3, 2, 0));
        emit_word(ADDU(5, 2, 0));
        emit_word(SW(3, 0, 4));
        emit_word(SW(5, 4, 4));
        /* Not taken, with the s16 write-back */
        emit_li(2, 0x22222222);
        emit_word(BNE(0, 0, 1));
        emit_word(MFC2(2, 9));
        emit_word(ADDU(3, 2, 0));
        emit_word(ADDU(5, 2, 0));
        emit_word(SW(3, 8, 4));
        emit_word(SW(5, 12, 4));
        /* The target does not read rt; the target cancels the load; rt 0 */
        emit_word(BEQ(0, 0, 1));
        emit_word(CFC2(2, 26));
        emit_word(ADDIU(6, 6, 1));
        emit_word(SW(2, 16, 4));
        emit_word(BEQ(0, 0, 1));
        emit_word(MFC2(2, 7));
        emit_word(ADDIU(2, 0, 0x55));
        emit_word(SW(2, 20, 4));
        emit_word(BEQ(0, 0, 1));
        emit_word(MFC2(0, 24));
        emit_word(ADDU(3, 0, 0));
        /* A culling test: the next branch reads the new value. */
        emit_li(8, 0);
        emit_li(10, 1);
        emit_word(BEQ(10, 0, 4));
        emit_word(MFC2(8, 24));
        emit_word(ADDU(12, 12, 13));
        emit_word(BGTZ(8, 1));
        emit_word(ADDIU(14, 14, 1));
        emit_word(ADDIU(15, 15, 1));
        emit_word(SW(14, 24, 4));
        emit_word(SW(15, 28, 4));
        /* JAL with MFC2 in its slot; the return site sees the JR slot
           load late as well. */
        at = cop2_n;
        emit_word(JAL(f));
        emit_word(MFC2(2, 19));
        emit_word(ADDU(6, 2, 0));
        emit_word(ADDU(7, 2, 0));
        emit_word(SW(3, 32, 4));
        emit_word(SW(5, 36, 4));
        emit_word(SW(6, 40, 4));
        emit_word(SW(7, 44, 4));
        assert(at < cop2_n);
        /* MTC2 in a slot, then MFC2 of the same register */
        emit_li(8, 0x0badf00d);
        emit_word(BEQ(0, 0, 1));
        emit_word(MTC2(8, 25));
        emit_word(MFC2(9, 25));
        emit_word(0);
        emit_word(SW(9, 48, 4));
        /* CTC2 s16 in the JR slot of g */
        emit_li(15, 0x00018765);
        emit_word(JAL(g));
        emit_word(0);
        emit_word(CFC2(9, 4));
        emit_word(0);
        emit_word(SW(9, 52, 4));
        /* SXYP, IRGB, ORGB and FLAG through their helpers */
        emit_li(8, 0x00120034);
        emit_word(BEQ(0, 0, 1));
        emit_word(MTC2(8, 15));
        emit_word(BEQ(0, 0, 1));
        emit_word(MFC2(10, 15));
        emit_word(0);
        emit_word(SW(10, 56, 4));
        emit_li(8, 0x00007fff);
        emit_word(BNE(0, 0, 1));
        emit_word(MTC2(8, 28));
        emit_word(BEQ(0, 0, 1));
        emit_word(MFC2(10, 29));
        emit_word(0);
        emit_word(SW(10, 60, 4));
        emit_word(BEQ(0, 0, 1));
        emit_word(CTC2(8, 31));
        emit_word(BEQ(0, 0, 1));
        emit_word(MFC2(10, 28));
        emit_word(0);
        emit_word(SW(10, 64, 4));
        /* A loop with MFC2 of the NCLIP result in the back edge slot */
        emit_li(25, 5);
        emit_word(NCLIP);
        emit_word(ADDIU(25, 25, -1));
        emit_word(BNE(25, 0, -3));
        emit_word(MFC2(8, 24));
        emit_word(SW(8, 68, 4));
        memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
        gte_calls = 0;
        /* MTC2 15 and 28, CTC2 31, MFC2 15, 28 and 29; with stalls, the
           5 MFC2 after NCLIP */
        assert(run_cop2() == (off ? 6u : 11u) && gte_calls == 5);
        assert(exec_calls == 0 && rec.stats.reason[RV32REC_X_SLOT] == 0);
    }

    /* The stall check at a transfer in a slot: taken, conditional taken,
       not taken and JR */
    gte_setup = lz_setup;
    for (int off = 0; off < 2; off++)
    for (unsigned t = 0; t < sizeof(xfer) / sizeof(*xfer); t++)
    for (unsigned form = 0; form < 4; form++)
    for (unsigned c = 0; c < sizeof(runs) / sizeof(*runs); c++) {
        u32 n = 4 + runs[c].pad + 2, step = 0x10000 * runs[c].mult / 100;
        u32 d = (u32)((runs[c].sub + (u64)n * step) >> 16);
        unsigned slow = 0;

        for (u32 b = 0; b < 54; b++) {
            u32 left = b < 52 ? b - 3 : b == 52 ? 0x80000000 : ~d;

            if (off && left != 0 && left != 44 && left != 45 && left != ~d)
                continue;
            disable_stalls = off;
            cycle_mult = runs[c].mult;
            wrap_base = runs[c].base;
            stop_cycle = wrap_base + 1000;
            lz_busy_set = 1;
            lz_busy = d + left;
            lz_sub = runs[c].sub;
            cop2_n = 0;
            emit_li(8, 0x00f08001);
            emit_li(11, 0x80010000 + 4 * (6 + runs[c].pad));
            for (unsigned k = 0; k < runs[c].pad; k++)
                emit_word(ADDIU(3, 3, 1));
            emit_word(form == 0 ? BEQ(0, 0, 1) : form == 1 ? BNE(8, 0, 1)
                : form == 2 ? BEQ(8, 0, 1) : JR(11));
            emit_word(xfer[t]);
            emit_word(ADDU(10, 9, 0));
            emit_word(SW(9, 0, 4));
            emit_word(SW(10, 4, 4));
            memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
            assert(run_gte(lz_count, 0) == 0 && exec_calls == 0);
            assert(rec.stats.reason[RV32REC_X_SLOT] == 0);
            assert(cop2_calls == (!off && left <= 44));
            slow += cop2_calls;
        }
        assert(slow == (off ? 0 : 45));
    }
    disable_stalls = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
    wrap_base = lz_sub = 0;
    lz_busy_set = 0;
    gte_setup = NULL;

    /* An event due at the branch: the slot load stays pending. */
    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++)
        for (unsigned delay = 1; delay <= 24; delay += 3) {
            cycle_mult = mults[m];
            cop2_n = 0;
            emit_word(0x10000001);	/* b +1 */
            emit_word(0);
            emit_word(0);
            emit_li(9, IO_EVENT);
            emit_word(ADDIU(10, 0, delay));
            emit_word(SW(10, 0, 9));
            emit_word(RTPS);
            emit_word(BEQ(0, 0, 1));
            emit_word(MFC2(2, 14));	/* stalls until RTPS ends */
            emit_word(ADDU(3, 2, 0));
            emit_word(ADDU(5, 2, 0));
            emit_word(ADDIU(6, 6, 1));
            memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
            assert(run_cop2() == 1 && exec_calls == 0);
            assert(rec.stats.reason[RV32REC_X_SLOT] == 0);
        }
    cycle_mult = CYCLE_MULT_DEFAULT;
}

static void check_ram_fold(void)
{
    const u32 offsets[] = {0, 4, 0x484, 0x7fc, 0x800, 0x804,
        0xffc, 0x1000, 0x17fc, 0x1800, 0x1ffc};

    for (unsigned i = 0; i < sizeof(offsets) / sizeof(*offsets); i++) {
        ram_addr = 0x60000000 + offsets[i];
        check_ram_direct();
        check_const_loads();
        check_load_extend();
        check_unaligned_load(0, 0);
        check_unaligned_load(0, 1);
        check_unaligned_load(1, 0);
        check_unaligned_load(1, 1);
        check_partial();
    }
    ram_addr = 0x60000484;
}

/* Loop fast-forward (env.ff): the interpreter, generated code with it and
   generated code without it must reach every event with the same state. */

/* GPUSTAT through the real psxHwRead32() and psxHwReadGpuSR(), as
   psxmem.c reaches them for an unmapped page. The plugin returns
   ff_gpu_status; a pending flush moves gpuIdleAfter once. */
unsigned int hSyncCount;
static u32 ff_gpu_status, ff_gpu_flush;

static uint32_t ff_gpu_read(void)
{
    if (ff_gpu_flush) {
        psxRegs.gpuIdleAfter = psxRegs.cycle + ff_gpu_flush;
        ff_gpu_flush = 0;
    }
    return ff_gpu_status;
}

GPUreadStatus GPU_readStatus = ff_gpu_read;
GPUreadData GPU_readData;
SPUreadRegister SPU_readRegister;
unsigned char sioRead8(void) { abort(); }
u32 psxRcntRcount0(void) { abort(); }
u32 psxRcntRcount1(void) { abort(); }
u32 psxRcntRcount2(void) { abort(); }
u32 psxRcntRmode(u32 index) { abort(); }
u32 psxRcntRtarget(u32 index) { abort(); }
u32 mdecRead0(void) { abort(); }
u32 mdecRead1(void) { abort(); }

enum { FF_VCOUNT = 0x80020000, FF_DATA = 0x80030000, FF_STACK = 0x801f0000 };

/* State at each test event, per run: interpreter, with and without the
   fast-forward */
struct ff_snap {
    u32 cycle, sub, pc, gpr[32], cnt, vcount, gpustat, epc, cause, idle;
};
static struct ff_snap ff_snaps[3][64];
static unsigned ff_nsnap[3], ff_run_id;
/* The test events: first at ff_first after the start, then every
   ff_period, ff_events in all; each adds one to the word at FF_VCOUNT
   and may set hSyncCount to ff_hsync[n & 1]. */
static u32 ff_start, ff_sub, ff_first, ff_period, ff_events, ff_left, ff_sp;
static u32 ff_c0, ff_v1, ff_a0, ff_a1, ff_a2, ff_vc0, ff_idle, ff_sr, ff_flush, ff_bios;
static unsigned ff_last_calls;
static int ff_hsync[2] = { -1, -1 };

static u32 ff_word(u32 addr)
{
    return rd32(ram + (addr & 0x1ffffc));
}

static void ff_event(psxRegisters *regs)
{
    struct ff_snap *s;

    if (!(regs->interrupt & (1 << TEST_EVENT))
        || (s32)(regs->cycle - regs->event_cycles[TEST_EVENT]) < 0)
        return;
    assert(ff_nsnap[ff_run_id] < 64);
    s = &ff_snaps[ff_run_id][ff_nsnap[ff_run_id]];
    s->cycle = regs->cycle;
    s->sub = regs->subCycle;
    s->pc = regs->pc;
    memcpy(s->gpr, regs->GPR.r, sizeof(s->gpr));
    s->cnt = ff_word(ff_sp + 16);
    s->vcount = ff_word(FF_VCOUNT);
    s->gpustat = psxHu32(0x1814);
    s->epc = regs->CP0.n.EPC;
    s->cause = regs->CP0.n.Cause;
    s->idle = regs->gpuIdleAfter;
    if (ff_hsync[ff_nsnap[ff_run_id] & 1] >= 0)
        hSyncCount = ff_hsync[ff_nsnap[ff_run_id] & 1];
    ff_nsnap[ff_run_id]++;
    {
        u32 v = ff_word(FF_VCOUNT) + 1;

        memcpy(ram + (FF_VCOUNT & 0x1ffffc), &v, 4);
    }
    regs->interrupt &= ~(1 << TEST_EVENT);
    if (--ff_left)
        set_event(TEST_EVENT, ff_period);
}

static void ff_prepare(void)
{
    u32 v;

    psxRegs.cycle = psxRegs.psxNextsCounter = ff_start;
    psxRegs.subCycle = ff_sub;
    psxRegs.event_cycles[PSXINT_SIO] = stop_cycle;
    psxRegs.next_interupt = stop_cycle;
    ff_left = ff_events;
    if (ff_events)
        set_event(TEST_EVENT, ff_first);
    psxRegs.GPR.r[29] = ff_sp;
    psxRegs.GPR.r[3] = ff_v1;
    psxRegs.GPR.r[4] = ff_a0;
    psxRegs.GPR.r[5] = ff_a1;
    psxRegs.GPR.r[6] = ff_a2;
    memcpy(ram + ((ff_sp + 16) & 0x1ffffc), &ff_c0, 4);
    v = ff_vc0;
    memcpy(ram + (FF_VCOUNT & 0x1ffffc), &v, 4);
    psxRegs.gpuIdleAfter = ff_start + ff_idle;
    psxHu32ref(0x1814) = SWAP32(ff_sr);
    ff_gpu_status = 0x14802000;
    ff_gpu_flush = ff_flush;
    hSyncCount = ff_hsync[1] >= 0 ? ff_hsync[1] : 0;
    psxRegs.biosBranchCheck = ff_bios;
    /* Words at FF_DATA: 0, 1, a pointer to the first */
    {
        const u32 data[] = { 0, 1, FF_DATA };

        memcpy(ram + (FF_DATA & 0x1ffffc), data, sizeof(data));
    }
}

/* Runs pc three ways and compares every event state and the end. Returns
   the instructions the fast-forward skipped in passes of n words. */
static u64 ff_check(u32 pc, const u32 *src, unsigned count, unsigned n)
{
    static u8 init[sizeof(ram)], fin[3][sizeof(ram)];
    psxRegisters end[3];
    u64 skipped = 0;

    load_words(pc, src, count);
    memcpy(init, ram, sizeof(ram));
    prepare = ff_prepare;
    branch_hook = ff_event;
    for (unsigned run = 0; run < 3; run++) {
        memcpy(ram, init, sizeof(ram));
        program_pc = pc;
        ff_run_id = run;
        ff_nsnap[run] = 0;
        setup_program();
        if (!run)
            psxInt.Execute(&psxRegs);
        else {
            ff_on = run == 1;
            memset(ff_calls, 0, sizeof(ff_calls));
            memset(ff_skipped, 0, sizeof(ff_skipped));
            jit_setup();
            ff_prepare();
            rec_execute(&psxRegs);
        }
        end[run] = psxRegs;
        memcpy(fin[run], ram, sizeof(ram));
        psxInt.Shutdown();
        if (run == 1) {
            skipped = ff_skipped[n];
            ff_last_calls = ff_calls[n];
        }
    }
    prepare = NULL;
    branch_hook = NULL;
    ff_on = 1;
    for (unsigned run = 1; run < 3; run++) {
        assert(ff_nsnap[run] == ff_nsnap[0]);
        assert(!memcmp(ff_snaps[run], ff_snaps[0], sizeof(ff_snaps[0][0]) * ff_nsnap[0]));
        assert(!memcmp(&end[run].GPR, &end[0].GPR, sizeof(end[0].GPR)));
        assert(!memcmp(&end[run].CP0, &end[0].CP0, sizeof(end[0].CP0)));
        assert(end[run].cycle == end[0].cycle && end[run].subCycle == end[0].subCycle);
        assert(end[run].pc == end[0].pc && end[run].stop == end[0].stop);
        assert(end[run].gpuIdleAfter == end[0].gpuIdleAfter);
        assert(!memcmp(fin[run], fin[0], sizeof(ram)));
    }
    /* About one call per loop entry: a call that skips nothing is not
       repeated at each pass. */
    assert(ff_last_calls <= 2 * ff_nsnap[0] + 4);
    return skipped;
}

/* The VSync wait: count down the word at sp+16 to v1 (timeout), until the
   word at FF_VCOUNT reaches a0; two blocks, as compilers emit it. Then
   t5 counts timeouts, t6 arrivals, and b . waits. */
static const u32 ff_vsync[] = {
    0x8fa20010, 0, 0x2442ffff, 0xafa20010, 0x8fa20010, 0, 0x14430009, 0,
    0x25ad0001, 0x08004020, 0, 0, 0, 0, 0, 0,
    0x3c028002, 0x8c420000, 0, 0x0044102a, 0x1440ffeb, 0, 0x08004020, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0x25ce0001, 0x1000ffff, 0,
};

/* GPU ready wait: lw GPUSTAT; and bit 26; beq back */
static const u32 ff_ready[] = {
    0x3c031f80, 0x34631814, 0x3c040400, 0x8c620000, 0, 0x00441024, 0x1040fffc, 0,
    0x25ce0001, 0x1000ffff, 0,
};

/* Wait until GPUSTAT & a0 equals a1: lw; and; bne back */
static const u32 ff_busy_lcf[] = {
    0x8c620000, 0, 0x00441024, 0x1445fffc, 0, 0x25ce0001, 0x1000ffff, 0,
};

/* Field wait: s0 = GPUSTAT; wait until bit 31 differs; count; repeat */
static const u32 ff_field[] = {
    0x3c031f80, 0x34631814, 0x8c700000, 0, 0x3c048000, 0x8c620000, 0, 0x02021026,
    0x00441024, 0x1040fffb, 0, 0x25ce0001, 0x08004080, 0,
};

/* Wait for a change of the word at FF_VCOUNT with a timeout counter in
   a1: lw v0; addiu a1, -1; bne v0, t1, arrived; nop; bne a1, a2, back.
   Then t5 counts timeouts, t6 arrivals, and the wait starts again. */
static const u32 ff_spin[] = {
    0x3c088002, 0x8d090000, 0, 0x8d020000, 0x24a5ffff, 0x14490006, 0, 0x14a6fffb,
    0, 0x25ad0001, 0x080040c1, 0, 0x25ce0001, 0x080040c1, 0,
};

static void ff_defaults(void)
{
    ff_start = 0;
    ff_sub = 0;
    ff_first = 700;
    ff_period = 700;
    ff_events = 6;
    ff_sp = FF_STACK;
    ff_c0 = 100000;
    ff_v1 = 0;
    ff_a0 = 4;
    ff_a1 = 100000;
    ff_a2 = 0;
    ff_vc0 = 0;
    ff_idle = 0;
    ff_sr = 0;
    ff_flush = 0;
    ff_bios = ~0u;
    ff_hsync[0] = ff_hsync[1] = -1;
    stop_cycle = 5000;
}

/* The counter word against the awaited load at other addresses of the
   same RAM bytes: KSEG1, KUSEG, a 2 MiB mirror, other widths. The load
   replaces word 17 of ff_vsync (lw v0, 0(v0) with v0 = 80020000). */
static void check_ff_alias(void)
{
    static const struct {
        u32 counter, load;
        int skips;
    } cases[] = {
        { 0xa0020000, 0x8c420000, 0 },	/* KSEG1 counter, lw 80020000 */
        { 0x00020000, 0x8c420000, 0 },	/* KUSEG */
        { 0x80220000, 0x8c420000, 0 },	/* mirrors */
        { 0x80420000, 0x8c420000, 0 },
        { 0x80620000, 0x8c420000, 0 },
        { 0xa0220000, 0x8c420000, 0 },	/* KSEG1 mirror */
        { 0xa0020000, 0x90420003, 0 },	/* lbu of its last byte */
        { 0xa0020000, 0x94420002, 0 },	/* lhu of its upper half */
        { 0xa0020004, 0x90420004, 0 },	/* lbu of its first byte */
        { 0xa0020004, 0x94420002, 1 },	/* lhu just before it */
        { 0xa0020004, 0x8c420000, 1 },	/* lw of the word before */
        { 0x80220004, 0x90420003, 1 },	/* lbu just before it */
    };
    u32 src[35];

    memcpy(src, ff_vsync, sizeof(src));
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ff_defaults();
        ff_sp = cases[i].counter - 16;
        ff_a0 = 0x7fffffff;
        src[17] = cases[i].load;
        if (cases[i].skips)
            assert(ff_check(0x80010000, src, 35, 14) > 0);
        else {
            assert(ff_check(0x80010000, src, 35, 14) == 0);
            assert(ff_last_calls == 1);
        }
    }
}

/* Load addresses from loaded values; branches to pcs the dispatcher
   handles */
static void check_ff_rules(void)
{
    /* The address of the second load from a GPUSTAT bit: RAM[0] or
       RAM[1] at FF_DATA; leave when the word read is not 0 */
    static const u32 gpuaddr[] = {
        0x8c620000, 0, 0x00021742, 0x30420004, 0x00821021, 0x8c420000, 0, 0x1040fff8,
        0, 0x25ce0001, 0x1000ffff, 0,
    };
    /* GPUSTAT bit 31 and RAM[1] from a fixed address */
    static const u32 gpufixed[] = {
        0x8c680000, 0, 0x8c820004, 0x000847c2, 0x00481024, 0x1040fffa, 0,
        0x25ce0001, 0x1000ffff, 0,
    };
    /* The address from RAM[2]; the same from a2 - 8 */
    static const u32 chase[] = {
        0x8cc50000, 0, 0x8ca20000, 0, 0x1040fffb, 0, 0x25ce0001, 0x1000ffff, 0,
    };
    static const u32 offset[] = {
        0x24c5fff8, 0x8ca20000, 0, 0x1040fffc, 0, 0x25ce0001, 0x1000ffff, 0,
    };
    /* HLE vsync check at the head, a branch target in the pass, after the
       timeout branch, after the back edge, the head in KSEG1; elsewhere */
    static const u32 bios[] = {
        0x80010000, 0x80010040, 0x80010020, 0x80010058, 0xa0010000, 0x80011000,
    };
    static const u32 spin[] = { 0x1000ffff, 0 };

    ff_defaults();
    ff_v1 = 0x1f801814;
    ff_a0 = FF_DATA;
    ff_check(0x80010400, gpuaddr, 12, 9);
    assert(ff_last_calls == 0);
    ff_defaults();
    ff_v1 = 0x1f801814;
    ff_a0 = FF_DATA;
    assert(ff_check(0x80010400, gpufixed, 10, 7) > 0);
    ff_defaults();
    ff_a2 = FF_DATA + 8;
    ff_check(0x80010400, chase, 9, 6);
    assert(ff_last_calls == 0);
    ff_defaults();
    ff_a2 = FF_DATA + 8;
    assert(ff_check(0x80010400, offset, 8, 5) > 0);
    for (unsigned i = 0; i < sizeof(bios) / sizeof(bios[0]); i++) {
        ff_defaults();
        ff_bios = bios[i];
        if (i < 5) {
            ff_check(0x80010000, ff_vsync, 35, 14);
            assert(ff_last_calls == 0);
        } else
            assert(ff_check(0x80010000, ff_vsync, 35, 14) > 0);
    }
    /* Low vectors */
    ff_defaults();
    ff_check(0x800000f0, spin, 2, 2);
    assert(ff_last_calls == 0);
    ff_defaults();
    assert(ff_check(0x80000100, spin, 2, 2) > 0);
}

/* The descriptor of the ff_vsync pass compiled in [begin, end) */
static struct rv32rec_ff *ff_find_desc(u8 *begin, u8 *end)
{
    struct rv32rec_ff *found = NULL;

    for (u8 *p = begin; p + sizeof(struct rv32rec_ff) + 14 * 4 <= end; p += 4) {
        struct rv32rec_ff *d = (void *)p;

        if (d->n == 14 && d->counter == RV32REC_FF_WORD && d->reg == 29
            && d->off == 16 && d->code[0] == ff_vsync[0]) {
            assert(!found);
            found = d;
        }
    }
    assert(found);
    return found;
}

/* Review checks: a pass word before the block written through any RAM
   alias; site off with links, a flush, cache isolation and a failed
   publication; the modular solve */
static void check_ff_meta(void)
{
    static const u32 alias[] = { 0, 0x80000000, 0xa0000000, 0x80200000 };
    struct rv32rec_ff *d;
    struct link *l = NULL;
    u8 *begin, *check, *copy;
    u32 word, w;
    size_t len;
    s32 off;

    ff_defaults();
    for (unsigned a = 0; a < 4; a++)
        for (unsigned m = 0; m < 4; m++) {
            u32 pc = alias[a] + 0x10000, dep;
            u8 *body;

            load_words(pc, ff_vsync, 35);
            program_pc = pc;
            setup_program();
            jit_setup();
            ff_prepare();
            begin = rec.code_ptr;
            assert(ram_word(pc + 0x40, &word));
            body = compile(pc + 0x40, word);
            assert(body);
            d = ff_find_desc(begin, rec.code_ptr);
            assert(d->delta == -1);
            assert(ram_word(pc + 8, &dep));
            assert(rec.code_bits[dep / 32] & (1u << (dep % 32)));
            assert(find_block(pc + 0x40) == body);
            ((u32 *)ram)[dep] = 0x24420001;
            rec_clear(alias[m] + 0x10008, 1);
            assert(!find_block(pc + 0x40));
            begin = rec.code_ptr;
            assert(compile(pc + 0x40, word));
            d = ff_find_desc(begin, rec.code_ptr);
            assert(d->delta == 1);
            jit_free();
            psxInt.Shutdown();
        }
    load_words(0x80010000, ff_vsync, 35);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    ff_prepare();
    begin = rec.code_ptr;
    assert(ram_word(program_pc + 0x40, &word) && compile(program_pc + 0x40, word));
    d = ff_find_desc(begin, rec.code_ptr);
    assert(ram_word(program_pc, &word) && compile(program_pc, word));
    for (unsigned i = 0; i < rec.link_used; i++)
        if (rec.links[i].target == program_pc && rec.links[i].linked) {
            assert(!l);
            l = &rec.links[i];
        }
    assert(l);
    check = (u8 *)d - d->site;
    len = rec.code_ptr - begin;
    copy = malloc(len);
    assert(copy);
    memcpy(copy, begin, len);
    assert(ff_off(d, 17) == 17 && !rec.failed);
    assert(pub_code == check && pub_size == 4);
    for (size_t i = 0; i < len; i++)
        assert((begin + i >= check && begin + i < check + 4) || begin[i] == copy[i]);
    free(copy);
    /* jal x0 past the descriptor, before the link slot */
    w = rd32(check);
    off = ((s32)w >> 31) * (1 << 20) | (w >> 12 & 255) << 12 | (w >> 20 & 1) << 11
        | (w >> 21 & 1023) << 1;
    assert((w & 0xfff) == 0x6f);
    assert(check + off == (u8 *)d + sizeof(*d) + 4 * d->n && check + off <= l->slot);
    link_clear(l);
    assert(pub_code == l->slot && pub_size == 8 && rd32(check) == w);
    link_set(l, find_block(program_pc));
    assert(pub_code == l->slot && pub_size == 8 && rd32(check) == w);
    flush_all();
    assert(!find_block(program_pc + 0x40));
    begin = rec.code_ptr;
    assert(ram_word(program_pc + 0x40, &word) && compile(program_pc + 0x40, word));
    d = ff_find_desc(begin, rec.code_ptr);
    check = (u8 *)d - d->site;
    assert((rd32(check) & 0x7f) == 0x33);	/* the SUB again */
    /* Cache isolation: the counter word is not writable */
    map_test_ram(1);
    {
        psxGPRRegs regs = psxRegs.GPR;

        assert(ff_run(&psxRegs, code_addr((u8 *)d), 0, 1000) == 0);
        assert(!memcmp(&regs, &psxRegs.GPR, sizeof(regs)));
        assert(pub_code == check && pub_size == 4);
    }
    map_test_ram(0);
    publish_left = 1;
    assert(ff_off(d, 17) == 17 && rec.failed && publish_failed);
    jit_free();
    psxInt.Shutdown();
    for (unsigned z = 0; z < 32; z++)
        for (u32 odd = 1; odd < 64; odd += 2)
            for (u32 k = 0; k < 100; k++) {
                u32 delta = odd << z, target = delta * k;

                assert(ff_solve(delta, target) == (u64)k % (1ull << (32 - z)) + 1);
                assert(!z || ff_solve(delta, target | 1) == 0);
            }
}

/* Review cases at cycle multiplier 175: the stored counter counts up to
   the awaited value through a KSEG1 alias, a mirror and the same word;
   a load address from GPUSTAT; the HLE vsync check at the head */
static void check_ff_review(void)
{
    static const u32 counters[] = { 0xa0020000, 0x80220000, 0x80020000 };
    static const u32 gpuaddr[] = {
        0x8c620000, 0, 0x00021742, 0x30420004, 0x00821021, 0x8c420000, 0, 0x1040fff8,
        0, 0x25ce0001, 0x1000ffff, 0,
    };
    u32 src[35];

    cycle_mult = 175;
    memcpy(src, ff_vsync, sizeof(src));
    src[2] = 0x24420001;	/* addiu v0, v0, 1 */
    for (unsigned i = 0; i < 3; i++) {
        ff_defaults();
        ff_c0 = ff_vc0 = 0;
        ff_a0 = 10;
        ff_v1 = 1000;
        ff_sp = counters[i] - 16;
        ff_check(0x80010000, src, 35, 14);
        assert(ff_last_calls == 1);
    }
    ff_defaults();
    ff_v1 = 0x1f801814;
    ff_a0 = FF_DATA;
    ff_check(0x80010400, gpuaddr, 12, 9);
    ff_defaults();
    ff_bios = 0x80010000;
    ff_check(0x80010000, ff_vsync, 35, 14);
    /* nBUSY turns off again at gpuIdleAfter + 0x80000001 */
    ff_defaults();
    ff_v1 = 0x1f801814;
    ff_a0 = 0x84000000;
    ff_a1 = 0x80000000;
    ff_start = 0x80000000;
    ff_idle = 0x80000000u + 2100;
    ff_first = ff_period = 5000;
    ff_events = 1;
    stop_cycle = ff_start + 6000;
    ff_check(0x80010400, ff_busy_lcf, 8, 5);
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* GPUSTAT as a step function of the read cycle: leave when LCF is set and
   nBUSY clear. Both nBUSY sign changes and LCF edges at several offsets
   from the reads. */
static void check_ff_steps(void)
{
    static const int mults[] = { 100, 133, 175 };
    /* gpuIdleAfter - start: idle, busy from 701, 2101 (second sign change);
       busy for 2^31 cycles; busy until 1500, 3000 */
    static const u32 idles[] = {
        0x80000000u + 700, 0x80000000u + 2100, 0x80000000u - 100, 1500, 3000,
    };

    for (unsigned m = 0; m < 3; m++)
        for (unsigned i = 0; i < 5; i++)
            for (unsigned o = 0; o < 4; o++) {
                cycle_mult = mults[m];
                ff_defaults();
                ff_v1 = 0x1f801814;
                ff_a0 = 0x84000000;
                ff_a1 = 0x80000000;
                ff_start = 0x7ffff000 + 611 * o;
                ff_sub = o * 0x4000;
                ff_idle = idles[i];
                stop_cycle = ff_start + 6000;
                ff_check(0x80010400, ff_busy_lcf, 8, 5);
            }
    cycle_mult = CYCLE_MULT_DEFAULT;
}

static void check_ff(void)
{
    static const int mults[] = { 100, 133, 175 };

    /* Start cycle and subCycle: zero; wrapping; half a cycle */
    static const u32 starts[][2] = {
        { 0, 0 }, { 0xfffff000, 0xffff }, { 0x1000, 0x8000 },
    };
    u64 n;

    for (unsigned m = 0; m < 3; m++)
        for (unsigned wrap = 0; wrap < 3; wrap++) {
            cycle_mult = mults[m];
            /* VSync wait, three events to arrive */
            ff_defaults();
            ff_start = starts[wrap][0];
            ff_sub = starts[wrap][1];
            stop_cycle = ff_start + 5000;
            n = ff_check(0x80010000, ff_vsync, 35, 14);
            assert(n > 0);
            /* Timeout at the first, second and 37th pass, and never */
            for (unsigned t = 0; t < 4; t++) {
                const u32 at[] = { 1, 2, 37, 0 };

                ff_defaults();
                ff_start = starts[wrap][0];
                ff_sub = starts[wrap][1];
                stop_cycle = ff_start + 3000;
                ff_a0 = 100;
                ff_c0 = 5000;
                ff_v1 = at[t] ? ff_c0 - at[t] : ff_c0;
                ff_check(0x80010000, ff_vsync, 35, 14);
                /* The same with the counter in a register */
                ff_a1 = 5000;
                ff_a2 = at[t] ? ff_a1 - at[t] : ff_a1;
                n = ff_check(0x80010300, ff_spin, 15, 6);
                assert(n > 0);
            }
            /* GPU ready after gpuIdleAfter (at 16 cycles); ready at once;
               after a flush */
            for (unsigned g = 0; g < 18; g++) {
                ff_defaults();
                ff_start = starts[wrap][0];
                ff_sub = starts[wrap][1];
                stop_cycle = ff_start + 3000;
                ff_idle = g >= 2 ? 1500 + g - 2 : 0;
                ff_sr = g == 1 ? 1u << 26 : 0;
                ff_flush = g == 0 ? 1200 : 0;
                n = ff_check(0x80010100, ff_ready, 11, 5);
                assert(g == 1 || n > 0);
            }
            /* Field waits: LCF follows the cycle; inactive at line 250 or
               with interlace, changing at events */
            for (unsigned f = 0; f < 3 * 8; f++) {
                ff_defaults();
                /* LCF edges at eight offsets from the reads */
                ff_start = starts[wrap][0] + f / 3;
                ff_sub = starts[wrap][1];
                stop_cycle = ff_start + 9000;
                ff_events = 10;
                if (f % 3 == 1) {
                    ff_hsync[0] = 0;
                    ff_hsync[1] = 250;
                }
                if (f % 3 == 2)
                    ff_sr = (1u << 22) | (1u << 19);
                n = ff_check(0x80010200, ff_field, 14, 6);
                assert(f % 3 || n > 0);
            }
        }
    cycle_mult = CYCLE_MULT_DEFAULT;
    /* Events close to the back edge: budgets of zero, one and more passes */
    for (u32 first = 1; first <= 64; first++) {
        ff_defaults();
        ff_first = first;
        ff_period = 37;
        ff_events = 30;
        stop_cycle = 1500;
        ff_check(0x80010000, ff_vsync, 35, 14);
    }
    check_ff_alias();
    check_ff_rules();
    check_ff_review();
    check_ff_steps();
    check_ff_meta();
    /* Not eligible: the counter in a page with code; the counter word
       aliasing the awaited word */
    ff_defaults();
    ff_sp = 0x80010800;
    assert(ff_check(0x80010000, ff_vsync, 35, 14) == 0);
    /* The site stops calling after the first time. */
    assert(ff_last_calls == 1);
    ff_defaults();
    ff_sp = FF_VCOUNT - 16;
    ff_c0 = 0;
    assert(ff_check(0x80010000, ff_vsync, 35, 14) == 0);
    assert(ff_last_calls == 1);
    /* The counter in the scratchpad */
    ff_defaults();
    ff_sp = 0x1f800100;
    assert(ff_check(0x80010000, ff_vsync, 35, 14) == 0);
    assert(ff_last_calls == 1);
    printf("ff checks passed\n");
}

/* Checks of several kinds with compressed instructions in blocks and without: both
   match the interpreter, and compressed code runs only when on. The other cases run with
   compressed instructions. */
static void check_rvc(void)
{
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        rvc_steps = 0;
        check_regcache();
        check_partial();
        check_spad();
        check_cop2_regs();
        check_far_slow();
        check_gte();
        check_gte_mem();
        check_stores();
        check_store_tags();
        assert(rvc_on ? rvc_steps > 0 : rvc_steps == 0);
    }
    rvc_on = 1;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "clear")) {
        check_clear();
    } else if (!strcmp(argv[1], "reinit")) {
        check_reinit();
#ifdef RV32REC_TEST_BIOS
    } else if (!strcmp(argv[1], "resident")) {
        check_resident();
    } else if (!strcmp(argv[1], "resident_layout")) {
        check_resident_layout();
#endif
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
    } else if (!strcmp(argv[1], "budget_limit")) {
        check_budget_limit();
    } else if (!strcmp(argv[1], "exec_budget")) {
        check_exec_budget();
    } else if (!strcmp(argv[1], "cycle_mult")) {
        check_cycle_mult();
    } else if (!strcmp(argv[1], "cycle_wrap")) {
        check_cycle_wrap();
    } else if (!strcmp(argv[1], "muldiv_stall")) {
        check_muldiv_stall();
    } else if (!strcmp(argv[1], "muldiv_native")) {
        check_muldiv_native();
    } else if (!strcmp(argv[1], "muldiv_slot")) {
        check_muldiv_slot();
    } else if (!strcmp(argv[1], "requests")) {
        check_requests();
    } else if (!strcmp(argv[1], "callbacks")) {
        check_callbacks();
    } else if (!strcmp(argv[1], "ov_direct")) {
        check_ov_direct();
    } else if (!strcmp(argv[1], "dload")) {
        check_dload();
    } else if (!strcmp(argv[1], "entry")) {
        check_entry();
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
    } else if (!strcmp(argv[1], "scratchpad")) {
        check_spad();
    } else if (!strcmp(argv[1], "cache_isolation")) {
        check_cache_isolation();
    } else if (!strcmp(argv[1], "cop2_regs")) {
        check_cop2_regs();
    } else if (!strcmp(argv[1], "cop2_delay")) {
        check_cop2_delay();
    } else if (!strcmp(argv[1], "cop2_edges")) {
        check_cop2_edges();
    } else if (!strcmp(argv[1], "cop2_unusable")) {
        check_cop2_unusable();
    } else if (!strcmp(argv[1], "cop2_lz")) {
        check_cop2_lz();
    } else if (!strcmp(argv[1], "cop2_inline")) {
        check_cop2_inline();
    } else if (!strcmp(argv[1], "cop2_slot")) {
        check_cop2_slot();
    } else if (!strcmp(argv[1], "gte")) {
        check_gte();
    } else if (!strcmp(argv[1], "gte_refresh")) {
        check_gte_refresh();
    } else if (!strcmp(argv[1], "gte_direct")) {
        check_gte_direct();
    } else if (!strcmp(argv[1], "gte_timing")) {
        check_gte_timing();
    } else if (!strcmp(argv[1], "gte_static")) {
        check_gte_static();
    } else if (!strcmp(argv[1], "gte_wrap")) {
        check_gte_wrap();
    } else if (!strcmp(argv[1], "gte_handlers")) {
        check_gte_handlers();
    } else if (!strcmp(argv[1], "gte_mem")) {
        check_gte_mem();
    } else if (!strcmp(argv[1], "early_load")) {
        check_early_load();
    } else if (!strcmp(argv[1], "swlr")) {
        check_swlr();
    } else if (!strcmp(argv[1], "direct")) {
        check_direct();
    } else if (!strcmp(argv[1], "regcache")) {
        check_regcache();
    } else if (!strcmp(argv[1], "fixed_regs")) {
        check_fixed_regs();
    } else if (!strcmp(argv[1], "hle_direct")) {
        check_hle_direct();
    } else if (!strcmp(argv[1], "syscall_vector")) {
        check_syscall_vector();
    } else if (!strcmp(argv[1], "partial_slot")) {
        check_partial_slot();
    } else if (!strcmp(argv[1], "partial")) {
        check_partial();
    } else if (!strcmp(argv[1], "ram_fold")) {
        check_ram_fold();
    } else if (!strcmp(argv[1], "ram_direct")) {
        check_ram_direct();
    } else if (!strcmp(argv[1], "const_loads")) {
        check_const_loads();
    } else if (!strcmp(argv[1], "stores")) {
        check_stores();
    } else if (!strcmp(argv[1], "store_tags")) {
        check_store_tags();
    } else if (!strcmp(argv[1], "regcache_victim")) {
        check_regcache_victim();
    } else if (!strcmp(argv[1], "regcache_loads")) {
        check_regcache_loads();
    } else if (!strcmp(argv[1], "self_store")) {
        check_self_store();
    } else if (!strcmp(argv[1], "link_far")) {
        check_far();
    } else if (!strcmp(argv[1], "ff")) {
        check_ff();
    } else if (!strcmp(argv[1], "rvc")) {
        check_rvc();
    } else if (!strcmp(argv[1], "link_unlink")) {
        check_unlink();
    } else if (!strcmp(argv[1], "link_exit")) {
        check_link_exit();
        check_cut_exit();
    } else if (!strcmp(argv[1], "fix_exit")) {
        check_fix_exit();
    } else if (!strcmp(argv[1], "link_irq")) {
        check_link_irq();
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
