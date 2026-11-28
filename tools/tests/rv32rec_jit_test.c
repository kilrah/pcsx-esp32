/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

/* Includes the dispatcher and private block metadata. */
#include "../../components/pcsx/rv32rec/rv32rec.c"
#include "../../components/pcsx/rv32rec/rv32rec_contract.h"
#include "../../components/pcsx/rv32rec/rv32rec_rvc.h"
#include "../../components/pcsx/rv32rec/rv32rec_site.h"
#include "psxevents.h"
#include "psxhw.h"

/* Code cache helpers. The cursor's first n bytes (all with n 0) become a
   filler owner, retired with its region; keep bytes at its top stay free
   for built paths, as when the cursor leaves a full region. */
static void cursor_skip(u32 n, u32 keep)
{
    struct span *s = &rec.spans[rec.cursor];
    u32 c;

    if (!rec.cursor)
        return;
    if (!n)
        n = s->size > keep ? s->size - keep : s->size;
    c = carve(rec.cursor, n, 0);
    span_own(c, SP_STEP, 0);
    if (c == rec.cursor)
        rec.cursor = 0;
    cursor_sync();
}

/* Regions of 512 KiB, the last for saved words (blocks are kept dormant
   only with one); data_off() puts the default back. */
static void data_on(void)
{
    rv32rec_data_regions = 2;
    rec.region_size = 512 << 10;
    flush_all();
    assert(rec.data_region == rec.regions - 1);
}

static void data_off(void)
{
    rv32rec_data_regions = RV32REC_DATA_REGIONS;
}

/* Leaves the cursor's region with the usual room for built paths. */
static void cursor_leave(void)
{
    cursor_skip(0, BUILD_RESERVE);
}

/* As the old region ring: leaves the cursor's region, retires the next
   region and goes on there. Hooks run inside generated code; the test
   frees the retired code there anyway. */
static void next_region(void)
{
    u32 r = (rec.region + 1) % code_regions();
    int depth = rec_depth;

    cursor_leave();
    region_retire(r);
    rec_depth = 0;
    drain();
    rec_depth = depth;
    rec.recycles++;
    if (rec.spans[rec.region_first[r]].kind == SP_FREE)
        cursor_set(rec.region_first[r]);
}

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
/* The callback entry is built (env.cb) */
static int cb_entry_on = 1;
/* Nonzero: blocks are translated with the guest registers as a hint
   for scratchpad-first accesses (env.gpr) */
static int spad_first_on;
/* Load values in the address prediction (env.peek_ram, peek_spad;
   RV32REC_TEST_PEEK=0 turns it off) */
static int peek_on = 1;
/* rec_cb's address (RV32REC_TEST_CB_ADDR: in [CB_ADDR, CB_ADDR + 0x1000)) */
static u32 cb_addr = 0x58004000;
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

/* Observer tuples at exceptions: the interpreter run records one per
   exception (exc_obs_mode 1), the JIT run must give the same in order
   (2): the cause, the GPRs, pc, cycle and subCycle, CP0 EPC/Cause/SR
   (before the handler) and the pending loads as psxException() sees
   them */
static int exc_obs_mode;
static u64 exc_obs[65536];
static unsigned exc_obs_n, exc_obs_at;
unsigned long exc_obs_checked;
/* Compared exceptions by cause (ExcCode) and branch delay */
static unsigned long exc_obs_kind[32][2];

static void exc_obs_add(u64 *h, u32 v)
{
    for (unsigned i = 0; i < 4; i++)
        *h = (*h ^ (u8)(v >> (8 * i))) * 0x100000001b3ull;
}

static void exc_observe(u32 code, int bdt, const psxCP0Regs *cp0)
{
    u64 h = 0xcbf29ce484222325ull;

    exc_obs_add(&h, code);
    exc_obs_add(&h, bdt);
    for (unsigned r = 1; r < 34; r++)
        exc_obs_add(&h, psxRegs.GPR.r[r]);
    exc_obs_add(&h, psxRegs.pc);
    exc_obs_add(&h, psxRegs.cycle);
    exc_obs_add(&h, psxRegs.subCycle);
    exc_obs_add(&h, cp0->n.EPC);
    exc_obs_add(&h, cp0->n.Cause);
    exc_obs_add(&h, cp0->n.SR);
    /* The load slots from the selector (which alone has no meaning
       without a pending load): register and value of each */
    for (unsigned k = 0; k < 2; k++) {
        unsigned s = psxRegs.dloadSel ^ k;

        exc_obs_add(&h, psxRegs.dloadReg[s]);
        exc_obs_add(&h, psxRegs.dloadReg[s] ? psxRegs.dloadVal[s] : 0);
    }
    if (exc_obs_mode == 1) {
        assert(exc_obs_n < sizeof(exc_obs) / sizeof(exc_obs[0]));
        exc_obs[exc_obs_n++] = h;
    } else if (exc_obs_mode == 2) {
        assert(exc_obs_at < exc_obs_n && exc_obs[exc_obs_at] == h);
        exc_obs_at++;
        exc_obs_checked++;
        exc_obs_kind[code >> 2 & 31][bdt != 0]++;
    }
}

void psxException(u32 code, enum R3000Abdt bdt, psxCP0Regs *cp0)
{
    if (exc_obs_mode)
        exc_observe(code, bdt, cp0);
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

/* bios_exec: the check runs the instruction there when v0 == 1, as the
   core's vsync hack does, instead of stopping. bios_nested: the jump hook
   runs it, inside callbacks. */
static int bios_exec;
static void (*bios_nested)(void);

void psxBiosCheckBranch(void)
{
    assert(psxRegs.pc == psxRegs.biosBranchCheck);
    bios_hits++;
    if (bios_exec) {
        if (psxRegs.GPR.n.v0 == 1)
            execI(&psxRegs);
        return;
    }
    psxRegs.stop = 1;
}

void psxBiosJumpTest(psxRegisters *regs)
{
    assert(regs->biosFuncsHooked && (regs->pc & 0x1fffff) == 0xa0);
    bios_jump_calls++;
    regs->GPR.r[6] = 0x55;
    if (bios_nested && regs->cpuInRecursion == 1)
        bios_nested();
}

/* psxBranchTest handles the synthetic frame-stop event. */
void sioInterrupt(void) {}

/* Accesses outside RAM while io_logging is set: 32-bit reads (write 0)
   and writes of 1, 2 or 4 bytes */
static struct io_access { u32 addr, value, cycle, write, sub; } io_log[64];
static unsigned io_n;
static int io_logging;

static void io_note(psxRegisters *regs, u32 addr, u32 value, int write)
{
    if (!io_logging || (addr & 0x1fffffff) < 0x800000)
        return;
    assert(io_n < 64);
    io_log[io_n++] = (struct io_access){addr, value, regs->cycle, write, regs->subCycle};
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

/* The IRQ status and mask registers */
static int irq_reg(u32 addr)
{
    u32 page = addr >> 16;

    return (page == 0x1f80 || page == 0x9f80 || page == 0xbf80)
        && (addr & 0xffff) - 0x1070 < 8;
}

/* Timer 1 and 2 counts and the modes (timer_reads); IO_TIMER keeps its
   test value */
static int timer_reg(u32 addr)
{
    u32 t = addr >> 16, off = (addr & 0xffff) - 0x1100;

    return (t == 0x1f80 || t == 0x9f80 || t == 0xbf80) && off < 0x30
        && ((off & 0xf) == 4 || ((off & 0xf) == 0 && off >= 0x10));
}

/* LUT access and BIU writes follow psxmem.c. memcpy permits unaligned
   stores without undefined host accesses. */
u8 psxMemRead8(psxRegisters *regs, u32 addr)
{
    u8 *p;

    if (irq_reg(addr))
        return regs->ptrs.psxH[addr & 0xffff];
    if (timer_reg(addr & ~1u))
        return psxHwRead16(regs, addr & ~1u) >> (8 * (addr & 1));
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
    if (timer_reg(addr) || irq_reg(addr))
        return psxHwRead16(regs, addr);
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
    else if (timer_reg(addr) || irq_reg(addr))
        v = psxHwRead32(regs, addr);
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

/* Nonzero: publications until one fails; with publish_sticky, the
   later ones fail too */
static unsigned publish_left;
static int publish_failed, publish_sticky;
/* The last publication, publications so far, and publications asked for
   after a failed one set rec.failed (other than the routine copies the
   recovery's flush writes; a failed block publication alone leaves pc to
   the interpreter and does not set it) */
static u8 *pub_code, *pub_prev;
static size_t pub_size;
static unsigned pub_calls, pub_after_fail;
/* Test model of a failed publication: instruction fetch in its range
   sees the stub's words as they were before the build (stale_old):
   stale_view 1 both, 2 the second only, 3 the first only */
static int stale_view;
static u8 *stale_code;
static size_t stale_size;
static u32 stale_stub, stale_old[2];
static u8 *stale_host;

/* fail_head: every publication of a stub's first word fails. after_fail:
   publications by slow_build after the first failure */
static int fail_head, in_build;
static unsigned after_fail;

static int stale_word(unsigned k)
{
    return stale_view == 1 || (stale_view == 2 && k == 1) || (stale_view == 3 && !k);
}

int rv32rec_exec_publish(void *code, size_t size)
{
    assert((u8 *)code >= code_buf && (u8 *)code + size <= code_buf + sizeof(code_buf));
    pub_prev = pub_code;
    pub_code = code;
    pub_size = size;
    pub_calls++;
    if (publish_failed && rec.failed) {
        int copy = 0;

        for (u32 r = 0; r < rec.regions; r++)
            copy |= (u8 *)code == region_start(r);
        pub_after_fail += !copy;
    }
    /* A stub's second word is published while its first still calls
       slow_build. */
    if (stale_host && (u8 *)code == stale_host + 4 && size == 4)
        assert(rd32(stale_host) == stale_old[0]);
    if (publish_failed && in_build)
        after_fail++;
    if ((publish_left && !--publish_left) || (publish_sticky && publish_failed)
        || (fail_head && stale_host && (u8 *)code == stale_host && size == 4)) {
        publish_failed = 1;
        stale_code = code;
        stale_size = size;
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
    HELPER_ADDR = 0x40000200,	/* 16 bytes per helper (helper_call[]) */
    BLOCKS_ADDR = 0x50000000,
    PAGES_ADDR = 0x58000000,
    PAIRS_ADDR = 0x58000800,
    BUDGET_ADDR = 0x58001000,
    FAULT_ADDR = 0x58002000,
    PEND_ADDR = 0x58003000,
    CB_ADDR = 0x58004000,	/* rec_cb */
    T1_FAIL_ADDR = 0x58006000,	/* rec_t1_fail */
    JRC_ADDR = 0x58008000,	/* rec_jrc */
    RCNT_ADDR = 0x58009000,	/* rcnts */
    DIVTAB_ADDR = 0x5800a000,	/* gte_divider_tab */
    CODEBITS_ADDR = 0x58010000,	/* rec.code_bits, RAM_WORDS / 8 bytes */
#ifndef RV32REC_TEST_TICK_ADDR
#define RV32REC_TEST_TICK_ADDR 0x58030000
#endif
    TICK_ADDR = RV32REC_TEST_TICK_ADDR,	/* rec_tick */
    BIOS_ADDR = 0x61000000,
    RLUT_ADDR = 0x70000000,
    WLUT_ADDR = 0x70008000,
};
/* Helper slots at HELPER_ADDR: load 0-4, store 5-7, COP2 8-11, LWC2 and
   SWC2 12-13, SWL and SWR 14-15, loop fast-forward 16, slow path builder
   17 */
enum { HELPERS = 17, HELPER_FF = 16, HELPER_BUILD = 17 };
/* Slow paths built on first use (env.lazy; RV32REC_TEST_LAZY=0 in the
   environment turns it off) */
static int lazy_on = 1;
/* NCLIP in generated code (env.gte_nclip; RV32REC_TEST_NCLIP=0 turns it
   off) */
static int nclip_on = 1;
/* RTPS sf = 1, lm = 0 in its routine (env.gte_rtps; RV32REC_TEST_RTPS=0
   turns it off) */
static int rtps_on = 1;
/* The RTPS routine's instructions and model cycles (1 per instruction,
   +1 for a use of the load or multiply just before, +2 per taken branch,
   jal and ret, +5 per other jalr), without its handler calls */
static u64 rtps_ins, rtps_cyc;
/* The same for runs without a handler call, and those runs */
static u64 rtps_fast_ins, rtps_fast_cyc, rtps_fast_runs;
static u64 rtps_run_ins, rtps_run_cyc;
static int rtps_run_handler;
/* Slow paths built: the last stub entry and path, the deepest nesting;
   a hook that the next helper call runs after the helper */
static u32 last_stub, last_path;
/* The first stub whose access left to the dispatcher, and its site */
static u32 retry_stub, retry_pc;
static unsigned retry_dload;
static struct rv32rec_desc retry_desc;
static int build_depth_max;
static void (*nest_hook)(void);

/* Timer reads in generated code (env.rcnts) */
static int rcnt_on = 1;

/* Guest RAM as seen by generated code; exercise a nonzero low part. */
static u32 ram_addr = 0x60000484;
#define RAM_ADDR ram_addr
/* psxH; T1 runs put the scratchpad across a host page end */
static u32 hw_addr = 0x62000000;
#define HW_ADDR hw_addr
extern int rv32rec_tail_far;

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
static unsigned gte_direct_calls;
/* Handler calls from the DPCS routine (FC out of range) */
static unsigned dpcs_handler_calls, gpf_handler_calls;
static int gpf_on = 1;
static int dcpl_on = 1;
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
/* stall_add calls (MFHI and MFLO stalls), and calls of routines that
   set the budget after moving the cycle count */
static unsigned stall_add_calls, stall_moves;
/* rv32rec_tick_on of the cases with ticks: 1, or 2 (stalls to s3) */
static int tick_mode = 2;

/* The slots and pushes under psxRegs (sp-based state) */
#define LOW_ADDR (REGS_ADDR - RV32REC_SLOTS - RV32REC_LOW)
#define GTE_KNOWN_ADDR (REGS_ADDR + (u32)RV32REC_KNOWN_AT)
static u8 low_area[RV32REC_SLOTS + RV32REC_LOW] __attribute__((aligned(16)));

/* sp of C: 16-byte aligned in the C stack */
static int c_sp_ok(u32 sp)
{
    return !(sp & 15) && sp - STACK_ADDR <= 256;
}

/* Each value generated code gives sp: 16-byte aligned, and the C stack or
   the slots with the area under them, keeping RV32REC_IRQ_ROOM bytes
   below (an interrupt frame goes below sp at any point, so no partial
   value may be there) */
static int sp_ok(u32 sp)
{
    return c_sp_ok(sp) || (!(sp & 15) && sp - (LOW_ADDR + RV32REC_IRQ_ROOM)
                                             <= RV32REC_LOW - RV32REC_IRQ_ROOM);
}

/* Generated code outside blocks never builds sp with LUI or AUIPC: from
   the stub to the end of the shared routines */
static void check_sp_writes(void)
{
    const u8 *p = code_buf, *end = rec.code_start;
    unsigned n = 0;

    while (p + 2 <= end) {
        u32 w = p[0] | (u32)p[1] << 8;

        if ((w & 3) == 3) {
            w |= (u32)p[2] << 16 | (u32)p[3] << 24;
            assert(!(((w & 0x7f) == 0x37 || (w & 0x7f) == 0x17) && (w >> 7 & 31) == 2));
            p += 4;
        } else
            p += 2;
        n++;
    }
    assert(n > 100);
}

static u8 *mapped(u32 addr, unsigned size, u32 stack[64])
{
    if (addr >= BLOCKS_ADDR && addr - BLOCKS_ADDR <= RAM_WORDS * 4 - size)
        return (u8 *)rec.blocks + (addr - BLOCKS_ADDR);
    if (addr >= PAGES_ADDR && addr - PAGES_ADDR <= PAGES - size)
        return rec.page_code + (addr - PAGES_ADDR);
    if (addr >= PAIRS_ADDR && addr - PAIRS_ADDR <= PAGES - size)
        return rec.page_pair + (addr - PAIRS_ADDR);
    if (addr >= CODEBITS_ADDR && addr - CODEBITS_ADDR <= RAM_WORDS / 8 - size)
        return (u8 *)rec.code_bits + (addr - CODEBITS_ADDR);
    if (addr >= TICK_ADDR && addr - TICK_ADDR <= sizeof(rec_tick) - size)
        return (u8 *)&rec_tick + (addr - TICK_ADDR);
    if (addr >= JRC_ADDR && addr - JRC_ADDR <= sizeof(rec_jrc) - size)
        return (u8 *)&rec_jrc + (addr - JRC_ADDR);
    if (addr >= BUDGET_ADDR && addr - BUDGET_ADDR <= sizeof(rec_budget) - size)
        return (u8 *)&rec_budget + (addr - BUDGET_ADDR);
    if (addr >= cb_addr && addr - cb_addr <= sizeof(rec_cb) - size)
        return (u8 *)&rec_cb + (addr - cb_addr);
    if (addr >= FAULT_ADDR && addr - FAULT_ADDR <= sizeof(rec_fault) - size)
        return (u8 *)&rec_fault + (addr - FAULT_ADDR);
    if (addr >= PEND_ADDR && addr - PEND_ADDR <= sizeof(rec_pend) - size)
        return (u8 *)rec_pend + (addr - PEND_ADDR);
    /* rv32rec_gte_known, rv32rec_gte_unr after psxRegs */
    if (addr >= GTE_KNOWN_ADDR && addr - GTE_KNOWN_ADDR <= 8 - size)
        return (u8 *)(addr - GTE_KNOWN_ADDR < 4 ? &rv32rec_gte_known : &rv32rec_gte_unr)
            + (addr & 3);
    if (addr >= DIVTAB_ADDR && addr - DIVTAB_ADDR <= 0x101 - size)
        return (u8 *)gte_divider_tab + (addr - DIVTAB_ADDR);
    if (addr >= RCNT_ADDR && addr - RCNT_ADDR <= 4 * sizeof(Rcnt) - size)
        return (u8 *)rcnts + (addr - RCNT_ADDR);
    if (addr >= T1_FAIL_ADDR && addr - T1_FAIL_ADDR <= sizeof(rec_t1_fail) - size)
        return (u8 *)rec_t1_fail + (addr - T1_FAIL_ADDR);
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
    if (addr >= LOW_ADDR && addr - LOW_ADDR <= sizeof(low_area) - size)
        return low_area + addr - LOW_ADDR;
    assert(addr >= STACK_ADDR && addr - STACK_ADDR <= 256 - size);
    return (u8 *)stack + addr - STACK_ADDR;
}

/* The lookup's contract: a RAM target in KUSEG, KSEG0 or KSEG1 (8 MiB of
   mirrors) above the BIOS call words, not the HLE vsync check, whose
   RAM word has a block of that very pc */
static u32 jlook_expect(u32 pc)
{
    u32 seg = pc >> 29, phys = pc & 0x1fffffff, word = (pc & 0x1fffff) >> 2, body;

    if ((seg != 0 && seg != 4 && seg != 5) || phys >= 0x800000 || word <= 0xc0 / 4
        || pc == psxRegs.biosBranchCheck)
        return 0;
    body = rd32(mapped(BLOCKS_ADDR + 4 * word, 4, NULL));
    if (!body || rd32(mapped(body - RV32REC_BODY, 4, NULL)) != pc)
        return 0;
    return body - RV32REC_BODY + RV32REC_CHECK;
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
static const u8 helper_call[HELPERS] = {
    RV32_CALL_LOAD, RV32_CALL_LOAD, RV32_CALL_LOAD, RV32_CALL_LOAD, RV32_CALL_LOAD,
    RV32_CALL_STORE, RV32_CALL_STORE, RV32_CALL_STORE,
    RV32_CALL_MFC2, RV32_CALL_MFC2, RV32_CALL_MTC2, RV32_CALL_MTC2,
    RV32_CALL_LWC2, RV32_CALL_SWC2, RV32_CALL_PARTIAL, RV32_CALL_PARTIAL, RV32_CALL_FF,
};
/* Fixed guest registers (v0 v1 a0 a1 t0) and their host registers */
static const u8 home_guest[] = { 2, 3, 4, 5, 8 };
static const u8 home_host[] = { 9, 22, 23, 25, 27 };
#define HOME_REGS 0x0ac00200u
static psxRegisters contract_regs;
static unsigned contract_calls[RV32_CALL_COUNT];
/* JR/JALR lookups (RV32_CALL_JLOOK) that found a block, and that did not */
static unsigned jlook_hits, jlook_misses;
/* Stall checks generated code makes in place (rv32rec_phase_hook): their
   addresses and kinds, and runs as RV32_CALL_STALL or _STALL_CMD */
extern void (*rv32rec_phase_hook)(const void *p, int cmd, int reg);
static u32 phase_pc[1024];
static u8 phase_cmd[1024], phase_reg[1024];
static unsigned phase_n;
static unsigned phase_calls[2];
/* The last STALL call: gteBusyCycle before it minus after it (the cycle) */
static u32 stall_busy_in;
static s32 stall_left;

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

/* PIE (TRM v0.7 4.7) as the GTE routines use it: ZERO.XACC,
   VMULAS.S16.XACC, SRS.S.XACC (sat 1, rm 0 = FLOOR), ZERO.Q, MOVI.16.Q
   and VLD.L.64.IP. Registers are x8-x15, x24-x31. */
static u8 pie_q[8][16];
static s64 pie_xacc;
/* Nonzero: each entry finds q4-q7 changed, as C between runs may leave
   them (small values in lanes 0-2) */
static int pie_scramble;

static u32 pie_reg(u32 w, int at)
{
    return (w >> (at + 3) & 1) << 4 | 8 | (w >> at & 7);
}

static u32 insn_writes(u32 w)
{
    switch (w & 127) {
    case 0x13: case 0x33: case 0x37: case 0x17: case 0x03: case 0x6f: case 0x67:
        return 1u << (w >> 7 & 31) & ~1u;
    case 0x1b:
        /* SRS.S.XACC writes rd */
        return (w & ~0x78780u) == 0x9890201bu ? 1u << pie_reg(w, 7) : 0;
    case 0x1f:
        /* VLD.L.64.IP updates rs1 */
        return 1u << pie_reg(w, 15);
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
    /* With ticks, whole instructions of tick_st each */
    if (c->n == RV32_N_TOTAL) {
        assert(!((x[c->count] - x[19]) % rec.env.tick_st));
        assert((x[c->count] - x[19]) / rec.env.tick_st - 1 < 2 * RV32REC_BLOCK_INSNS);
    } else if (c->n == RV32_N_PENDING) {
        assert(!(x[c->count] % rec.env.tick_st));
        assert(x[c->count] / rec.env.tick_st - 1 < 2 * RV32REC_BLOCK_INSNS);
    }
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
    case RV32_RES_TARGET:
        d &= ~(1u << 15);
        break;
    }
    /* s4 holds the new budget */
    if (c->flags & RV32_CF_SETS_BUDGET)
        d &= ~(1u << 20);
    /* s3 holds the count with the stall (rv32rec_tick.add) */
    if (call == RV32_CALL_STALL || call == RV32_CALL_STALL_CMD || call == RV32_CALL_STALL_ADD)
        d &= ~(1u << 19);
    if (call == RV32_CALL_RESIDENT)
        d &= ~(1u << 19 | 1u << 20 | 1u << 9);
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

/* The handler generated code calls, for checks: rv32rec_gte.c's, else the
   one gteDispatch() runs */
static gte_handler *gte_expect(u32 code)
{
    gte_handler *h = rv32rec_gte_handler(code);

    if (!h)
        h = gteGetHandler(code);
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

/* gte_handler_nf_addr() the same way; 0 for none */
static u32 test_gte_handler_nf(u32 code)
{
    gte_handler *h = gte_select_nf(code);
    unsigned i = 0;

    if (!h)
        return 0;
    while (i < gte_nh && gte_h[i] != h)
        i++;
    if (i == gte_nh) {
        assert(gte_nh < sizeof(gte_h) / sizeof(*gte_h));
        gte_h[gte_nh++] = h;
    }
    return GTE_H_ADDR + 4 * i;
}

/* Flagless commands (env.gte_handler_nf; RV32REC_TEST_NF=0 turns them
   off): each also runs its full handler on a copy of the state before it;
   every word but FLAG must match at once, and until the next command
   writes FLAG nothing may read FLAG, call a helper or leave generated
   code (nf_pending). */
static int nf_on = 1, nf_pending;
static unsigned gte_nf_calls, mvmva_handler_calls;

static void nf_observed(const char *what)
{
    if (nf_pending) {
        fprintf(stderr, "dead FLAG observed: %s\n", what);
        abort();
    }
}

static gte_handler *gte_h_at(u32 addr)
{
    assert(!(addr & 3) && addr - GTE_H_ADDR < 4 * gte_nh);
    return gte_h[(addr - GTE_H_ADDR) / 4];
}

/* Entries at routine copies in code regions, and those from code in
   another region */
static unsigned copy_entries, copy_far;
extern int rv32rec_md_add;

/* The region whose copy or code holds code address a, or -1 */
static int region_of(u32 a, int copy)
{
    for (u32 r = 0; r < rec.regions; r++) {
        u32 lo = code_addr(copy ? region_start(r) : region_code(r));
        u32 hi = copy ? lo + rec.copy_size : code_addr(region_limit(r));

        if (a - lo < hi - lo)
            return r;
    }
    return -1;
}

/* Whether pc is in slow_build, in the shared code or a copy */
static int in_slow_build(u32 pc)
{
    for (u32 r = 0; rec.copy_size && r < rec.regions; r++)
        if (pc - code_addr(region_start(r)) < rec.copy_size) {
            pc = rec.env.shared + (pc - code_addr(region_start(r)));
            break;
        }
    return rec.env.slow_build && pc - rec.env.slow_build
        < rec.env.shared + (rec.copy_size ? rec.copy_size : rec.env.shared_size)
        - rec.env.slow_build;
}

/* Whether pc saves registers that may be dead: slow_build, the NCLIP
   routine (its handler path saves the pool), which comes right before it,
   or the DPCS routine (the same), last in the shared code */
/* FLAG as generated code addresses it, from sp */
#define FLAG_SP ((u32)offsetof(psxRegisters, CP2C.r[31]) + RV32REC_SLOTS)

static int saves_regs(u32 pc)
{
    if (in_slow_build(pc))
        return 1;
    /* The island exit keeps the pool for a resume. */
    if (pc - (rec.code_addr + rv32rec_resume_save)
        < rv32rec_resume_body - rv32rec_resume_save)
        return 1;
    for (u32 r = 0; rec.copy_size && r < rec.regions; r++)
        if (pc - code_addr(region_start(r)) < rec.copy_size) {
            pc = rec.env.shared + (pc - code_addr(region_start(r)));
            break;
        }
    /* The C call routines pass the function and return registers on. */
    if (pc - rec.env.c_call < rec.env.spad_load[0] - rec.env.c_call)
        return 1;
    if (rec.env.rtps && rec.env.rtps < rec.env.nclip
        && pc - rec.env.rtps < rec.env.nclip - rec.env.rtps)
        return 1;
    if (rec.env.dpcs[0] && pc - rec.env.dpcs[0]
        < rec.env.shared + rec.env.shared_size - rec.env.dpcs[0])
        return 1;
    if (rec.env.gpf[0] && pc - rec.env.gpf[0]
        < rec.env.shared + rec.env.shared_size - rec.env.gpf[0])
        return 1;
    return rec.env.nclip && rec.env.nclip < rec.env.slow_build
        && pc - rec.env.nclip < rec.env.slow_build - rec.env.nclip;
}

/* The check entry of the block at guest pc (RAM word of pc), when that
   block's pc is pc; else 0 */
static u32 jlook_expect(u32 pc);

/* The generated routine at pc, or -1 */
static int routine_at(u32 pc)
{
    /* A copy at a region start stands for the routine in the shared
       code. */
    for (u32 r = 0; rec.copy_size && r < rec.regions; r++)
        if (pc - code_addr(region_start(r)) < rec.copy_size) {
            pc = rec.env.shared + (pc - code_addr(region_start(r)));
            copy_entries++;
            break;
        }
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
    if (pc == rec.env.stall_add)
        return RV32_CALL_STALL_ADD;
    if (rec.env.nclip && pc == rec.env.nclip)
        return RV32_CALL_NCLIP;
    for (unsigned k = 0; k < 16; k++)
        if (rec.env.mvmva[k] && pc == rec.env.mvmva[k])
            return RV32_CALL_MVMVA;
    for (unsigned k = 0; k < 2; k++)
        if (rec.env.rtpt[k] && pc == rec.env.rtpt[k])
            return RV32_CALL_RTPT;
    if (rec.env.rtps && pc == rec.env.rtps)
        return RV32_CALL_RTPS;
    for (unsigned k = 0; k < 2; k++)
        if (rec.env.dpcs[k] && pc == rec.env.dpcs[k])
            return RV32_CALL_DPCS;
    for (unsigned k = 0; k < 2; k++)
        if (rec.env.dcpl[k] && pc == rec.env.dcpl[k])
            return RV32_CALL_DCPL;
    for (unsigned k = 0; k < 2; k++)
        if (rec.env.gpf[k] && pc == rec.env.gpf[k])
            return RV32_CALL_GPF;
    if (rec.env.resident && pc == rec.env.resident)
        return RV32_CALL_RESIDENT;
    if (rec.env.jlook && pc == rec.env.jlook)
        return RV32_CALL_JLOOK;
    return -1;
}

/* Runs the shared entry with the RV32 subset that the generator emits;
   fallback calls the real wrapper. Instructions are fetched as halfwords.
   Returns a0 and a1 as a 64-bit value. */
static u32 fix_watch[4], fix_seen[4];
/* Compressed instructions in blocks (env.rvc), and how many ran */
static int rvc_on = 1;
static u64 rvc_steps;

/* Called at each entry to generated code, or NULL */
static void (*enter_hook)(void);
/* mv a1/t0, rs run in block code: an address copied before use; li a2
   (x28) there: a helper argument set before the slow path */
static unsigned addr_copies, a2_sets;
/* The body of that entry */
static u8 *sim_body;
/* Called before each slow path build, or NULL */
static void (*build_hook)(void);

/* The stub entry sim_enter() starts at: 0 or the callback entry */
static u32 sim_entry;

static u64 sim_enter(psxRegisters *regs, void *body, s32 budget, u32 tg, u32 tm, u32 s3)
{
    /* The entry's frame, and slow_build's below it */
    u32 x[32] = {0}, stack[64] = {0}, pc = CODE_ADDR + sim_entry;
    unsigned steps = 0;

    /* Small rows, so that a stale use stays on the routine's own path */
    for (unsigned b = 0; pie_scramble && b < 32; b++) {
        s16 v = b % 8 < 3 ? (s16)((pie_scramble += 0x9d) & 0x1ff) : 0;

        memcpy(pie_q[4 + b / 8] + 2 * (b % 8), &v, 2);
    }
    /* Dead registers; the generated routine running, its return address
       and the registers at its call */
    u32 dead = 0, called = 0, rt_ra = 0, rt_x[32], rt_dead = 0;
    int rt = -1;

    sim_body = body;
    if (enter_hook)
        enter_hook();

    assert(regs == &psxRegs);
    /* No generated code runs after a failed link publication. */
    assert(!rec.failed);
    x[2] = STACK_ADDR + sizeof(stack);
    x[8] = 0x12345678;
    x[9] = 0x9abcdef0;
    x[10] = REGS_ADDR;
    x[11] = code_addr(body);
    x[12] = budget;
    x[13] = tg;
    x[14] = tm;
    x[15] = s3;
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
        for (unsigned k = 0; k < phase_n; k++)
            if (pc == phase_pc[k]) {
                /* As the routine leaves it: 0 after a stall, else busy - now */
                phase_calls[phase_cmd[k]]++;
                if (!phase_cmd[k])
                    stall_left = (s32)x[phase_reg[k]] < 0 ? (s32)x[phase_reg[k]] : 0;
            }
        if (pc == HELPER_ADDR + 16 * HELPER_FF) {
            /* The loop fast-forward */
            assert(x[10] == REGS_ADDR && c_sp_ok(x[2]));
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
        if (pc == HELPER_ADDR + 16 * HELPER_BUILD) {
            /* slow_build calls the builder; it restores the registers. */
            assert(c_sp_ok(x[2]));
            next = x[1];
            if (rec_depth > build_depth_max)
                build_depth_max = rec_depth;
            last_stub = x[10] - 4;
            stale_stub = last_stub;
            stale_host = code_buf + (last_stub - CODE_ADDR);
            memcpy(stale_old, stale_host, 8);
            in_build = publish_failed;
            if (build_hook)
                build_hook();
            x[10] = last_path = rec_slow_build(x[10],
                (const u32 *)mapped(x[11], 64, stack));
            in_build = 0;
            if (!last_path && !retry_stub) {
                unsigned pending, dword;

                retry_stub = last_stub;
                rv32rec_slow_site(code_buf + (last_stub - CODE_ADDR), &retry_pc,
                    &pending, &retry_dload, &dword);
                rv32rec_desc_read(code_buf + (last_stub - CODE_ADDR), &retry_desc);
            }
            for (unsigned r = 1; r < 32; r++)
                if (RV32_CLOBBER_C >> r & 1 && r != 10)
                    x[r] = 0xdeadbeef;
            pc = next;
            called = 0;
            continue;
        }
        if (pc - GTE_H_ADDR < 4 * gte_nh) {
            /* A GTE handler that generated code calls */
            gte_handler *h = gte_h_at(pc);
            /* The MVMVA routine's slow tail runs gte.c's MVMVA for any
               fields */
            int generic = rt == RV32_CALL_MVMVA && h == gte_select(0x4a000012 | 3u << 17);
            int nf = !generic && h != gte_expect(x[11]);

            assert(x[10] == REGS_ADDR + offsetof(psxRegisters, CP2) && c_sp_ok(x[2]));
            assert(!nf || h == gte_select_nf(x[11]));
            next = x[1];
            contract_enter(RV32_CALL_GTE_H, x);
            /* A command writes FLAG. */
            nf_pending = 0;
            if (nf) {
                psxCP2Regs ref = psxRegs.CP2;

                gte_expect(x[11])(&ref, x[11]);
                h(&psxRegs.CP2, x[11]);
                for (unsigned r = 0; r < 32; r++)
                    assert(psxRegs.CP2D.r[r] == ref.CP2D.r[r]
                        && (r == 31 || psxRegs.CP2C.r[r] == ref.CP2C.r[r]));
                nf_pending = 1;
                gte_nf_calls++;
            } else
                h(&psxRegs.CP2, x[11]);
            contract_leave(RV32_CALL_GTE_H);
            gte_calls += rt != RV32_CALL_RTPS && rt != RV32_CALL_MVMVA && rt != RV32_CALL_RTPT
                && rt != RV32_CALL_DPCS && rt != RV32_CALL_DCPL && rt != RV32_CALL_GPF;
            rtps_run_handler |= rt == RV32_CALL_RTPS;
            gte_direct_calls++;
            mvmva_handler_calls += rt == RV32_CALL_MVMVA;
            dpcs_handler_calls += rt == RV32_CALL_DPCS || rt == RV32_CALL_DCPL;
            gpf_handler_calls += rt == RV32_CALL_GPF;
            for (unsigned r = 1; r < 32; r++)
                if (RV32_CLOBBER_C >> r & 1)
                    x[r] = 0xdeadbeef;
            dead |= contract_dead(RV32_CALL_GTE_H, RV32_CLOBBER_C, 0);
            pc = next;
            called = 0;
            continue;
        }
        if (pc >= HELPER_ADDR && pc < HELPER_ADDR + 16 * HELPER_FF)
            nf_observed("helper call");
        if (pc >= HELPER_ADDR && pc < HELPER_ADDR + 16 * HELPER_FF) {
            unsigned k = (pc - HELPER_ADDR) / 16;

            if (k < 8)
                helper_calls++;
            else if (k < 12)
                cop2_calls++;
            else if (k < 14)
                cop2_mem_calls++;
            else
                partial_calls++;
            assert(x[10] == REGS_ADDR && c_sp_ok(x[2]));
            next = x[1];
            contract_enter(helper_call[k], x);
            value = k < 5 ? load_fns[k](&psxRegs, x[11], x[12])
                : k < 8 ? (u32)store_fns[k - 5](&psxRegs, x[11], x[12], x[13])
                : k < 12 ? cop2_fns[k - 8](&psxRegs, x[11], x[12], x[13])
                : k < 14 ? (u32)(k < 13 ? cop2_lwc2 : cop2_swc2)(&psxRegs, x[11], x[12], x[13])
                : (u32)(k < 15 ? store_swl : store_swr)(&psxRegs, x[11], x[12], x[13]);
            contract_leave(helper_call[k]);
            if (nest_hook) {
                void (*h)(void) = nest_hook;

                nest_hook = NULL;
                h();
            }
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
            if (rv32_contract[rt].flags & RV32_CF_SETS_BUDGET) {
                /* The budget word is current, and s4 is it. */
                assert(budget_ok() && (s32)x[20] == rec_budget);
                /* The stall went to the cycle count, or to s3 */
                assert(x[19] == rt_x[19] || (rec_tick.add && psxRegs.cycle == contract_regs.cycle
                                             && !((x[19] - rt_x[19]) & ((1u << rec_tick.sh) - 1))));
                stall_moves += psxRegs.cycle != contract_regs.cycle || x[19] != rt_x[19];
            }
            if (rt == RV32_CALL_STALL)
                stall_left = (s32)(stall_busy_in - psxRegs.gteBusyCycle);
            /* The NCLIP routine restores the pool registers it saved
               around the handler, dead or not; so do the GTE routines. */
            if (rt == RV32_CALL_NCLIP || rt == RV32_CALL_RTPS || rt == RV32_CALL_MVMVA || rt == RV32_CALL_RTPT
                || rt == RV32_CALL_DPCS || rt == RV32_CALL_DCPL || rt == RV32_CALL_GPF)
                dead = rt_dead;
            if (rt == RV32_CALL_RTPS && !rtps_run_handler) {
                rtps_fast_ins += rtps_ins - rtps_run_ins;
                rtps_fast_cyc += rtps_cyc - rtps_run_cyc;
                rtps_fast_runs++;
            }
            dead |= contract_dead(rt, rv32_contract[rt].clobber, hit);
            /* The lookup's result is written on every path */
            if (rv32_contract[rt].result == RV32_RES_TARGET)
                dead &= ~(1u << 15);
            if (rt == RV32_CALL_JLOOK) {
                jlook_hits += x[15] != 0;
                jlook_misses += x[15] == 0;
                /* The check entry of the target's block, or 0 */
                assert(x[15] == jlook_expect(x[18]));
            }
            rt = -1;
        }
        if (called) {
            int r = routine_at(pc);

            called = 0;
            if (r >= 0) {
                int cr = rec.copy_size ? region_of(pc, 1) : -1;

                if (cr >= 0 && region_of(x[1], 0) >= 0 && cr != region_of(x[1], 0))
                    copy_far++;
                assert(rt < 0);
                rt = r;
                rt_ra = x[1];
                rt_dead = dead;
                memcpy(rt_x, x, sizeof(rt_x));
                contract_calls[r]++;
                stall_add_calls += r == RV32_CALL_STALL_ADD;
                if (r == RV32_CALL_STALL)
                    stall_busy_in = psxRegs.gteBusyCycle;
                /* The RTPS routine runs the command (its handler path
                   too, counted once). */
                if (r == RV32_CALL_RTPS || r == RV32_CALL_MVMVA || r == RV32_CALL_RTPT
                    || r == RV32_CALL_DPCS || r == RV32_CALL_DCPL || r == RV32_CALL_GPF) {
                    gte_calls++;
                    nf_pending = 0;
                    rtps_run_ins = rtps_ins;
                    rtps_run_cyc = rtps_cyc;
                    rtps_run_handler = 0;
                }
                contract_regs = psxRegs;
            }
        }
        assert(!(pc & 1) && pc >= CODE_ADDR);
        assert(pc - CODE_ADDR + 2 <= sizeof(code_buf));
        w = code_buf[pc - CODE_ADDR] | (u32)code_buf[pc - CODE_ADDR + 1] << 8;
        if ((w & 3) == 3) {
            assert(pc - CODE_ADDR + 4 <= sizeof(code_buf));
            w = rd32(code_buf + (pc - CODE_ADDR));
        }
        if (stale_view && stale_code && pc - stale_stub < 8
            && (u8 *)code_buf + (pc - CODE_ADDR) >= stale_code
            && (u8 *)code_buf + (pc - CODE_ADDR) < stale_code + stale_size
            && stale_word((pc - stale_stub) / 4))
            w = stale_old[(pc - stale_stub) / 4];
        /* A stub's descriptor never runs. */
        assert(!stale_view || !stale_stub || pc - stale_stub - RV32REC_STUB_BYTES >= 4);
        len = 4;
        if ((w & 3) != 3) {
            /* RVC: run the 32-bit form it stands for */
            w = rv32rec_rvc_expand(w);
            assert(w);
            len = 2;
            rvc_steps++;
        }
        /* A stall that a block adds to s3 in line (rv32rec_tick.add):
           add s3, s3, t1, outside the shared routines */
        if (rec_tick.add && rt < 0 && w == 0x00f989b3) {
            stall_add_calls++;
            stall_moves++;
        }
        /* Branches that compare with P1 (x7) see the scratchpad tag. */
        if ((w & 0x7f) == 0x63 && (w >> 20 & 31) == RV32_P1)
            assert(x[RV32_P1] == RV32_SPAD_TAG);
        /* The C call stubs set P1 (x7, the scratchpad tag) again after the
           call. */
        if (w == (RV32_SPAD_TAG | RV32_P1 << 7 | 0x37))
            dead &= ~(1u << RV32_P1);
        /* slow_build and the NCLIP routine save and restore registers that
           may be dead. */
        if (!saves_regs(pc)) {
            u32 mv_rs = (w & 0xfff0707f) == 0x00000013 ? w >> 15 & 31
                : (w & 0xfe0ff07f) == 0x00000033 ? w >> 20 & 31 : 0;

            /* A move of a dead register (addi rd, rs, 0 or add rd, x0, rs)
               keeps it dead in rd: saving it is no read. */
            if (mv_rs && (dead >> mv_rs & 1) && (w >> 7 & 31)) {
                dead |= 1u << (w >> 7 & 31);
                goto moved;
            }
            if (insn_reads(w) & dead & ~1u) {
                fprintf(stderr, "dead register read at %08x: %08x (dead %08x)\n", pc, w, dead);
                abort();
            }
            dead &= ~insn_writes(w);
        }
moved:
        /* NCLIP in generated code: its one store of FLAG = 0 counts as a
           command run */
        if (rt == RV32_CALL_NCLIP && len == 4
            && w == ((FLAG_SP >> 5) << 25 | 2u << 15 | 2u << 12 | (FLAG_SP & 31) << 7 | 0x23)) {
            gte_calls++;
            nf_pending = 0;
        }
        /* jalr or jal with rd = ra */
        called = ((w & 127) == 0x67 || (w & 127) == 0x6f) && (w >> 7 & 31) == 1;
        op = w & 127;
        rd = w >> 7 & 31;
        f3 = w >> 12 & 7;
        rs1 = w >> 15 & 31;
        rs2 = w >> 20 & 31;
        imm = sext(w >> 20, 12);
        next = pc + len;
        if (((op == 0x13 && !f3 && !imm && rs1)
             || (op == 0x33 && !f3 && !(w >> 25) && !rs1 && rs2))
            && (rd == 11 || rd == 14) && region_of(pc, 0) >= 0)
            addr_copies++;
        if (op == 0x13 && !f3 && !rs1 && rd == 28 && region_of(pc, 0) >= 0)
            a2_sets++;
        switch (op) {
        case 0x13:
            switch (f3) {
            case 0: x[rd] = x[rs1] + imm; break;
            case 1:
                if (w >> 20 == 0x604 || w >> 20 == 0x605) {	/* SEXT.B, SEXT.H */
                    x[rd] = w >> 20 & 1 ? (u32)(s16)x[rs1] : (u32)(s8)x[rs1];
                    break;
                }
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
                if (w >> 20 == 0x698) {	/* REV8 */
                    x[rd] = __builtin_bswap32(x[rs1]);
                    break;
                }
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
            /* SH1ADD-SH3ADD, ANDN, ORN, XNOR, MIN(U), MAX(U), ZEXT.H */
            if (w >> 25 == 0x10 && (f3 == 2 || f3 == 4 || f3 == 6)) {
                x[rd] = (x[rs1] << (f3 >> 1)) + value;
                break;
            }
            if (w >> 25 == 0x20 && (f3 == 4 || f3 == 6 || f3 == 7)) {
                x[rd] = f3 == 7 ? x[rs1] & ~value : f3 == 6 ? x[rs1] | ~value : ~(x[rs1] ^ value);
                break;
            }
            if (w >> 25 == 5 && f3 >= 4) {
                u32 lt = f3 & 1 ? x[rs1] < value : (s32)x[rs1] < (s32)value;

                x[rd] = (f3 < 6) == lt ? x[rs1] : value;
                break;
            }
            if (w >> 25 == 4 && f3 == 4 && rs2 == 0) {
                x[rd] = x[rs1] & 0xffff;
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
            if (addr == REGS_ADDR + offsetof(psxRegisters, CP2C.r[31]))
                nf_observed("FLAG load");
            /* lbu t0, 0(t0): a guard's pair tag (page_pair) or a
               store's page tag (page_code) */
            if (f3 == 4 && rd == 5 && rs1 == 5 && !imm)
                assert(addr - PAGES_ADDR < PAGES || addr - PAIRS_ADDR < PAGES);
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
        case 0x1b: case 0x1f: {
            u32 ra = pie_reg(w, 15), rd_ = pie_reg(w, 7);

            if (w == 0x1b)
                pie_xacc = 0;
            else if ((w & 0x03ffffff) == 0x02a3a01b) {
                const s16 *qa = (const s16 *)pie_q[w >> 29], *qb = (const s16 *)pie_q[w >> 26 & 7];
                s64 t = pie_xacc;

                for (int k = 0; k < 8; k++)
                    t += (s32)qa[k] * qb[k];
                pie_xacc = t > 549755813887LL ? 549755813887LL : t < -549755813888LL ? -549755813888LL : t;
            } else if ((w & ~0x78780u) == 0x9890201b) {
                s64 t = pie_xacc >> (x[ra] & 63);

                pie_xacc = t;
                x[rd_] = (u32)(t > 0x7fffffff ? 0x7fffffff : t < -0x80000000LL ? 0x80000000u : (u32)t);
            } else if ((w & ~0x380u) == 0x101b)
                memset(pie_q[w >> 7 & 7], 0, 16);
            else if ((w & ~(7u << 26 | 0x78000 | 0x780)) == 0x00d0201b)
                memcpy(pie_q[w >> 26 & 7] + 2 * (w >> 7 & 15), &x[ra], 2);
            else if ((w & ~(15u << 26 | 1u << 23 | 0x78000 | 7 << 10 | 7 << 7)) == 0x0360001f) {
                s32 i = (s8)((w >> 26 & 15) << 4 | (w >> 23 & 1) << 3 | (w >> 7 & 7));

                addr = x[ra];
                /* 8-byte aligned (no misaligned PIE access in the routines) */
                assert(!(addr & 7));
                memcpy(pie_q[w >> 10 & 7], mapped(addr, 4, stack), 4);
                memcpy(pie_q[w >> 10 & 7] + 4, mapped(addr + 4, 4, stack), 4);
                x[ra] = addr + 8 * i;
            } else {
                fprintf(stderr, "unsupported PIE instruction: %08x\n", w);
                abort();
            }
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
        if (insn_writes(w) >> 2 & 1)
            assert(sp_ok(x[2]));
        if (rt == RV32_CALL_RTPS) {
            static u32 slow_rd;

            rtps_ins++;
            rtps_cyc += 1 + (slow_rd && (insn_reads(w) >> slow_rd & 1));
            slow_rd = op == 0x03 || (op == 0x33 && w >> 25 == 1 && f3 < 4) ? rd : 0;
            if ((op == 0x63 && next != pc + len) || op == 0x6f)
                rtps_cyc += 2;
            else if (op == 0x67)
                rtps_cyc += rs1 == 1 && !rd ? 2 : 5;
        }
        pc = next;
    }
    nf_observed("exit");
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

/* Region size for jit_setup() in KiB, 0 for one region
   (RV32REC_TEST_REGION_KB in the environment) */
static u32 test_region_kb;

/* Callback entries with a nonzero s3 (ticks: subCycle >> q) */
static unsigned tick_cb_s3;

static u64 sim_enter_cb(psxRegisters *regs, void *body, s32 budget, u32 tg, u32 tm, u32 s3)
{
    u64 r;

    tick_cb_s3 += s3 != 0;
    /* rv32rec_cb.last starts at the entry's s3 */
    if (rec_tick.on && s3)
        assert((u32)rec_cb.last == s3);
    sim_entry = rec.cb_entry;
    r = sim_enter(regs, body, budget, tg, tm, s3);
    sim_entry = 0;
    return r;
}

/* sim_enter() with the thresholds enter() passes, the budget and the
   returned s3 in instructions (with ticks too) */
static u64 sim_run(psxRegisters *regs, void *body, s32 budget)
{
    u32 a = tick_s3(regs), st = rec.env.tick_st, n;
    u64 r = sim_enter(regs, body, rec.env.tick ? (s32)(a + budget * st) : budget,
        busy_counts(regs, regs->gteBusyCycle),
        busy_counts(regs, regs->muldivBusyCycle), a);

    if (!rec.env.tick)
        return r;
    n = (u32)(r >> 32) - a;
    assert(!(n % st));
    return (u64)(n / st) << 32 | (u32)r;
}

/* JR ra code cache ways for jit_setup(): the product default, or RV32REC_TEST_JRC */
static unsigned jrc_ways = RV32REC_JRC_WAYS;
/* Ways at every JR and JALR (env.jrc_any; RV32REC_TEST_JRC_ANY=0 for JR ra only) */
static int jrc_any = RV32REC_JRC_ANY;

/* jit_setup() makes the code with no HLE vsync check (~0); the guest's
   check address is already in psxRegs and the JIT sees it at its first
   entry */
static int jit_bios_late;

static void jit_setup(void)
{
    u32 bios_check = psxRegs.biosBranchCheck;

    if (jit_bios_late)
        psxRegs.biosBranchCheck = ~0u;
    if (jit_keep)
        jit_clear();
    else
        jit_free();
    request_syscall = exec_syscall;
    request_hle = exec_hle;
    rec.env.dirty = DIRTY_ADDR;
    for (unsigned k = 0; k < 12; k++) {
        if (k < 5)
            rec.env.load[k] = HELPER_ADDR + 16 * k;
        else if (k < 8)
            rec.env.store[k - 5] = HELPER_ADDR + 16 * k;
        else
            rec.env.cop2[k - 8] = HELPER_ADDR + 16 * k;
    }
    rec.env.gte_handler = test_gte_handler;
    rec.env.gte_cycles = gte_cycletab;
    rec.env.gte_nclip = nclip_on;
    rec.env.gte_rtps = rtps_on;
    rec.env.gte_gpf = gpf_on;
    rec.env.gte_dcpl = dcpl_on;
    rec.env.gte_divtab = DIVTAB_ADDR;
    rec.env.gte_handler_nf = nf_on ? test_gte_handler_nf : NULL;
    rec.env.rvc = rvc_on;
    rec.env.cop2_mem[0] = HELPER_ADDR + 16 * 12;
    rec.env.cop2_mem[1] = HELPER_ADDR + 16 * 13;
    rec.env.store_partial[0] = HELPER_ADDR + 16 * 14;
    rec.env.store_partial[1] = HELPER_ADDR + 16 * 15;
    rec.env.stalls = !Config.DisableStalls;
    rec.env.ff = ff_on ? HELPER_ADDR + 16 * HELPER_FF : 0;
    rec.env.lazy = lazy_on;
    rec.env.slow_build_fn = HELPER_ADDR + 16 * HELPER_BUILD;
    /* The shared stall routines store the budget there. */
    rec.env.budget = BUDGET_ADDR;
    rec.env.slots = REGS_ADDR - RV32REC_SLOTS;
    rv32rec_low = low_area;
    rec.env.cb = cb_entry_on ? cb_addr : 0;
    rec.env.gpr = (spad_first_on || rv32rec_img_on) ? (uintptr_t)psxRegs.GPR.r : 0;
    rec.env.peek_ram = peek_on ? (uintptr_t)ram : 0;
    rec.env.peek_spad = peek_on ? (uintptr_t)hw_regs : 0;
    rec.env.ram = RAM_ADDR;
    assert(code_setup(code_buf, CODE_ADDR, sizeof(code_buf)));
    /* With jit_bios_late, the code holds ~0 and psxRegs the address */
    psxRegs.biosBranchCheck = bios_check;
    rec.env.blocks = BLOCKS_ADDR;
    rec.env.page_code = PAGES_ADDR;
    rec.env.page_pair = PAIRS_ADDR;
    rec.env.code_bits = rv32rec_store_bits_on ? CODEBITS_ADDR : 0;
    /* The stub only tests it; the shared and resident routines read it */
    rec.env.tick_live = rv32rec_tick_on ? TICK_ADDR : 0;
    rec.env.tick_adds = rv32rec_tick_on > 1;
    rec.env.ram = RAM_ADDR;
    rec.env.fault = FAULT_ADDR;
    rec.env.pend = PEND_ADDR;
    rec.env.hw = HW_ADDR;
    rec.env.rcnts = rcnt_on ? RCNT_ADDR : 0;
    rec.env.t1_fail = T1_FAIL_ADDR;
    rec.env.t1_no = (uintptr_t)rec_t1_no;
    rec.env.jrc_ways = jrc_ways;
    rec.env.jrc_any = jrc_any;
    rec.env.jrc_site = JRC_ADDR;
    rec.enter = sim_enter;
    rec.enter_cb = rec.cb_entry ? sim_enter_cb : NULL;
    rec.enabled = 1;
    if (resident_test) {
        rec.env.hle = 1;
        resident_setup();
        assert(rec.env.resident);
    }
    assert(shared_setup());
    check_sp_writes();
    /* One region unless a test asks for more: tests that move code_ptr
       expect the whole buffer. */
    rec.region_size = test_region_kb ? test_region_kb << 10 : sizeof(code_buf);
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
/* T1 guard failures during the last run_check() JIT run */
static unsigned t1_run_fails;

/* exec_calls of a JIT run is n, or with every T1 guard failing, at most n
   plus the run's guard failures (each runs its access as a request) */
#define EXEC_CALLS(n)	(exec_calls == (n) \
	|| (rv32rec_t1_force && exec_calls <= (n) + t1_run_fails))

static void run_check(u32 pc, unsigned exceptions, void (*before)(void))
{
    static u8 initial[sizeof(ram)], final[sizeof(ram)], spad[0x400];
    psxRegisters expected;
    unsigned calls, hits, jumps, events, fails;
    u32 ev_cycle, ev_pc;

    /* Data the programs read. */
    memcpy(ram + 0x20000, "\x34\x12\x00\x00\x80\x7f\xff\x80", 8);
    memcpy(initial, ram, sizeof(ram));
    program_pc = pc;
    setup_program();
    exc_obs_mode = 1;
    exc_obs_n = exc_obs_at = 0;
    psxInt.Execute(&psxRegs);
    exc_obs_mode = 0;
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
    fails = rv32rec_t1_fails;
    exc_obs_mode = 2;
    rec_execute(&psxRegs);
    exc_obs_mode = 0;
    /* Every exception of the interpreter run was seen with the same tuple */
    assert(exc_obs_at == exc_obs_n);
    t1_run_fails = rv32rec_t1_fails - fails;
    /* Generated code skips tests while no event is due. */
    assert(branch_calls >= 1 && branch_calls <= calls);
    assert(exception_calls == exceptions && bios_hits == hits);
    assert(bios_jump_calls == jumps);
    assert(event_hits == events && event_cycle == ev_cycle && event_pc == ev_pc);
    assert(!memcmp(&psxRegs.GPR, &expected.GPR, sizeof(expected.GPR)));
    assert(!memcmp(&psxRegs.CP0, &expected.CP0, sizeof(expected.CP0)));
    if (memcmp(&psxRegs.CP2, &expected.CP2, sizeof(expected.CP2)))
        for (unsigned j = 0; j < 64; j++)
            if (((u32 *)&psxRegs.CP2)[j] != ((u32 *)&expected.CP2)[j])
                fprintf(stderr, "CP2[%u] got %08x expected %08x\n", j,
                    ((u32 *)&psxRegs.CP2)[j], ((u32 *)&expected.CP2)[j]);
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
    /* The same at KUSEG and KSEG1 addresses, in this block and in a new one. */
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
        /* Predicted images and guarded T1 loads can skip the LUT. */
        unsigned reads = k & 2 && !rv32rec_img_on ? 5 : 0;

        assert(rv32rec_t1_on ? lut_reads <= reads : lut_reads == reads);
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
        /* T1: the BIOS base fails its guard; the interpreter stores. */
        assert(!memcmp(bios, "\x34\x12\xff\x80", 4)
            && (rv32rec_t1_on ? helper_calls <= 3 : helper_calls == 3));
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
                    /* With T1 a KSEG1 base fails its guard: the rest of
                       the block runs as the dispatcher would. */
                    while (rv32rec_t1_on && psxRegs.pc != program_pc + sizeof(src))
                        execI(&psxRegs);
                    /* While isolated, the page_code bytes send KSEG1 to
                       the helper too; it still writes. */
                    assert(rv32rec_t1_on ? helper_calls <= (phase == 1 ? 3u : 0u)
                        : helper_calls == (phase == 1 ? 3 : 0));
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
    cop2_calls = exec_calls = stall_moves = 0;
    check_program(cop2_src, cop2_n, 0x80010000, 0);
    prepare = NULL;
    initial_sr = 0;
    return cop2_calls;
}

static u32 gte_checks_at;

static void mark_gte_checks(void)
{
    rv32rec_gte_forget();
    gte_checks_at = rv32rec_gte_checks;
}

static void write_trx(psxRegisters *regs)
{
    regs->CP2C.r[5] = 0x7fffffff;
}

/* A CTC2 to TRX run outside generated code clears the known GTE ranges
   through gte.c's CTC2 (GTE_CTC2_HOOK): an ExecuteBlock unit in the
   interpreter, a callback unit whose code could not be published, the
   interpreter's step before a save, the branch test's vsync check, one
   interpreter instruction, an HLE exit, a
   step without code, an interpreted block, the interpreter with the
   recompiler off and the CTC2 helper. A flush and a state load (a write
   without CTC2) clear them too. */
static void check_gte_forget(void)
{
    const u32 code[] = {CTC2(8, 5), BEQ(0, 0, 1), 0, 0};

    for (unsigned path = 0; path < 12; path++) {
        load_words(0x80010000, code, sizeof(code) / sizeof(code[0]));
        program_pc = 0x80010000;
        initial_sr = 0x40000000;
        stop_cycle = 100000;
        setup_program();
        jit_setup();
        psxInt.ApplyConfig();
        env_check(&psxRegs);
        memset(&psxRegs.CP2, 0, sizeof(psxRegs.CP2));
        rv32rec_gte_handler(0x4a080001)(&psxRegs.CP2, 0x4a080001);
        assert(rv32rec_gte_known == (RV32REC_GTE_MATRIX(0) | RV32REC_GTE_VECTOR(0)));
        psxRegs.GPR.r[8] = 0x7fffffff;
        if (path == 0)
            rec_execute_block(&psxRegs, EXEC_CALLER_OTHER);
        else if (path == 1) {
            publish_left = 1;
            assert(run_units(&psxRegs, 1) == 1);
            assert(publish_failed);
            publish_left = 0;
        } else if (path == 2) {
            psxRegs.dloadReg[0] = 8;
            psxRegs.dloadVal[0] = 0x7fffffff;
            rec_notify(R3000ACPU_NOTIFY_BEFORE_SAVE, NULL);
        } else if (path == 3) {
            bios_exec = 1;
            psxRegs.biosBranchCheck = psxRegs.pc;
            psxRegs.GPR.n.v0 = 1;
            branch_test(&psxRegs);
            bios_exec = 0;
            psxRegs.biosBranchCheck = 0;
        } else if (path == 4)
            exec_one(&psxRegs);
        else if (path == 5)
            exec_hle(&psxRegs, 0);
        else if (path == 6) {
            rec.failed = 1;
            assert(run_step(&psxRegs) < 0);
            rec.failed = 0;
        } else if (path == 7)
            interpret_block(&psxRegs);
        else if (path == 8) {
            rec.enabled = 0;
            rec_execute(&psxRegs);
            rec.enabled = 1;
        } else if (path == 9)
            cop2_ctc2(&psxRegs, 0x7fffffff, 5, 0);
        else if (path == 10) {
            write_trx(&psxRegs);
            flush_all();
        } else {
            write_trx(&psxRegs);
            rec_notify(R3000ACPU_NOTIFY_AFTER_LOAD_STATE, NULL);
        }
        assert(psxRegs.CP2C.r[5] == 0x7fffffff && rv32rec_gte_known == 0);
        jit_free();
        psxInt.Shutdown();
        publish_failed = 0;
        initial_sr = 0;
    }
}

/* Every data and control register through MTC2/CTC2 and back; t1 is
   stored at a0 + 4 * n after a nop in the load delay. Then RTPS, CTC2 and
   RTPS: the second RTPS checks the ranges again only after CTC2 to a
   matrix, vector or offset register (0-25); and check_gte_forget(). */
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
           Only MTC2 to IRGB, CTC2 to FLAG and MFC2 from SXYP, IRGB and
           ORGB call their helper. */
        assert(run_cop2() == 5 && EXEC_CALLS(0));
    }
    disable_stalls = 0;
    for (unsigned rd = 0; rd < 31; rd++) {
        cop2_n = 0;
        emit_li(8, 0x1000);
        emit_word(0x4a080001);	/* RTPS, sf = 1 */
        emit_word(CTC2(8, rd));
        emit_word(0x4a080001);
        emit_word(0x1000ffff);	/* b . */
        emit_word(0);
        stop_cycle = 2000;
        initial_sr = 0x40000000;
        prepare = prepare_cop2;
        load_words(0x80010000, cop2_src, cop2_n);
        exec_calls = 0;
        run_check(0x80010000, 0, mark_gte_checks);
        prepare = NULL;
        initial_sr = 0;
        /* The second RTPS checks again only after CTC2 to the group of
           the rotation matrix and TR (rv32rec_gte_group()). */
        assert(exec_calls == 0 && rv32rec_gte_checks - gte_checks_at
               == (rtps_on ? 0u : (rv32rec_gte_group(rd) & 0xff ? 2u : 1u)));
    }
    check_gte_forget();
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
        /* Helpers: MTC2 to IRGB in the first loop and at the end, the 3
           MFC2 from each of SXYP, IRGB and ORGB. With stalls,
           the MFC2 after RTPS and the CFC2 after NCLIP stall in the shared
           check. RTPS and NCLIP call their handlers. */
        gte_calls = 0;
        assert(run_cop2() == 10u && EXEC_CALLS(0) && gte_calls == 2);
        assert(stall_moves == (stalls ? 0u : 2u));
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
            assert(run_cop2() == 0 && stall_moves == 1);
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
    assert(exec_calls == 0);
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
        /* T1 loads read the scratchpad without the routine. */
        assert(rv32rec_t1_on ? contract_calls[RV32_CALL_SPAD_LOAD]
            <= (b % 3 ? (li_end ? 13u : 1u) : 0u)
            : contract_calls[RV32_CALL_SPAD_LOAD]
            == (b % 3 ? (li_end ? 13 : 1) : 0));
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
        /* All but the last scratchpad word go through the helper (fewer
           with T1: covered RAM stores, failed guards). */
        assert(rv32rec_t1_on ? helper_calls <= 2 * (sizeof(near) / sizeof(near[0]) - 1)
            : helper_calls == 2 * (sizeof(near) / sizeof(near[0]) - 1));
        /* With unknown bases, the loads call the scratchpad routine
           first, but the KUSEG one with split tails; with constants, the
           I/O page goes to the helper at once and only 1f7ffffc calls
           it. */
        assert(rv32rec_t1_on ? contract_calls[RV32_CALL_SPAD_LOAD] <= (li_end ? 6u : 1u)
            : contract_calls[RV32_CALL_SPAD_LOAD] == (li_end ? 6 : 1));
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
/* Loads, LWC2 and SWC2 at offset 0 from a register read the register
   itself. */
static void check_addr_copy(void)
{
#define AC_I(op, rt, off, base)	((u32)(op) << 26 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
#define AC_SH(f, rd, rt, sa)	((rt) << 16 | (rd) << 11 | (sa) << 6 | (f))
    const u32 mem[] = {
        0x3c048001,		/* lui a0, 0x8001 */
        AC_I(0x23, 8, 0x200, 4),	/* lw t0, 0x200(a0): 0x80020010 */
        0,
        AC_I(0x23, 2, 0, 8),	/* lw v0, 0(t0) */
        AC_SH(2, 10, 8, 2),	/* srl t2, t0, 2 */
        AC_SH(0, 10, 10, 2),	/* sll t2, t2, 2 */
        AC_I(0x20, 3, 0, 8),	/* lb v1, 0(t0) */
        AC_I(0x25, 12, 0, 8),	/* lhu t4, 0(t0) */
        0x1000ffff, 0,
    };
    const u32 cop2[] = {
        0x3c048001,
        AC_I(0x23, 8, 0x200, 4),
        0,
        AC_I(0x32, 1, 0, 8),	/* lwc2 $1, 0(t0) */
        AC_SH(2, 10, 8, 2),
        AC_SH(0, 10, 10, 2),
        AC_I(0x3a, 1, 0, 10),	/* swc2 $1, 0(t2) */
        0x1000ffff, 0,
    };
    const u32 ptr = 0x80020010;

    stop_cycle = 200;
    load_words(0x80010200, &ptr, 1);
    addr_copies = 0;
    check_program(mem, sizeof(mem) / 4, 0x80010000, 0);
    assert(addr_copies == 0);
    initial_sr = 0x40000000;
    addr_copies = a2_sets = 0;
    load_words(0x80010000, cop2, sizeof(cop2) / 4);
    run_check(0x80010000, 0, prepare_cop2);
    initial_sr = 0;
    /* The CP2 register number is set only on the slow path. */
    assert(addr_copies == 0 && a2_sets == 0);
#undef AC_I
#undef AC_SH
}

/* Distinct CP2 data registers, so a wrong rt shows */
static void as_prepare(void)
{
    for (unsigned k = 0; k < 32; k++)
        psxRegs.CP2D.r[k] = 0x01010101u * (k + 1);
}

/* Loads, LWC2 and SWC2 at offset 0 that leave the inline path: I/O, the
   scratchpad and KUSEG RAM (the tail's paths), SWC2 to a code page (an
   exit request), a base that is the destination, more live registers than
   the pool holds, and a delay slot. Each matches the interpreter, with
   slow paths built on use and in full, compressed or not. */
static void check_addr_slow(void)
{
#define AS_I(op, rt, off, base)	((u32)(op) << 26 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
    static const u32 ptrs[] = {
        0x1f801070, 0x1f800010, 0x00020010, 0x80020010, 0x80020014,
        0x80020018, 0x8002001c, 0x80020020, 0x80020024, 0x80020028,
        0x1f801070, 0x80010180, 0x00020010, 0x1f800010,
    };
    /* t0 t1 t2 t3 t4 t5 t6 t7 s0 s1 s2 s3 s4 s5 from ptrs */
    static const u8 regs[] = { 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21 };
    u32 src[64];
    unsigned n = 0;
    int lazy = lazy_on, rvc = rvc_on;

    load_words(0x80010200, ptrs, sizeof(ptrs) / 4);
    /* Distinct data, so a wrong address shows */
    for (u32 a = 0x20000; a < 0x20040; a += 4)
        *(u32 *)(ram + a) = a * 0x9e3779b1u;
    src[n++] = 0x3c048001;	/* lui a0, 0x8001 */
    for (unsigned i = 0; i < sizeof(regs); i++)
        src[n++] = AS_I(0x23, regs[i], 0x200 + 4 * i, 4);
    src[n++] = 0;
    src[n++] = AS_I(0x23, 2, 0, 8);	/* lw v0, 0(t0): I/O */
    src[n++] = AS_I(0x25, 3, 0, 9);	/* lhu v1, 0(t1): scratchpad */
    src[n++] = AS_I(0x23, 24, 0, 10);	/* lw t8, 0(t2): KUSEG RAM */
    for (unsigned i = 3; i < 10; i++)
        src[n++] = AS_I(0x23, 25, 0, regs[i]);	/* lw t9, 0(r) */
    /* a1 holds another address before the LUT path's move */
    src[n++] = AS_I(0x23, 25, 4, 10);	/* lw t9, 4(t2) */
    src[n++] = AS_I(0x24, 25, 0, 10);	/* lbu t9, 0(t2): KUSEG RAM, LUT */
    src[n++] = AS_I(0x20, 25, 0, 8);	/* lb t9, 0(t0): I/O */
    src[n++] = AS_I(0x32, 1, 0, 9);	/* lwc2 $1, 0(t1) */
    src[n++] = AS_I(0x32, 2, 0, 18);	/* lwc2 $2, 0(s2): I/O */
    src[n++] = AS_I(0x3a, 1, 0, 11);	/* swc2 $1, 0(t3) */
    src[n++] = AS_I(0x3a, 2, 0, 18);	/* swc2 $2, 0(s2): I/O */
    src[n++] = AS_I(0x3a, 1, 0, 19);	/* swc2 $1, 0(s3): code page */
    src[n++] = AS_I(0x23, 10, 0, 10);	/* lw t2, 0(t2): base = destination */
    src[n++] = AS_I(0x23, 8, 0, 8);	/* lw t0, 0(t0) */
    src[n++] = 0x10000001;		/* b +1 */
    src[n++] = AS_I(0x23, 2, 0, 9);	/* lw v0, 0(t1) in the slot */
    src[n++] = 0x1000ffff;
    src[n++] = 0;
    assert(n <= sizeof(src) / 4 && 0x80010000 + 4 * n <= 0x80010180);
    stop_cycle = 400;
    initial_sr = 0x40000000;
    prepare = as_prepare;
    for (int k = 0; k < 4; k++) {
        lazy_on = k & 1;
        rvc_on = k >> 1;
        load_words(0x80010000, src, n);
        run_check(0x80010000, 0, prepare_cop2);
    }
    prepare = NULL;
    lazy_on = lazy;
    rvc_on = rvc;
    initial_sr = 0;
#undef AS_I
}

/* T1 guards at offset 0 of KUSEG RAM and scratchpad bases: their tails
   map them without a guard failure. */
static void check_addr_guard(void)
{
#define AG_I(op, rt, off, base)	((u32)(op) << 26 | (base) << 21 | (rt) << 16 | ((off) & 0xffff))
    static const u32 ptrs[] = { 0x00020010, 0x1f800010 };
    u32 src[16];
    unsigned n = 0, guards = rv32rec_t1_guards, on = rv32rec_t1_on;

    load_words(0x80010200, ptrs, 2);
    src[n++] = 0x3c048001;	/* lui a0, 0x8001 */
    src[n++] = AG_I(0x23, 20, 0x200, 4);	/* lw s4, 0x200(a0) */
    src[n++] = AG_I(0x23, 21, 0x204, 4);	/* lw s5, 0x204(a0) */
    src[n++] = 0;
    for (unsigned k = 0; k < 3; k++) {
        src[n++] = AG_I(0x23, 8 + k, 4 * k, 20);	/* lw t0+k, 4k(s4) */
        src[n++] = AG_I(0x23, 11 + k, 4 * k, 21);	/* lw t3+k, 4k(s5) */
    }
    src[n++] = 0x1000ffff;
    src[n++] = 0;
    stop_cycle = 200;
    rv32rec_t1_on = 1;
    load_words(0x80010000, src, n);
    run_check(0x80010000, 0, NULL);
    rv32rec_t1_on = on;
    assert(rv32rec_t1_guards > guards);
    if (!rv32rec_t1_force)
        assert(!t1_run_fails);
#undef AG_I
}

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
        assert(lut_reads == (end && !rv32rec_img_on ? 3 : 0));
        assert(psxRegs.GPR.r[2] == 0x1234 && psxRegs.GPR.r[7] == 0x1234);

        memcpy(ram, "\x78\x56\x34\x12", 4);
        memcpy(ram + 0x1ffffc, "\x01\x02\x03\x84", 4);
        lut_reads = 0;
        check_ended(ends, 2, 8, 0x80010200, end);
        /* A constant 7fffffff still reads the LUT. */
        assert(lut_reads == 1 + (end && !rv32rec_img_on));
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
            unsigned wlut = known ? stores[i].kwlut : stores[i].wlut;
            unsigned helper = known ? stores[i].khelper : stores[i].helper;
            unsigned spad = known ? stores[i].kspad : stores[i].spad;

            /* A mapped, aligned RAM alias with a predicted image. */
            if (!known && rv32rec_img_on && wlut && !helper)
                wlut = spad = 0;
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

    /* SW, then SWL and SWR (the same RAM rule; the scratchpad merged in the
       tail with split tails) */
    spad_isolate = 1;
    for (unsigned op = 0; op < 3; op++)
    for (unsigned i = 0; i < sizeof(isolated) / sizeof(*isolated); i++)
        for (int known = 0; known < 2; known++) {
            unsigned helper = isolated[i].helper;

            cop2_n = 0;
            emit_li(2, 0x12345678);
            li_end = !known;
            emit_li(8, isolated[i].addr);
            li_end = 0;
            emit_word(spad_op((const u8[]){0x2b, 0x2a, 0x2e}[op], 2, 0, 8));
            emit_word(ADDIU(3, 3, 1));
            partial_calls = 0;
            run_prog();
            assert((op ? partial_calls : helper_calls) == helper);
        }
    spad_isolate = 0;

    /* A data word on a code page, then the first code word through KSEG1:
       both take the helper, which invalidates the block. SW, then SWR.
       With code page stores in the shared routine, the data word of a
       register address SW is written there. */
    for (int swr = 0; swr < 2; swr++)
    for (int known = 0; known < 2; known++) {
        u8 op = swr ? 0x2e : 0x2b;

        cop2_n = 0;
        emit_li(2, 0x12345678);
        li_end = !known;
        emit_li(8, 0x80010ff0);
        emit_li(9, 0xa0010000);
        li_end = 0;
        emit_word(spad_op(op, 2, 0, 8));
        emit_word(spad_op(op, 0, 0, 9));
        emit_word(ADDIU(3, 3, 1));
        partial_calls = 0;
        run_prog();
        assert((swr ? partial_calls : helper_calls)
            == (rv32rec_store_bits_on && !swr && !known ? 1u : 2u) && rec.stats.pages >= 1);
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

/* page_pair holds page_code[p] | page_code[p + 1] (page 511: its own) */
static void pairs_check(void)
{
    for (unsigned p = 0; p < PAGES; p++)
        assert(rec.page_pair[p]
            == (rec.page_code[p] | (p + 1 < PAGES ? rec.page_code[p + 1] : 0)));
}

/* page_code bits: CODE from translations (blocks and step blocks) until
   invalidation or a flush; NOWRITE from the write LUT at setup, isolation,
   reset and state loads. Each stays when the other changes; page_pair
   follows every change. */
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
    pairs_check();
    assert(ram_word(program_pc, &word) && compile(program_pc, word));
    assert(rec.page_code[16] == RV32REC_PAGE_CODE);
    assert(rec.page_pair[15] == RV32REC_PAGE_CODE && rec.page_pair[16] == RV32REC_PAGE_CODE);
    pairs_check();
    map_test_ram(1);
    for (unsigned p = 0; p < PAGES; p++)
        assert(rec.page_code[p] == (p == 16 ? 3 : RV32REC_PAGE_NOWRITE));
    pairs_check();
    flush_all();
    for (unsigned p = 0; p < PAGES; p++)
        assert(rec.page_code[p] == RV32REC_PAGE_NOWRITE);
    pairs_check();
    assert(compile(program_pc, word) && rec.page_code[16] == 3);
    /* Through KSEG1 */
    psxCpu->Clear(0xa0010000, 1);
    assert(rec.page_code[16] == RV32REC_PAGE_NOWRITE && !find_block(program_pc));
    pairs_check();
    map_test_ram(0);
    for (unsigned p = 0; p < PAGES; p++)
        assert(!rec.page_code[p]);
    pairs_check();
    assert(ram_word(0x80011000, &word));
    compile_step(0x80011000, word, &keep);
    assert(keep && rec.page_code[17] == RV32REC_PAGE_CODE && rec.page_pair[16] == RV32REC_PAGE_CODE);
    pairs_check();
    /* Page 16 changes with page 17 tagged: its pair keeps page 17's bit */
    invalidate_page(16);
    assert(!rec.page_code[16] && rec.page_pair[16] == RV32REC_PAGE_CODE);
    pairs_check();
    /* The last page has no next page */
    page_set(PAGES - 1, RV32REC_PAGE_CODE);
    assert(rec.page_pair[PAGES - 1] == RV32REC_PAGE_CODE && rec.page_pair[PAGES - 2] == RV32REC_PAGE_CODE);
    invalidate_page(PAGES - 1);
    pairs_check();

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
            pairs_check();
        }
    jit_free();
    psxInt.Shutdown();
}

/* Cached registers are not loaded again before the next join. */
static void check_regcache_loads(void)
{
    /* t3 = 1..10 (pool registers t3-t5): four reads of t3 and t5 per
       iteration */
    const u32 loop[] = {
        ADDIU(11, 11, 1), ADDU(12, 12, 11), 0x296d000a, 0x15a0fffc, 0,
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
    /* t3 and t4 once per iteration: 10 iterations, and the fixed
       registers at entry and after the fast-forward call of b . */
    assert(ff_calls[2] == 1 && before == 20 + 5 + 5);
    jit_free();
    psxInt.Shutdown();
}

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

    for (unsigned k = 0; k < sizeof(home_guest); k++)
        n += gpr_reg_loads[home_guest[k]] + gpr_reg_stores[home_guest[k]];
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
                s32 d = dists[k] < RV32REC_BUDGET_CYCLES ? dists[k] : RV32REC_BUDGET_CYCLES;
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

/* busy - cycle at the start of a run (prepare_hilo()) */
static u32 hilo_busy;

static void prepare_hilo(void)
{
    psxRegs.muldivBusyCycle = psxRegs.cycle + hilo_busy;
}

static void code_far(void);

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

    /* MFHI and MFLO at each busy distance around the 37-cycle limit, with
       whole and fractional cycle steps: the timer read after them sees
       the stall. Also from code that jal does not reach the routine copy
       from: li and jalr keep t1. */
    for (int md = 0; md < 2; md++)
    for (unsigned far = 0; far < 2; far++)
    for (unsigned m = 0; m < 2; m++)
    for (int hi = 0; hi < 2; hi++)
    for (u32 b = 30; b <= 42; b++) {
        const u32 one[] = {
            hi ? 0x00002810 : 0x00002812,	/* mfhi/mflo a1 */
            0x3c081f80,	/* lui t0, 0x1f80 */
            0x8d061100,	/* lw a2, 0x1100(t0): the cycle */
            0x1000ffff, 0,	/* b . */
        };

        cycle_mult = m ? 175 : 100;
        hilo_busy = b;
        prepare = prepare_hilo;
        stop_cycle = 300;
        copy_entries = stall_add_calls = 0;
        /* md 1: with ticks the stall is added in the block */
        rv32rec_md_add = md;
        load_words(0x80010000, one, 5);
        run_check(0x80010000, 0, far ? code_far : NULL);
        assert(b > 37 || stall_add_calls == 1);
        if (md && rec_tick.add)
            assert(!copy_entries);
        else
            assert(far ? !copy_entries : b > 37 || copy_entries);
        prepare = NULL;
    }
    rv32rec_md_add = 1;
    cycle_mult = CYCLE_MULT_DEFAULT;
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
        assert(EXEC_CALLS(0) && rec.stats.reason[RV32REC_X_JUMP] >= 1);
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
            exec_calls = stall_add_calls = 0;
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
            exec_calls = stall_add_calls = 0;
            run_check(0x80010000, 0, NULL);
            /* MULT ran, and MFHI stalled on its slow path */
            assert(exec_calls == 0 && psxRegs.muldivBusyCycle && stall_add_calls >= 1);
        }
        prepare = NULL;

        /* li t6, 30000; the same code after it */
        const u32 head[] = {0x3c0e0000, 0x35ce7530};
        load_words(0x80010000, head, 2);
        prepare = prepare_carry;
        stop_cycle = 600000;
        exec_calls = stall_add_calls = 0;
        run_check(0x80010000, 0, NULL);
        assert(exec_calls == 0 && psxRegs.muldivBusyCycle && stall_add_calls >= 1);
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

static void compile_outside_lookahead(void)
{
    u32 *target = (u32 *)ram + 0x10600 / 4;
    u32 word;

    *target = 0;
    assert(ram_word(0x80010000, &word) && compile(0x80010000, word));
    assert(rec.blocks[0x10000 / 4]);
    assert(rec.code_bits[(0x10600 / 4) / 32] & (1u << ((0x10600 / 4) % 32)));
    *target = 0x00602821;
    psxRec.Clear(0x80010600, 1);
    assert(!rec.blocks[0x10000 / 4]);
}

static void check_outside_lookahead(void)
{
    const u32 src[] = {0x1000017f, 0x8c830000};
    const u32 target[] = {0x00602821, 0x1000ffff, 0};

    load_words(0x80010000, src, 2);
    load_words(0x80010600, target, 3);
    stop_cycle = 100;
    run_check(0x80010000, 0, compile_outside_lookahead);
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

extern int rv32rec_call_far;

/* jr ra to the HLE vsync check, with a block there. Also with the check
   address set after the JIT made its code, and sites calling the shared
   lookup itself (not a region copy): the lookup leaves for the check. */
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
    /* Three JALR to the check address, which has a block after the first:
       each runs the check (bios_exec: the check does not stop) */
    const u32 calls[] = {0x3c088001, 0x35081000, 0x0100f809, 0, 0x0100f809, 0,
        0x0100f809, 0, 0x1000ffff, 0};
    const u32 sub[] = {0x24630001, 0x03e00008, 0};
    for (int far = 0; far < 2; far++) {
        load_words(0x80011000, sub, 3);
        load_words(0x80010000, calls, 10);
        rv32rec_call_far = far;
        jit_bios_late = 1;
        bios_exec = 1;
        prepare = prepare_hle;
        stop_cycle = 300;
        run_check(0x80010000, 0, NULL);
        prepare = NULL;
        bios_exec = 0;
        jit_bios_late = 0;
        rv32rec_call_far = 0;
        assert(bios_hits == 3 && psxRegs.GPR.r[3] == 3);
    }
}

/* Change the HLE address after shared_setup(); make the source more than
   1 MiB from its region copy so calls use the original shared routine. */
static void check_jr_hle_after_setup(void)
{
    const u32 src[] = {0x03e00008, 0};
    const u32 dst[] = {0x24020001, 0x1000ffff, 0};
    u32 w;

    program_pc = 0x80010000;
    stop_cycle = 100;
    test_region_kb = 0;
    load_words(program_pc, src, 2);
    load_words(0x80011000, dst, 3);
    setup_program();
    jit_setup();
    assert(rec.env.bios_check == ~0u && rec.regions == 1);
    prepare_hle();
    env_check(&psxRegs);
    assert(rec.env.bios_check == 0x80011000);
    psxRegs.next_interupt = stop_cycle;
    cursor_skip(3u << 19, 0);
    assert(code_addr(rec.code_ptr) - region_copy(0) > 1u << 20);
    compile_hle();
    assert(ram_word(program_pc, &w) && compile(program_pc, w));
    assert(find_block(0x80011000));
    rec_execute(&psxRegs);
    assert(bios_hits == 1 && psxRegs.GPR.r[2] == 0);
    psxInt.Shutdown();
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
            && link_live(&rec.links[i]))
            return &rec.links[i];
    return NULL;
}

/* Returns where a linked slot jumps. */
static u32 slot_dest(const struct link *l)
{
    u32 w = rd32(l->slot), addr = code_addr(l->slot);

    if ((w & 3) != 3)
        w = rv32rec_rvc_expand(w & 0xffff);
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
    cursor_skip(3 << 19, 0);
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

static void fill_links(void)
{
    rec.link_free = NO_LINK;
    rec.link_used = LINKS;
}

/* With no link record free, A and B stay unlinked and run through the
   dispatcher. */
static void check_link_full(void)
{
    load_pages();
    run_check(0x80010000, 0, fill_links);
    assert(rec.stats.links == 0 && rec.stats.link_full >= 2 && rec.stats.enters > 20);
}

static void compile_at(u32 pc)
{
    u32 word;

    assert(ram_word(pc, &word) && compile(pc, word));
}

static void regions_check(void);

/* A block of 118 stores (a few KiB of code) at pc, then a loop */
static void load_stores(u32 pc)
{
    static u32 src[128];
    unsigned n = 0;

    for (unsigned k = 0; k < 118; k++)
        src[n++] = SW(9 + k % 4, 0x100 + 4 * k, 4);
    src[n++] = BEQ(0, 0, -1);
    src[n++] = 0;
    load_words(pc, src, n);
}

/* A translation that fills the cursor exactly takes the cursor's span
   (take()); the next one goes to a new cursor, not over that block. */
static void check_cursor_exact(void)
{
    const u32 a = 0x80010000, b = 0x80011000;
    u32 cursor, owner;
    u8 *bb;

    load_stores(a);
    load_stores(b);
    program_pc = a;
    setup_program();
    jit_setup();
    rec.region_size = 256 << 10;
    flush_all();
    assert(rec.regions > 1);
    cursor = rec.cursor;
    owner = take(cursor, rec.spans[cursor].size);
    span_own(owner, SP_STEP, 0);
    assert(owner == cursor && rec.spans[owner].kind == SP_STEP);
    assert(!rec.cursor || rec.spans[rec.cursor].kind == SP_FREE);
    compile_at(b);
    bb = find_block(b);
    assert(span_at(bb - rec.code) != owner && rec.spans[owner].kind == SP_STEP);
    assert(rec.spans[rec.cursor].kind == SP_FREE);
    regions_check();
    jit_free();
    psxInt.Shutdown();
}

/* A span record freed and taken again starts without the old pc: a
   built path must not read as saved words (SAVED_PC). */
static void check_span_reuse(void)
{
    const u32 a = 0x80010000, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    u32 c, d;
    u8 *body;

    load_words(a, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    body = find_block(a);
    c = carve(rec.cursor, 64, 1);
    rec.spans[c].kind = SP_CHILD;
    rec.spans[c].pc = SAVED_PC;
    cursor_sync();
    span_free(c);
    d = carve(rec.cursor, 64, 1);
    assert(d == c && !rec.spans[d].pc);
    /* As a built path of the block, ahead of its saved words */
    rec.spans[d].kind = SP_CHILD;
    rec.spans[d].child = rec.spans[span_at(body - rec.code)].child;
    rec.spans[span_at(body - rec.code)].child = d;
    cursor_sync();
    assert((u8 *)span_saved(&rec.spans[span_at(body - rec.code)]) != rec.code + rec.spans[d].start);
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* The next page's words a block was given past its covered ones (spill
   reads) are compared too: one changed there gives a new block. */
static void check_dormant_spill(void)
{
    const u32 a = 0x80010ff4, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0, ADDIU(3, 3, 1), 0};
    u32 word, compiles;
    u8 *body;
    struct saved *v;

    load_words(a, src, 5);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    body = find_block(a);
    v = span_saved(&rec.spans[span_at(body - rec.code)]);
    assert(v && ram_word(a, &word) && word + v->count > 0x11000 / 4 && word + v->covered <= 0x11000 / 4);
    rec_clear(a, 1);
    compiles = rec.compiles;
    ((u32 *)ram)[0x11000 / 4] = ADDIU(3, 3, 2);
    compile_at(a);
    assert(rec.compiles == compiles + 1 && rec.revive_misses == 1 && !rec.revivals);
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* A block retired and built again at the same pc, likely in the same
   span record and at the same address: the old records are gone and
   the links into it go to the new block. */
static void check_dormant_aba(void)
{
    const u32 a = 0x80010000, b = 0x80020000;
    const u32 src_a[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    const u32 src_b[] = {ADDIU(3, 3, 1), 0x08000000 | (a >> 2 & 0x3ffffff), 0};
    u32 id;
    u8 *body;

    load_words(a, src_a, 3);
    load_words(b, src_b, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    compile_at(a);
    compile_at(b);
    assert(find_link(a, 1) && find_link(a, 1)->linked);
    body = find_block(a);
    id = span_at(body - rec.code);
    retire(id, 0);
    drain();
    assert(!find_link(a, 1) || !find_link(a, 1)->linked);
    compile_at(a);
    assert(find_link(a, 1)->linked && slot_dest(find_link(a, 1))
        == code_addr(find_block(a)) - (RV32REC_BODY - RV32REC_CHECK));
    regions_check();
    jit_free();
    psxInt.Shutdown();
}

/* A hole whose translation is cut by room (room_short) is left; the
   block is translated again at the cursor. */
static void check_hole_short(void)
{
    const u32 a = 0x80010000, a2 = 0x80011000, c = 0x80012000;
    u32 shorts, hole;
    u8 *body;

    load_stores(a);
    load_stores(a2);
    load_stores(c);
    program_pc = a;
    setup_program();
    jit_setup();
    rec.region_size = 256 << 10;
    flush_all();
    assert(rec.regions > 1);
    compile_at(a);
    compile_at(a2);
    compile_at(c);
    body = find_block(a);
    retire(span_at(body - rec.code), 0);
    retire(span_at(find_block(a2) - rec.code), 0);
    drain();
    hole = span_at(body - rec.code);
    assert(rec.spans[hole].kind == SP_FREE && hole != rec.cursor);
    /* No room at the cursor: the hole is tried first. Ample room would
       give the whole block; the cap cuts it. */
    cursor_skip(rec.spans[rec.cursor].size - 64, 0);
    shorts = rec.hole_shorts;
    rv32rec_room_cap = hint_get(a) / 2;
    compile_at(a);
    rv32rec_room_cap = 0;
    assert(rec.hole_shorts == shorts + 1);
    assert(rec.spans[hole].kind == SP_FREE && span_at(find_block(a) - rec.code) != hole);
    regions_check();
    jit_free();
    psxInt.Shutdown();
}

/* Saved words go to the last region only, never with code; when it is
   full a block keeps none (and is not kept dormant); retiring a block
   frees its saved words there. Without enough regions there is no saved
   word region and no dormant block. */
static void check_data_region(void)
{
    const u32 a = 0x80010000, b = 0x80014000, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    struct saved *v;
    u32 fill, full;
    u8 *body;

    load_words(a, src, 3);
    load_words(b, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    body = find_block(a);
    v = span_saved(&rec.spans[span_at(body - rec.code)]);
    assert(v && rec.spans[span_at((u8 *)v - rec.code)].region == rec.data_region);
    assert(rec.spans[span_at(body - rec.code)].region != rec.data_region);
    /* Retired: its saved words are freed in the region. */
    retire(span_at(body - rec.code), 0);
    drain();
    assert(!rec.saved_bytes && rec.spans[rec.region_first[rec.data_region]].kind == SP_FREE
        && !rec.spans[rec.region_first[rec.data_region]].next);
    /* Full: no saved words, the block is retired on invalidation. */
    fill = rec.region_first[rec.data_region];
    bin_del(fill);
    span_own(fill, SP_STEP, 0);
    full = rec.saved_full;
    compile_at(b);
    body = find_block(b);
    assert(rec.saved_full == full + 1 && !span_saved(&rec.spans[span_at(body - rec.code)]));
    rec_clear(b, 1);
    assert(rec.spans[span_at(body - rec.code)].kind != SP_DORMANT && !rec.dormant_bytes);
    /* Code never goes there: every code region is tried first. */
    assert(code_regions() == rec.regions - 1);
    regions_check();
    /* The default: a saved word region from 10 regions on */
    data_off();
    rec.region_size = sizeof(code_buf) / 10;
    flush_all();
    assert(rec.regions == 10 && rec.data_region == 9);
    rec.region_size = sizeof(code_buf) / 9 + 1;
    flush_all();
    assert(rec.regions == 9 && !rec.data_region);
    /* Fewer regions than rv32rec_data_regions: no saved words */
    rec.region_size = 0;
    flush_all();
    assert(!rec.data_region && code_regions() == rec.regions);
    compile_at(a);
    body = find_block(a);
    assert(!span_saved(&rec.spans[span_at(body - rec.code)]));
    rec_clear(a, 1);
    assert(!rec.dormant_bytes);
    jit_free();
    psxInt.Shutdown();
}

/* The region retired for room (victim_region()): the one with the
   fewest live bytes among the older half of the code regions, not the
   cursor's. */
static void check_victim(void)
{
    static const u32 live[] = {0, 48 << 10, 8 << 10, 4 << 10};

    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    rec.region_size = 768 << 10;
    flush_all();
    assert(code_regions() == 4 && !rec.data_region);
    /* Region 0 has the cursor; 1 is the oldest, then 2, then 3. */
    for (u32 r = 1; r < 4; r++) {
        u32 id = rec.region_first[r];

        rec.region_age[r] = r;
        bin_del(id);
        span_own(carve(id, live[r], 0), SP_STEP, 0);
        bin_put(id);
    }
    rec.region_age[0] = 100;
    /* The older half of the candidates is 1 and 2; 2 has fewer live
       bytes. (Fewest live alone: 3; oldest alone: 1.) */
    assert(victim_region() == 2);
    regions_check();
    /* The half's edge for n code regions (no saved word region): the
       newest region of the older half has few live bytes, the next one
       fewer; the edge one goes. */
    rv32rec_data_regions = 100;
    for (unsigned k = 0; k < 4; k++) {
        static const u32 ns[] = {2, 3, 9, 12};
        u32 n = ns[k], edge = n / 2;

        rec.region_size = sizeof(code_buf) / n;
        flush_all();
        assert(code_regions() == n && !rec.data_region);
        for (u32 r = 1; r < n; r++) {
            u32 id = rec.region_first[r];

            rec.region_age[r] = r;
            bin_del(id);
            span_own(carve(id, r == edge ? 4 << 10 : r == edge + 1 ? 2 << 10 : 32 << 10, 0),
                SP_STEP, 0);
            bin_put(id);
        }
        rec.region_age[0] = 1000;
        assert(victim_region() == edge);
    }
    rv32rec_data_regions = RV32REC_DATA_REGIONS;
    regions_check();
    jit_free();
    psxInt.Shutdown();
}

/* Freed spans join their free neighbors; the larger keeps its record:
   a span first in its region, one after a live span, and a join that
   moves the cursor to the larger free span. */
static void check_span_join(void)
{
    u32 a, x, s0, s, b;

    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    rec.region_size = 768 << 10;
    flush_all();
    /* First in the region: the cursor after it keeps its record. */
    s0 = rec.cursor;
    a = carve(s0, 1024, 0);
    span_own(a, SP_STEP, 0);
    cursor_sync();
    assert(rec.region_first[0] == a);
    span_free(a);
    assert(rec.region_first[0] == s0 && rec.cursor == s0);
    regions_check();
    /* After a live span */
    x = carve(s0, 512, 0);
    span_own(x, SP_STEP, 0);
    a = carve(s0, 1024, 0);
    span_own(a, SP_STEP, 0);
    cursor_sync();
    span_free(a);
    assert(rec.spans[x].next == s0 && rec.spans[s0].prev == x && rec.cursor == s0);
    regions_check();
    /* A small cursor, a live span, then a large free span: freeing the
       live span joins all three under the large span's record, which
       becomes the cursor. */
    s = carve(s0, 1024, 0);
    b = carve(s0, 512, 0);
    span_own(b, SP_STEP, 0);
    rec.cursor = s;
    bin_put(s0);
    cursor_sync();
    span_free(b);
    assert(rec.cursor == s0 && rec.spans[s0].prev == x);
    regions_check();
    /* A small cursor, then a larger live span: freeing it keeps the
       freed span's record, which becomes the cursor. */
    {
        u32 c, l, m;

        c = carve(s0, 256, 0);
        l = carve(s0, 1024, 0);
        span_own(l, SP_STEP, 0);
        m = carve(s0, 512, 0);
        span_own(m, SP_STEP, 0);
        rec.cursor = c;
        bin_put(s0);
        cursor_sync();
        span_free(l);
        assert(rec.cursor == l && rec.spans[l].size == 1280 && rec.spans[l].prev == x
            && rec.spans[x].next == l && rec.spans[l].next == m);
        regions_check();
    }
    jit_free();
    psxInt.Shutdown();
}

/* t1_sig() follows the T1 records: an entry replaced in its slot and a
   reset take it back. */
static void check_t1_sig(void)
{
    u32 a = 0x80010000, b, at = a + 4;

    program_pc = a;
    setup_program();
    jit_setup();
    assert(!t1_sig(a));
    t1_no_put(a, at);
    assert(t1_sig(a));
    /* Another block's record in the same T1 record slot */
    for (b = a + 4; RV32REC_T1_SLOT(b, at) != RV32REC_T1_SLOT(a, at)
         || T1_SIG_SLOT(b) == T1_SIG_SLOT(a); b += 4)
        ;
    t1_no_put(b, at);
    assert(!t1_sig(a) && t1_sig(b));
    t1_reset();
    assert(!t1_sig(b));
    jit_free();
    psxInt.Shutdown();
}

/* A region retired for room starts a pressure window: blocks built
   then keep no words, and invalidated ones are retired, not kept. */
static void check_pressure(void)
{
    const u32 a = 0x80010000, b = 0x80014000, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    u32 word;
    u8 *body;

    load_words(a, src, 3);
    load_words(b, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    rec.region_size = 64 << 10;
    flush_all();
    assert(rec.regions > 2 && rec.data_region);
    /* Every code region full: the next block retires one. */
    for (u32 r = 0; r < code_regions(); r++) {
        u32 id = rec.region_first[r];

        if (id == rec.cursor)
            cursor_skip(0, 0);
        else {
            bin_del(id);
            span_own(id, SP_STEP, 0);
        }
    }
    compile_at(a);
    assert(rec.recycles == 1 && (s32)(rec.compiles - rec.pressure_until) < 0);
    body = find_block(a);
    assert(!span_saved(&rec.spans[span_at(body - rec.code)]));
    assert(ram_word(a, &word));
    rec_clear(a, 1);
    assert(!find_block(a) && !rec.dormant_bytes);
    /* A block with saved words is retired too while the window lasts. */
    rec.pressure_until = rec.compiles;
    compile_at(b);
    body = find_block(b);
    assert(span_saved(&rec.spans[span_at(body - rec.code)]));
    rec.pressure_until = rec.compiles + 1;
    rec_clear(b, 1);
    assert(rec.spans[span_at(body - rec.code)].kind != SP_DORMANT && !rec.dormant_bytes);
    /* After the window, blocks keep their words again. */
    rec.pressure_until = rec.compiles;
    compile_at(b);
    assert(span_saved(&rec.spans[span_at(find_block(b) - rec.code)]));
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* Dormant blocks give back link records when a block's exits would not
   fit (RV32REC_LINK_TRIM): a compile retires them a page at a time, all
   blocks of all word groups of the page (a, a + 0x20 and a + 0xf00). */
static void check_trim(void)
{
    const u32 a = 0x80010000, b = 0x80014000;
    const u32 src[] = {ADDIU(2, 2, 1), 0x08000000 | (0x80014000 >> 2 & 0x3ffffff), 0};
    u32 fake = LINKS, links, near;
    u8 *body;

    load_words(a, src, 3);
    load_words(b, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    load_words(a + 0x2000, src, 3);
    load_words(a + 0x6000, src, 3);
    load_words(a + 0x8000, src, 3);
    load_words(a + 0xf00, src, 3);
    load_words(a + 0x20, src, 3);
    compile_at(a);
    compile_at(a + 0x20);
    compile_at(a + 0xf00);
    compile_at(a + 0x2000);
    body = find_block(a);
    links = rec.link_n;
    assert(links >= 4);
    rec_clear(a, 1);
    rec_clear(a + 0x2000, 1);
    assert(rec.spans[span_at(body - rec.code)].kind == SP_DORMANT && rec.dormant_bytes);
    /* With room for a block's exits left, nothing is given back; one
       record less and the dormant blocks give theirs back. */
    rec.link_n += LINKS - RV32REC_MAX_EXITS - links;
    compile_at(a + 0x6000);
    rec.link_n -= LINKS - RV32REC_MAX_EXITS - links;
    assert(!rec.trim_retires && rec.dormant_bytes);
    near = LINKS - RV32REC_MAX_EXITS + 1 - rec.link_n;
    rec.link_n += near;
    compile_at(a + 0x8000);
    rec.link_n -= near;
    /* One page's records are enough there; the other page stays. */
    assert(rec.trim_retires == 3 && rec.dormant_bytes);
    /* Still over the limit with no dormant block left: the loop ends. */
    rec.link_n += fake;
    compile_at(b);
    rec.link_n -= fake;
    assert(rec.trim_retires == 4 && !rec.dormant_bytes && rec.link_n <= links + 2);
    assert(rec.spans[span_at(body - rec.code)].kind != SP_DORMANT);
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* Blocks of an invalidated page sleep and run again when their words
   are back: the same body, no translation. Changed covered words, a
   changed T1 record, a mirror pc and a region retire give a new block. */
/* Two dormant blocks of one word group; reviving the list head keeps the
   other one listed right (regions_check()). */
static void check_dormant_group_list(void)
{
    const u32 a = 0x80010000, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};

    load_words(a, src, 3);
    load_words(a + 0x20, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    compile_at(a + 0x20);
    rec_clear(a, 1);
    regions_check();
    compile_at(a + 0x20);
    assert(rec.revivals == 1);
    regions_check();
    compile_at(a);
    assert(rec.revivals == 2 && !rec.dormant_bytes);
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* A flush empties the dormant lists of all word groups. */
static void check_dormant_flush(void)
{
    const u32 a = 0x80100000, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};

    load_words(a, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    rec_clear(a, 1);
    assert(rec.dormant_bytes);
    flush_all();
    regions_check();
    compile_at(a);
    assert(!rec.revivals && find_block(a));
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* unlink_block() clears the links to its pc only, not those of another
   target pc in the same chain. */
static void check_unlink_chain(void)
{
    const u32 a = 0x80010000, a2 = 0x80010100, b = 0x80020000;
    const u32 dst[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    struct link *l = NULL;
    u32 c, id;

    for (c = b + 4; TCHAIN(c) != TCHAIN(b) || c >> 12 == b >> 12; c += 4)
        ;
    load_words(a, (const u32[]){0x08000000 | (b >> 2 & 0x3ffffff), 0}, 2);
    load_words(a2, (const u32[]){0x08000000 | (c >> 2 & 0x3ffffff), 0}, 2);
    load_words(b, dst, 3);
    load_words(c, dst, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    compile_at(b);
    compile_at(c);
    compile_at(a);
    compile_at(a2);
    id = span_at(find_block(a2) - rec.code);
    for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next)
        if (rec.links[i].target == c)
            l = &rec.links[i];
    assert(l && l->linked);
    retire(span_at(find_block(b) - rec.code), 0);
    assert(l->linked);
    drain();
    regions_check();
    jit_free();
    psxInt.Shutdown();
}

/* A dormant block's exit is out of the lists: B's retirement and build
   leave it as it is. A's revival sets it to the new B. */
static void check_dormant_owner_link(void)
{
    const u32 a = 0x80010000, b = 0x80020000;
    const u32 src[] = {0x08000000 | (b >> 2 & 0x3ffffff), 0};
    const u32 dst[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    struct link *l = NULL;
    u32 id;

    load_words(a, src, 2);
    load_words(b, dst, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    compile_at(b);
    id = span_at(find_block(a) - rec.code);
    for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next)
        if (rec.links[i].target == b)
            l = &rec.links[i];
    assert(l && l->linked);
    /* A sleeps; B goes and is built again. */
    rec_clear(a, 1);
    assert(rec.spans[id].kind == SP_DORMANT && l->linked);
    retire(span_at(find_block(b) - rec.code), 0);
    drain();
    assert(l->linked && l->prev == LINK_DETACHED);
    ((u32 *)ram)[(b & 0x1fffff) / 4] = ADDIU(2, 2, 2);
    compile_at(b);
    assert(find_block(b) && l->linked);
    regions_check();
    compile_at(a);
    assert(rec.revivals == 1 && l->linked && link_leads(l, find_block(b)));
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

static void check_dormant(void)
{
    const u32 a = 0x80010000, src[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    u32 word, compiles;
    u8 *body;

    load_words(a, src, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    body = find_block(a);
    assert(ram_word(a, &word) && span_saved(&rec.spans[span_at(body - rec.code)]));
    /* The page invalidated with its words unchanged: dormant, then
       revived */
    rec_clear(a, 1);
    assert(!find_block(a) && rec.spans[span_at(body - rec.code)].kind == SP_DORMANT);
    compiles = rec.compiles;
    compile_at(a);
    assert(find_block(a) == body && rec.compiles == compiles && rec.revivals == 1);
    regions_check();
    /* A covered word changed: dropped and built again */
    ((u32 *)ram)[word] = ADDIU(2, 2, 3);
    rec_clear(a, 1);
    compile_at(a);
    assert(rec.compiles == compiles + 1 && rec.revive_misses == 1 && rec.revivals == 1);
    body = find_block(a);
    /* A mirror pc of the same word: a new block; the dormant one stays */
    rec_clear(a, 1);
    compiles = rec.compiles;
    compile_at(a & 0x1fffffff);
    assert(rec.compiles == compiles + 1 && rec.revivals == 1);
    assert(rec.spans[span_at(body - rec.code)].kind == SP_DORMANT);
    /* A T1 failure recorded for the pc since the build: no revival */
    rec_clear(a, 1);
    t1_no_put(a, a + 4);
    compile_at(a);
    assert(rec.compiles == compiles + 2 && rec.revivals == 1 && rec.revive_misses == 2);
    t1_reset();
    /* Retiring the region frees dormant blocks too. */
    rec_clear(a, 1);
    body = find_block(a & 0x1fffffff);
    assert(!find_block(a));
    region_retire(rec.region);
    assert(rec.spans[rec.region_first[rec.region]].kind == SP_FREE && !rec.dormant_bytes);
    cursor_set(rec.region_first[rec.region]);
    compile_at(a);
    assert(rec.compiles == compiles + 3 && rec.revivals == 1);
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* Slow paths built on first use (env.lazy). The I/O load takes the
   helper; A loops on it. */
static const u32 lazy_loop[] = {
    0x3c091f80,	/* lui t1, 0x1f80 */
    0x8d2a1044,	/* lw t2, 0x1044(t1) */
    0x24630001,	/* addiu v1, v1, 1 */
    0x08004000,	/* j 0x80010000 */
    0,
};

/* The opcode of the stub's first word: jal (near) or lui (far) */
static u32 stub_op(void)
{
    return rd32(code_buf + (last_stub - CODE_ADDR)) & 0x7f;
}

static void lazy_compile(void)
{
    compile_at(0x80010000);
}

/* No room for built paths: every run uses the scratch slot. */
static void lazy_no_room(void)
{
    compile_at(0x80010000);
    rec.build_ptr = rec.code_ptr;
}

static void check_lazy(void)
{
    load_words(0x80010000, lazy_loop, 5);
    stop_cycle = 3000;
    helper_calls = 0;
    run_check(0x80010000, 0, lazy_compile);
    /* Built once, then the stub jumps to it */
    assert(rec.env.lazy && rec.builds == 1 && !rec.build_fallbacks && helper_calls > 20);
    /* One region of 3 MiB: the path is at its top, beyond jal. */
    assert(stub_op() == 0x37);
    assert(region_of(last_stub, 0) == 0 && last_path >= code_addr(rec.code_end) - 4096);
    test_region_kb = 256;
    run_check(0x80010000, 0, lazy_compile);
    test_region_kb = 0;
    assert(rec.builds == 1 && stub_op() == 0x6f);
    helper_calls = 0;
    run_check(0x80010000, 0, lazy_no_room);
    assert(!rec.builds && rec.build_fallbacks == helper_calls && helper_calls > 20);
    assert(last_path == code_addr(rec.scratch) && stub_op() == 0x6f);
    lazy_on = 0;
    run_check(0x80010000, 0, lazy_compile);
    lazy_on = 1;
    assert(!rec.builds && !rec.build_fallbacks);
}

/* Saved words and built paths: blocks with
   saved words are retired, then the lazy loop builds its path in a
   reused span record. Only the saved words read as saved words; an
   unchanged block is revived; freeing it keeps saved_bytes right. */
static unsigned lazy_saved_blocks;

static void lazy_saved_before(void)
{
    data_on();
    for (unsigned k = 0; k < lazy_saved_blocks; k++)
        compile_at(0x80030000 + 0x1000 * k);
    for (unsigned k = 0; k < lazy_saved_blocks; k++)
        retire(span_at(find_block(0x80030000 + 0x1000 * k) - rec.code), 0);
    drain();
}

/* Saved word bytes held, from the spans */
static u32 saved_held(void)
{
    u32 n = 0;

    for (u32 id = 1; id < rec.span_count; id++)
        if (rec.spans[id].kind == SP_CHILD && rec.spans[id].pc == SAVED_PC)
            n += rec.spans[id].size;
    return n;
}

static void check_lazy_saved(void)
{
    static const u32 blk[] = { 0x24420001, 0x03e00008, 0 };

    for (lazy_saved_blocks = 1; lazy_saved_blocks <= 12; lazy_saved_blocks++) {
        u32 o, saved = 0, rev, miss;
        u8 *body;

        load_words(0x80010000, lazy_loop, 5);
        for (unsigned k = 0; k < 12; k++)
            load_words(0x80030000 + 0x1000 * k, blk, 3);
        stop_cycle = 3000;
        run_check(0x80010000, 0, lazy_saved_before);
        assert(rec.builds == 1);
        body = find_block(0x80010000);
        o = span_at(body - rec.code);
        for (u32 c = rec.spans[o].child; c; c = rec.spans[c].child)
            if (rec.spans[c].pc == SAVED_PC) {
                saved++;
                assert((u8 *)span_saved(&rec.spans[o]) == rec.code + rec.spans[c].start);
            }
        assert(saved == 1 && rec.saved_bytes == saved_held());
        /* Unchanged words: revived */
        rev = rec.revivals;
        miss = rec.revive_misses;
        rec_clear(0x80010000, 1);
        assert(rec.spans[o].kind == SP_DORMANT);
        compile_at(0x80010000);
        assert(rec.revivals == rev + 1 && rec.revive_misses == miss && find_block(0x80010000) == body);
        /* Freed with its path: the count follows the spans */
        retire(o, 0);
        drain();
        assert(rec.saved_bytes == saved_held() && rec.saved_bytes < (1u << 30));
        regions_check();
    }
    data_off();
}

static void smc_dormant_before(void)
{
    data_on();
    compile_at(0x80010800);
}

/* A store inside the running block to a covered word of another block
   in its page: the page is invalidated while generated code runs; the
   running block sleeps, its bytes stay while it runs, and it is revived
   at its next entry. B is not run again. */
static void check_smc_dormant(void)
{
    const u32 src[] = {
        0x3c048001,		/* lui a0, 0x8001 */
        SW(4, 0x800, 4),	/* sw a0, 0x800(a0): B's nop */
        ADDIU(3, 3, 1),
        0x08004000,		/* j 0x80010000 */
        0,
    };
    const u32 b[] = {0, 0x03e00008, 0};

    load_words(0x80010000, src, 5);
    load_words(0x80010800, b, 3);
    stop_cycle = 2000;
    run_check(0x80010000, 0, smc_dormant_before);
    assert(rec.stats.pages >= 1 && rec.revivals >= 1 && rec.revive_misses == 0);
    regions_check();
    data_off();
}

/* Kept links (D2): the record of owner id to target, or NULL */
static struct link *out_link(u32 id, u32 target)
{
    for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next)
        if (rec.links[i].target == target)
            return &rec.links[i];
    return NULL;
}

/* The block at a jumps to b, both built, data region on */
static u32 kept_setup(u32 a, u32 b)
{
    const u32 dst[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};

    load_words(a, (const u32[]){0x08000000 | (b >> 2 & 0x3ffffff), 0}, 2);
    load_words(b, dst, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    compile_at(b);
    return span_at(find_block(a) - rec.code);
}

static void kept_end(void)
{
    regions_check();
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* A and B in one page, A links to B. The invalidation leaves A's link
   (no publication); B's words change, so B is built again elsewhere.
   With B first, A's revival moves the kept link to the new B; with A
   first, A's revival clears it (no B) and B's build sets it. */
static void check_kept_same_page(void)
{
    const u32 a = 0x80010000, b = 0x80010100;

    for (int b_first = 0; b_first < 2; b_first++) {
        u32 id = kept_setup(a, b);
        struct link *l = out_link(id, b);
        u8 *old = find_block(b);
        unsigned pubs;

        assert(l && l->linked && link_leads(l, old));
        pub_calls = 0;
        rec_clear(a, 1);
        assert(!pub_calls && rec.spans[id].kind == SP_DORMANT && l->linked);
        ((u32 *)ram)[(b & 0x1fffff) / 4] = ADDIU(2, 2, 2);
        if (b_first) {
            compile_at(b);
            assert(find_block(b) && find_block(b) != old && l->linked && link_leads(l, old));
            pubs = pub_calls;
            compile_at(a);
            assert(rec.revivals == 1 && l->linked && link_leads(l, find_block(b)));
            assert(pub_calls == pubs + 1);
        } else {
            compile_at(a);
            assert(rec.revivals == 1 && !l->linked);
            compile_at(b);
            assert(find_block(b) != old && l->linked && link_leads(l, find_block(b)));
        }
        kept_end();
    }
}

/* Same words back for both: with B revived first, A's revival leaves
   the kept link as it is (no publication); with A first, its link is
   cleared and set again at B's revival (one publication each). */
static void check_kept_same_place(void)
{
    const u32 a = 0x80010000, b = 0x80010100;

    for (int b_first = 0; b_first < 2; b_first++) {
        u32 id = kept_setup(a, b);
        struct link *l = out_link(id, b);
        u8 *old = find_block(b);
        unsigned pubs;

        rec_clear(a, 1);
        if (b_first) {
            compile_at(b);
            assert(find_block(b) == old && rec.revivals == 1);
            pubs = pub_calls;
            compile_at(a);
            assert(rec.revivals == 2 && pub_calls == pubs && l->linked && link_leads(l, old));
        } else {
            pubs = pub_calls;
            compile_at(a);
            assert(rec.revivals == 1 && !l->linked && pub_calls == pubs + 1);
            compile_at(b);
            assert(rec.revivals == 2 && l->linked && link_leads(l, old) && pub_calls == pubs + 2);
        }
        kept_end();
    }
}

/* C in another page links to B: C is live, so B's invalidation clears
   the link. */
static void check_kept_live_owner(void)
{
    const u32 c = 0x80010000, b = 0x80020000;
    u32 id = kept_setup(c, b);
    struct link *l = out_link(id, b);

    assert(l && l->linked);
    rec_clear(b, 1);
    assert(rec.spans[id].kind == SP_BLOCK && !l->linked);
    kept_end();
}

/* D in another page links to B. D's invalidation takes its record out
   of B's page list and chain: B's invalidation does not visit it. D's
   revival puts it back and B's revival sets it. */
static void check_kept_detached(void)
{
    const u32 d = 0x80010000, b = 0x80020000;
    u32 id = kept_setup(d, b), visits;
    struct link *l = out_link(id, b);

    assert(l && l->linked && rec.link_n == 1);
    rec_clear(d, 1);
    assert(rec.spans[id].kind == SP_DORMANT && l->prev == LINK_DETACHED && l->linked);
    assert(rec.link_head[(b & 0x1fffff) / 4 / PAGE_WORDS] == NO_LINK
        && link_chain(b) == NO_LINK);
    regions_check();
    visits = rec.walk_visits;
    rec_clear(b, 1);
    assert(rec.walk_visits == visits && l->linked);
    compile_at(d);
    assert(rec.revivals == 1 && l->prev != LINK_DETACHED && !l->linked);
    assert(rec.link_head[(b & 0x1fffff) / 4 / PAGE_WORDS] == l - rec.links
        && link_chain(b) == l - rec.links);
    compile_at(b);
    assert(rec.revivals == 2 && l->linked && link_leads(l, find_block(b)));
    /* Retired while dormant: drain() frees the detached record. */
    rec_clear(d, 1);
    retire(id, 1);
    drain();
    assert(rec.link_n == 0);
    kept_end();
    /* So does a trim of the dormant owner's page. */
    id = kept_setup(d, b);
    rec_clear(d, 1);
    assert(out_link(id, b)->prev == LINK_DETACHED && rec.link_n == 1);
    assert(dormant_trim() && rec.trim_retires == 1 && rec.link_n == 0);
    kept_end();
}

#define JUMP(a)		(0x08000000 | ((a) >> 2 & 0x3ffffff))

/* The records of an owner in the lists: 1 when every one is listed, 0
   when none is */
static int out_listed(u32 id)
{
    int listed = 0, detached = 0;

    for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next) {
        int in = 0;

        for (u32 j = link_chain(rec.links[i].target); j != NO_LINK; j = rec.links[j].tnext)
            in |= j == i;
        assert(in == (rec.links[i].prev != LINK_DETACHED));
        listed += in;
        detached += !in;
    }
    assert(!listed || !detached);
    return listed > 0;
}

/* Links in one page: A to B, B to A. The page's invalidation takes all
   records out; each revival puts its own back, and the cycle closes when
   its second block is revived. C's jump to itself stays in the block (no
   record). Then A and B in two pages. */
static void check_kept_cycle(void)
{
    for (int pages = 1; pages <= 2; pages++) {
        const u32 a = 0x80010000, b = pages == 1 ? 0x80010100 : 0x80020000;
        const u32 c = 0x80010200;
        const u32 to_c[] = {ADDIU(2, 2, 1), JUMP(c), 0};
        u32 ida = kept_setup(a, b), idb, idc, pubs;
        struct link *ab = out_link(ida, b), *ba;

        load_words(b, (const u32[]){ADDIU(2, 2, 1), JUMP(a), 0}, 3);
        load_words(c, to_c, 3);
        retire(span_at(find_block(b) - rec.code), 0);
        drain();
        compile_at(b);
        compile_at(c);
        idb = span_at(find_block(b) - rec.code);
        idc = span_at(find_block(c) - rec.code);
        ba = out_link(idb, a);
        assert(ab->linked && ba->linked && !out_link(idc, c) && rec.link_n == 2);
        regions_check();
        rec_clear(a, 1);
        assert(!out_listed(ida) && out_listed(idb) == (pages == 2) && !out_listed(idc));
        if (pages == 2) {
            assert(!ba->linked);
            rec_clear(b, 1);
            assert(!out_listed(idb));
        }
        regions_check();
        compile_at(a);
        assert(out_listed(ida) && !ab->linked && !out_listed(idb));
        compile_at(b);
        assert(out_listed(idb) && ab->linked && link_leads(ab, find_block(b))
            && ba->linked && link_leads(ba, find_block(a)));
        pubs = pub_calls;
        compile_at(c);
        assert(!out_listed(idc) && find_block(c) && pub_calls == pubs);
        assert(rec.revivals == 3);
        kept_end();
    }
}

/* A publication failing in a revival: the owner's records are back in
   the lists before its links are checked; the flush after it frees
   them. */
static void check_kept_publish_fail(void)
{
    const u32 a = 0x80010000, b = 0x80014000, c = 0x80018000;
    const u32 src[] = {BEQ(2, 0, (b - a - 4) / 4), 0, JUMP(c), 0};
    const u32 dst[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    u32 id, word;

    load_words(a, src, 4);
    load_words(b, dst, 3);
    load_words(c, dst, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    compile_at(b);
    compile_at(c);
    id = span_at(find_block(a) - rec.code);
    assert(out_link(id, b)->linked && out_link(id, c)->linked);
    rec_clear(a, 1);
    assert(!out_listed(id));
    /* B and C are built again elsewhere: both kept links are stale. */
    ((u32 *)ram)[(b & 0x1fffff) / 4] = ADDIU(2, 2, 2);
    ((u32 *)ram)[(c & 0x1fffff) / 4] = ADDIU(2, 2, 2);
    rec_clear(b, 1);
    rec_clear(c, 1);
    compile_at(b);
    compile_at(c);
    publish_left = 1;
    pub_calls = 0;
    assert(ram_word(a, &word) && revive(a, word) && rec.failed && pub_calls == 1);
    assert(out_listed(id) && rec.spans[id].kind == SP_BLOCK);
    publish_left = 0;
    publish_failed = 0;
    /* The flush in the failed state */
    flush_all();
    assert(rec.failed && rec.link_n == 0);
    rec.failed = 0;
    kept_end();
}

/* Stores of the bytes that memory holds to a covered word drop out:
   no invalidation. Other bytes invalidate the page. */
static void check_store_same(void)
{
    const u32 a = 0x80010000, b = 0x80020000;
    static const u32 vals[3] = {0x24, 0x2442, 0x24420001};

    for (int k = 0; k < 3; k++) {
        u32 id = kept_setup(a, b), pages = rec.stats.pages;
        u32 at = b + (k == 0 ? 3 : k == 1 ? 2 : 0);

        assert(((u32 *)ram)[(b & 0x1fffff) / 4] == ADDIU(2, 2, 1) && vals[2] == ADDIU(2, 2, 1));
        rec_dirty = 0;
        assert(!store_fns[k](&psxRegs, at, vals[k], 0));
        assert(rec.stats.pages == pages && find_block(b) && !rec_dirty);
        store_fns[k](&psxRegs, b + 4, vals[k] ^ 1, 0);
        assert(rec.stats.pages == pages + 1 && !find_block(b));
        assert(rec.spans[id].kind == SP_BLOCK);
        kept_end();
    }
}

/* A in page Q sleeps first (its link to B in page P stays linked to the
   live B); then P sleeps, B is retired and its bytes freed, another
   block is built; A's revival must not keep the link. */
static void check_kept_freed_target(void)
{
    const u32 a = 0x80010000, b = 0x80020000, c = 0x80030000;
    const u32 dst[] = {ADDIU(2, 2, 3), BEQ(0, 0, -2), 0};
    u32 id = kept_setup(a, b);
    struct link *l = out_link(id, b);
    u32 bid = span_at(find_block(b) - rec.code);

    load_words(c, dst, 3);
    rec_clear(a, 1);
    assert(l->linked && rec.spans[id].kind == SP_DORMANT);
    rec_clear(b, 1);
    assert(l->linked && rec.spans[bid].kind == SP_DORMANT);
    retire(bid, 1);
    drain();
    compile_at(c);
    compile_at(a);
    assert(rec.revivals == 1 && !l->linked);
    compile_at(b);
    assert(l->linked && link_leads(l, find_block(b)));
    kept_end();
}

/* A step block in another page links to B: live, so cleared. */
static void check_kept_step_owner(void)
{
    const u32 a = 0x80010000, b = 0x80020000;
    const u32 dst[] = {ADDIU(2, 2, 1), BEQ(0, 0, -2), 0};
    u32 word;
    int keep;
    u8 *body;
    struct link *l = NULL;

    load_words(a, (const u32[]){0x08000000 | (b >> 2 & 0x3ffffff), 0}, 2);
    load_words(b, dst, 3);
    program_pc = a;
    setup_program();
    jit_setup();
    data_on();
    compile_at(b);
    assert(ram_word(a, &word));
    body = compile_step(a, word, &keep);
    assert(body && keep);
    for (u32 i = rec.spans[span_at(body - rec.code)].out; i != NO_OUT; i = rec.links[i].out_next)
        if (rec.links[i].target == b)
            l = &rec.links[i];
    assert(l && l->linked);
    rec_clear(b, 1);
    assert(!l->linked);
    data_off();
    jit_free();
    psxInt.Shutdown();
}

/* A writes B's first word, then jumps to B (both in one page), from the
   main path and from the jump's delay slot. The write invalidates the
   page while A runs; A's kept link to B must not run: A leaves through
   the dirty exit, and B is built from its new word. */
static void check_kept_running(void)
{
    static const u32 main_store[] = {
        0x3c048001,	/* lui a0, 0x8001 */
        0x26100001,	/* addiu s0, s0, 1 */
        0x320900ff,	/* andi t1, s0, 0xff */
        0x3c0a2442,	/* lui t2, 0x2442 */
        0x012a4825,	/* or t1, t1, t2: addiu v0, v0, s0 & 0xff */
        0xac890800,	/* sw t1, 0x800(a0) */
        0x08004200,	/* j 0x80010800 */
        0,
    }, slot_store[] = {
        0x3c048001, 0x26100001, 0x320900ff, 0x3c0a2442, 0x012a4825,
        0x08004200,	/* j 0x80010800 */
        0xac890800,	/* sw t1, 0x800(a0) (delay slot) */
        0,
    };
    const u32 b[] = {0x24420000, 0x08004000, 0};	/* addiu v0, v0, 0; j A */

    for (int k = 0; k < 2; k++) {
        load_words(0x80010000, k ? slot_store : main_store, 8);
        load_words(0x80010800, b, 3);
        stop_cycle = 3000;
        run_check(0x80010000, 0, data_on);
        assert(rec.stats.pages >= 4 && rec.revivals >= 2);
        regions_check();
        data_off();
    }
}

/* t1's load is pending during the I/O load, which reads the old t1;
   v0 and a3 sum t1 and t2 of every pass. */
static const u32 lazy_pend[] = {
    0x3c091f80,	/* lui t1, 0x1f80 */
    0x3c0b8002,	/* lui t3, 0x8002 */
    0x8d690100,	/* lw t1, 0x100(t3) */
    0x8d2a1044,	/* lw t2, 0x1044(t1) */
    0x00491021,	/* addu v0, v0, t1 */
    0x00ea3821,	/* addu a3, a3, t2 */
    0x24630001,	/* addiu v1, v1, 1 */
    0x08004000,	/* j 0x80010000 */
    0,
};

/* lazy_pend after RTPS (its busy cycle not stored yet), with a clean
   pool register (t4, read) and a dirty one (t5); MFC2 right after the
   I/O load stalls on the busy cycle the slow path stored */
static const u32 lazy_busy[] = {
    0x3c091f80,	/* lui t1, 0x1f80 */
    0x3c0b8002,	/* lui t3, 0x8002 */
    0x018c6821,	/* addu t5, t4, t4 */
    0x4a180001,	/* rtps */
    0x8d690100,	/* lw t1, 0x100(t3) */
    0x8d2a1044,	/* lw t2, 0x1044(t1) */
    0x480ec800,	/* mfc2 t6, MAC1 */
    0x00491021,	/* addu v0, v0, t1 */
    0x00ea3821,	/* addu a3, a3, t2 */
    0x24630001,	/* addiu v1, v1, 1 */
    0x08004000,	/* j 0x80010000 */
    0,
};

/* No build room and no scratch slot: the access leaves to the
   dispatcher, which runs it; the block it compiles next has room. */
static void lazy_no_slot(void)
{
    lazy_no_room();
    rec.scratch_slots = 0;
}

/* The first build finds no build room and no scratch slot; the next
   one has both again */
static u8 *nb_ptr;
static unsigned nb_slots, nb_calls;

static void no_slot_once(void)
{
    if (!nb_calls++) {
        nb_ptr = rec.build_ptr;
        nb_slots = rec.scratch_slots;
        rec.build_ptr = rec.code_ptr;
        rec.scratch_slots = 0;
    } else if (nb_calls == 2) {
        rec.build_ptr = nb_ptr;
        rec.scratch_slots = nb_slots;
    }
}

/* The first build's publications fail from the nb_publish-th on */
static unsigned nb_publish;

static void publish_once(void)
{
    if (!nb_calls++)
        publish_left = nb_publish;
}

/* The publication of the first built path fails. */
static void lazy_publish_fails(void)
{
    compile_at(0x80010000);
    publish_left = 1;
}

/* The path is published, the stub's second word (then its first) is
   not. */
static void lazy_stub_publish_fails(void)
{
    compile_at(0x80010000);
    publish_left = 2;
}

static void lazy_stub_first_publish_fails(void)
{
    compile_at(0x80010000);
    publish_left = 3;
}

/* After a failed stub publication, the stub's words may be seen old or
   new, each on its own: none of the views runs the descriptor. The
   stub is far (one 3 MiB region) or near (256 KiB regions). */
static void check_lazy_stale(void)
{
    load_words(0x80010000, lazy_loop, 5);
    stop_cycle = 3000;
    for (stale_view = 1; stale_view <= 3; stale_view++)
    for (int near = 0; near < 2; near++) {
        test_region_kb = near ? 256 : 0;
        for (unsigned left = 2; left <= 3; left++) {
            publish_failed = 0;
            after_fail = 0;
            stale_code = NULL;
            run_check(0x80010000, 0, left == 2 ? lazy_stub_publish_fails
                : lazy_stub_first_publish_fails);
            publish_left = 0;
            /* No code changes after the failure, until all code is dropped */
            assert(publish_failed && stale_code && rec.builds == 1 && !after_fail);
        }
    }
    /* Every publication fails from the stub's first word on: the stub
       is entered again, and its access goes to the dispatcher. */
    stale_view = 1;
    publish_sticky = 1;
    publish_failed = 0;
    after_fail = 0;
    stale_code = NULL;
    run_check(0x80010000, 0, lazy_stub_first_publish_fails);
    publish_left = 0;
    publish_sticky = 0;
    assert(publish_failed && rec.builds == 1);
    /* Every publication of a stub's first word fails; the others pass.
       The stub, seen old, enters slow_build again: nothing is built or
       patched (a second patch would pair the old first word with a new
       second word). */
    for (int near = 0; near < 2; near++) {
        test_region_kb = near ? 256 : 0;
        fail_head = 1;
        publish_failed = 0;
        after_fail = 0;
        stale_code = NULL;
        run_check(0x80010000, 0, lazy_compile);
        fail_head = 0;
        assert(publish_failed && rec.builds == 1 && rec.build_retries >= 1 && !after_fail);
    }
    test_region_kb = 0;
    stale_view = 0;
    stale_stub = 0;
    stale_host = NULL;
}

/* Loads whose value goes to the pool register of rt on every path (rt
   also the base, or with a pending use): the LUT path of a RAM mirror (A,
   from a base loaded from RAM), a
   constant I/O address through the slow path (B), the KSEG0 scratchpad
   mirror through the scratchpad routine, a hit and a miss to I/O (C) */
static const u32 a0_load_lut[] = {
    0x3c0c8002,	/* lui t4, 0x8002 */
    0x8d88001c,	/* lw t0, 0x1c(t4): 0x80220000 (a RAM mirror), not a known constant */
    0,
    0x8d090000,	/* lw t1, 0(t0): the LUT path */
    0,
    0x8d080004,	/* lw t0, 4(t0): the LUT path, rt the base */
    0,
    0x01095021,	/* addu t2, t0, t1 */
    0x24630001,	/* addiu v1, v1, 1 */
    0x08004000,	/* j 0x80010000 */
    0,
};
static const u32 a0_load_io[] = {
    0x3c091f80,	/* lui t1, 0x1f80 */
    0x8d291044,	/* lw t1, 0x1044(t1) */
    0x01205021,	/* addu t2, t1, zero (the old t1) */
    0x01205821,	/* addu t3, t1, zero */
    0x24630001,	/* addiu v1, v1, 1 */
    0x08004000,	/* j 0x80010000 */
    0,
};
static const u32 a0_load_spad[] = {
    0x3c0c8002,	/* lui t4, 0x8002 */
    0x8d8d0014,	/* lw t5, 0x14(t4) */
    0x8d8e0018,	/* lw t6, 0x18(t4) */
    0x8dad0000,	/* lw t5, 0(t5) */
    0x8dce0000,	/* lw t6, 0(t6) */
    0x01ae7821,	/* addu t7, t5, t6 (the old t6) */
    0x24630001,	/* addiu v1, v1, 1 */
    0x08004000,	/* j 0x80010000 */
    0,
};

/* Without T1: the loads take the general path (window, LUT tail) */
static void a0_t1_off(void)
{
    rv32rec_t1_on = 0;
}

static void a0_t1_off_no_slot(void)
{
    rv32rec_t1_on = 0;
    lazy_no_slot();
}

static void check_a0_loads(void)
{
    static const u32 *const progs[] = { a0_load_lut, a0_load_io, a0_load_spad };
    static const unsigned words[] = { 11, 7, 9 };
    static void (*const before[])(void) = { NULL, lazy_no_slot, a0_t1_off, a0_t1_off_no_slot };
    int t1_on = rv32rec_t1_on;

    for (unsigned p = 0; p < 3; p++)
        for (unsigned b = 0; b < 4; b++) {
            load_words(0x80010000, progs[p], words[p]);
            ((u32 *)ram)[0x20014 / 4] = 0x9f800010;
            ((u32 *)ram)[0x20018 / 4] = 0x9f801044;
            ((u32 *)ram)[0x2001c / 4] = 0x80220000;
            stop_cycle = 3000;
            run_check(0x80010000, 0, before[b]);
            rec.scratch_slots = SCRATCH_SLOTS;
            rv32rec_t1_on = t1_on;
        }
}

static void check_lazy_retry(void)
{
    static const u32 *const progs[] = { lazy_loop, lazy_pend, lazy_busy };
    static const unsigned words[] = { 5, 9, 12 };
    static const u32 pcs[] = { 0x80010004, 0x8001000c, 0x80010014 };
    static const unsigned dloads[] = { 0, 9, 9 };

    for (unsigned p = 0; p < 3; p++) {
        initial_sr = p == 2 ? 0x40000000 : 0;	/* COP2 usable for RTPS */
        prepare = p == 2 ? prepare_cop2 : NULL;
        load_words(0x80010000, progs[p], words[p]);
        ((u32 *)ram)[0x20100 / 4] = 0x1234;
        stop_cycle = 3000;
        retry_stub = 0;
        nb_calls = 0;
        build_hook = p == 2 ? no_slot_once : NULL;
        run_check(0x80010000, 0, p == 2 ? NULL : lazy_no_slot);
        build_hook = NULL;
        rec.scratch_slots = SCRATCH_SLOTS;
        assert(rec.build_retries == 1 && !rec.build_fallbacks && rec.builds == 1 && retry_stub);
        /* lazy_pend: t1 (r9) is pending during the I/O load. */
        assert(retry_pc == pcs[p] && retry_dload == dloads[p]);
        if (p == 2) {
            /* lazy_busy: the RTPS busy cycle is still ahead, t5 dirty
               and t4 clean in the pool */
            unsigned dirty = 0, clean = 0;

            for (unsigned k = 0; k < RV32REC_POOL; k++) {
                dirty += retry_desc.st.cached[k] == 13 && retry_desc.st.dirty >> k & 1;
                clean += retry_desc.st.cached[k] == 12 && !(retry_desc.st.dirty >> k & 1);
            }
            assert(retry_desc.st.busy && retry_desc.st.busy_chk && dirty == 1 && clean == 1);
        }
        for (unsigned k = 1; k <= 3; k++) {
            static void (*const fails[])(void) = { lazy_publish_fails,
                lazy_stub_publish_fails, lazy_stub_first_publish_fails };

            publish_failed = 0;
            nb_calls = 0;
            nb_publish = k;
            build_hook = p == 2 ? publish_once : NULL;
            run_check(0x80010000, 0, p == 2 ? NULL : fails[k - 1]);
            build_hook = NULL;
            publish_left = 0;
            /* 1: the first built path is not published. 2, 3: the path is,
               the stub's second word (then its first) is not; the stub
               still calls slow_build, which leaves the access to the
               dispatcher until it drops all code. */
            assert(publish_failed && (k == 1 ? !rec.builds && rec.build_retries == 1
                : rec.builds == 1));
        }
    }
    initial_sr = 0;
    prepare = NULL;
}

/* A: an I/O load (all ones here) to RAM 0x80020100, then jr ra; B: the
   same to 0x80020104; C: jr ra. */
static const u32 lazy_a[] = {
    0x3c091f80, 0x8d2a1044, 0, 0x3c0b8002, 0xad6a0100, 0x03e00008, 0,
};
static const u32 lazy_b[] = {
    0x3c091f80, 0x8d2a1048, 0, 0x3c0b8002, 0xad6a0104, 0x03e00008, 0,
};
static const u32 lazy_c[] = { 0x03e00008, 0 };
static u8 *nest_body;

static u64 nest_ret;
static u32 nest_pc;

static u64 lazy_enter(u8 *body)
{
    psxRegs.GPR.r[31] = 0x80030000;
    psxRegs.next_interupt = psxRegs.cycle + 1000;
    rec_budget = budget(&psxRegs);
    return enter(&psxRegs, body, rec_budget);
}

static void lazy_nested(void)
{
    nest_ret = lazy_enter(nest_body);
    nest_pc = psxRegs.pc;
}

static void lazy_setup(void)
{
    load_words(0x80010000, lazy_a, 7);
    load_words(0x80011000, lazy_b, 7);
    load_words(0x80012000, lazy_c, 2);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    ((u32 *)ram)[0x20100 / 4] = ((u32 *)ram)[0x20104 / 4] = 0;
}

/* Moves to the next region, retiring its code, and compiles C there. */
static void lazy_next_region(void)
{
    u32 r = rec.region;

    next_region();
    compile_at(0x80012000);
    assert(rec.region == (r + 1) % code_regions());
}

/* A path built after the cursor left its stub's region goes to that
   region's free room; the region is dropped and A builds again. */
static void check_lazy_regions(void)
{
    u32 builds;

    test_region_kb = 256;
    lazy_setup();
    test_region_kb = 0;
    assert(rec.regions >= 4);
    compile_at(0x80010000);
    lazy_next_region();
    lazy_enter(find_block(0x80010000));
    assert(rec.builds == 1 && ((u32 *)ram)[0x20100 / 4] == ~0u);
    assert(region_of(last_stub, 0) == 0 && region_of(last_path, 0) == 0);
    assert(stub_op() == 0x6f);
    ((u32 *)ram)[0x20100 / 4] = 0;
    lazy_enter(find_block(0x80010000));
    assert(rec.builds == 1 && ((u32 *)ram)[0x20100 / 4] == ~0u);
    /* Around the ring: region 0 is dropped, then region 1. */
    while (rec.region != 1 || find_block(0x80010000))
        lazy_next_region();
    ((u32 *)ram)[0x20100 / 4] = 0;
    compile_at(0x80010000);
    builds = rec.builds;
    lazy_enter(find_block(0x80010000));
    assert(rec.builds == builds + 1 && ((u32 *)ram)[0x20100 / 4] == ~0u);
    assert(region_of(last_path, 0) == (int)rec.region);
}

/* A helper call runs B, which builds at depth 2. Without room, A and B
   use the slots of their depths. */
/* Code usage counts the built paths at the region's top. */
static void check_lazy_usage(void)
{
    u32 used;

    lazy_setup();
    compile_at(0x80010000);
    used = code_used();
    lazy_enter(find_block(0x80010000));
    assert(rec.builds == 1 && code_used() == used + ((rec.build_bytes + 3) & ~3u));
}

static void check_lazy_nested(void)
{
    /* room 2: no room and one scratch slot; B's access at depth 2 leaves
       to the dispatcher. room 3: room, but B's path is not published. */
    for (int room = 0; room < 4; room++) {
        lazy_setup();
        compile_at(0x80010000);
        compile_at(0x80011000);
        if (room == 0 || room == 2)
            rec.build_ptr = rec.code_ptr;
        if (room == 2)
            rec.scratch_slots = 1;
        publish_failed = 0;
        if (room == 3)
            publish_left = 4;
        nest_body = find_block(0x80011000);
        build_depth_max = 0;
        nest_hook = lazy_nested;
        lazy_enter(find_block(0x80010000));
        rec.scratch_slots = SCRATCH_SLOTS;
        publish_left = 0;
        assert(!nest_hook && build_depth_max == 2);
        assert(((u32 *)ram)[0x20100 / 4] == ~0u);
        if (room >= 2) {
            assert(!((u32 *)ram)[0x20104 / 4] && nest_pc == 0x80011004);
            assert((u32)nest_ret == 2 * RV32REC_X_EXEC
                   && s3_rel(&psxRegs, nest_ret >> 32) == (s32)rec.env.tick_st);
            assert(rec.build_retries == 1);
            if (room == 2)
                assert(rec.build_fallbacks == 1 && !rec.builds);
            else
                assert(publish_failed && rec.builds == 1 && !rec.build_fallbacks);
            continue;
        }
        assert(((u32 *)ram)[0x20104 / 4] == ~0u);
        if (room)
            assert(rec.builds == 2 && !rec.build_fallbacks);
        else
            assert(!rec.builds && rec.build_fallbacks == 2);
    }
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
                cursor_skip(3 << 19, 0);
            compile_at(b);
            ba = find_block(a);
            bb = find_block(b);
            ab = find_link(b, 1);
            assert(ba && bb && ab && ab->linked && find_link(a, 1)->linked);
            for (unsigned budget = 1; budget <= 24; budget++) {
                unsigned blocks = (budget + 2) / 3;

                psxRegs.pc = 0xdeadbeec;
                psxRegs.GPR.r[2] = psxRegs.GPR.r[3] = 0;
                ret = sim_run(&psxRegs, ba, budget);
                assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == 3 * blocks);
                assert(psxRegs.pc == (blocks & 1 ? b : a));
                assert(psxRegs.GPR.r[2] == (blocks + 1) / 2 && psxRegs.GPR.r[3] == blocks / 2);
            }
            /* Entry at the check cannot rely on a caller PC store. */
            for (unsigned k = 0; k < 2; k++) {
                psxGPRRegs saved = psxRegs.GPR;

                psxRegs.pc = 0xdeadbeec;
                ret = sim_run(&psxRegs, (k ? bb : ba) - (RV32REC_BODY - RV32REC_CHECK), 0);
                assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == 0);
                assert(psxRegs.pc == (k ? b : a));
                assert(!memcmp(&psxRegs.GPR, &saved, sizeof(saved)));
            }
            link_clear(ab);
            assert(pub_code == ab->slot && pub_size == RV32REC_SLOT);
            psxRegs.pc = 0xdeadbeec;
            psxRegs.GPR.r[2] = psxRegs.GPR.r[3] = 0;
            ret = sim_run(&psxRegs, ba, 100);
            assert((u32)ret == 2 * RV32REC_X_BRANCH + 1 && ret >> 32 == 3);
            assert(psxRegs.pc == b && psxRegs.GPR.r[2] == 1 && psxRegs.GPR.r[3] == 0);
            link_set(ab, bb);
            assert(pub_code == ab->slot && pub_size == RV32REC_SLOT);
            psxRegs.pc = 0xdeadbeec;
            ret = sim_run(&psxRegs, ba, 6);
            assert((u32)ret == 2 * RV32REC_X_DUE + 1 && ret >> 32 == 6 && psxRegs.pc == a);
            jit_free();
            psxInt.Shutdown();
        }
    }
}

/* The forward branch target is inside the input, but an earlier J ends
   translation. Its deferred fix must use an unlinked or linked exit. The
   fix follows a passed due check, so the link enters the target's body. */
static void check_fix_exit(void)
{
    const u32 segments[] = {0, 0x80000000, 0xa0000000};
    unsigned cases = 0;
    /* The prefix load and a slot load share a T1 fact: a forced guard
       failure would leave before the branch checked here. */
    int force = rv32rec_t1_force;

    rv32rec_t1_force = 0;

    for (unsigned s = 0; s < 3; s++)
    for (unsigned far = 0; far < 2; far++)
    for (unsigned prefix = 0; prefix < 2; prefix++)
    for (unsigned load = 0; load < 2; load++) {
        u32 pc = segments[s] + 0x10000, target = pc + 64, end = pc + 0x2000;
        u32 src[32] = {0};
        u8 *a, *b, *jump = NULL;
        int cond = 0;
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
        l = find_link(target, 0);
        assert(a && l && !l->linked);

        /* Locate the deferred jump (jal or c.j), or the fused branch,
           not a direct exit_slot branch. */
        for (u8 *p = a; p + 2 <= l->slot; p += 2) {
            u32 w = rd32(p), dest;

            if ((w & 3) != 3)
                w = rv32rec_rvc_expand(w & 0xffff);
            /* An unlinked exit's call to its shared tail: the target
               word after it is data */
            if ((w & 0xfff) == 0x0ef) {
                dest = code_addr(p) + sext((w >> 31 << 20) | (w >> 12 & 0xff) << 12
                    | (w >> 20 & 1) << 11 | (w >> 21 & 0x3ff) << 1, 21);
                if (dest - rec.env.copy == rec.env.exit_tail[0] - rec.env.shared
                    || dest - rec.env.copy == rec.env.exit_tail[1] - rec.env.shared) {
                    p += 6;
                    continue;
                }
            }
            if ((w & 0xfff) == 0x06f)
                dest = code_addr(p) + sext((w >> 31 << 20) | (w >> 12 & 0xff) << 12
                    | (w >> 20 & 1) << 11 | (w >> 21 & 0x3ff) << 1, 21);
            else if ((w & 0x7f) == 0x63)
                dest = code_addr(p) + sext((w >> 31 << 12) | (w >> 25 & 0x3f) << 5
                    | (w >> 8 & 15) << 1 | (w >> 7 & 1) << 11, 13);
            else
                continue;
            if (dest == code_addr(l->slot) || dest + 2 == code_addr(l->slot)) {
                assert(!jump);
                jump = p;
                cond = (w & 0x7f) == 0x63;
            }
        }
        assert(jump);
        if (far)
            cursor_skip(3 << 19, 0);
        compile_at(target);
        b = find_block(target);
        assert(b && l->linked);
        assert(slot_dest(l) == code_addr(b));
        {
            u32 w = rd32(l->slot);

            if ((w & 3) != 3)
                w = rv32rec_rvc_expand(w & 0xffff);
            assert((w & 0x7f) == (far ? 0x37 : 0x6f));
        }

        /* (gA-c) With env.near, the fused branch is recorded and, linked
           to a target in its reach, jumps there itself */
        assert(!!l->branch == (rv32rec_near_on && cond));
        assert(!l->branch || l->slot - l->branch == jump);
        for (unsigned linked = 0; linked < 2; linked++) {
            int direct = linked && l->branch && !far;

            if (linked)
                link_set(l, b);
            else
                link_clear(l);
            /* Linking publishes the slot, then the branch; unlinking the
               branch back to the slot, then the slot */
            if (direct)
                assert(pub_code == jump && pub_size == 4 && pub_prev == l->slot);
            else
                assert(pub_code == l->slot && pub_size == RV32REC_SLOT);
            if (!linked && l->branch && !far)
                assert(pub_prev == jump);
            if (l->branch) {
                u32 w = rd32(jump), dest = code_addr(jump) + sext((w >> 31 << 12)
                    | (w >> 25 & 0x3f) << 5 | (w >> 8 & 15) << 1 | (w >> 7 & 1) << 11, 13);

                assert(dest == (direct ? code_addr(b) : code_addr(l->slot)));
                assert(link_leads(l, b) == linked);
            }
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
                fix_watch[2] = code_addr(b);
                /* The target's check does not run again. */
                fix_watch[3] = code_addr(b) - (RV32REC_BODY - RV32REC_CHECK);
                memset(fix_seen, 0, sizeof(fix_seen));
                ret = sim_run(&psxRegs, a, budget);
                assert((u32)ret == 2 * (is_due ? RV32REC_X_DUE : RV32REC_X_BRANCH) + 1);
                assert(ret >> 32 == instructions && psxRegs.pc == expected_pc);
                /* A fused branch runs after the due check either way. */
                assert(fix_seen[0] == (cond ? !is_due : reaches));
                assert(fix_seen[1] == (reaches && !direct));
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
    rv32rec_t1_force = force;
}


/* Branch conditions read before the delay slot: a load to rs or rt from
   the instruction before lands after the test, BGEZAL/BLTZAL ra test ra
   before the link. Slots: store, native, MTHI (no GPR write) and MFLO to
   the tested register (the s2 path). Targets in and outside the block; the
   HLE check at a target or next; an event due at each point. */
static u32 fused_bios;

static void prepare_fused(void)
{
    psxRegs.biosBranchCheck = fused_bios;
    psxRegs.GPR.r[25] = 0x80010000;
    /* The interpreter reads COP2 usability here. */
    psxInt.ApplyConfig();
}

static void check_fused_branch(void)
{
    /* loop: s0++; lw t0; beq t0, zero, +2; SLOT; v1++; v0++;
       t2 = s0 < 20; bne t2, zero, loop; sw s0, 12(a0); b . */
    static const u32 base[] = {
        0x26100001, 0x8c880000, 0x11000002, 0, 0x24630001, 0x24420001,
        0x2a0a0014, 0x1540fff8, 0xac90000c, 0x1000ffff, 0,
    };
    /* sw s0, 8(a0); addiu t3, t3, 1; mthi s0; mflo t0; sw zero, 0x28(t9):
       a store to the block's last word, which exits with the branch's pc;
       nclip (a GTE helper); swl zero, 0x28(t9) and swc2 $0, 0x28(t9) (their
       helpers' store exits) */
    static const u32 slots[] = { 0xac900008, 0x256b0001, 0x02000011, 0x00004012, 0xaf200028,
        0x4b400006, 0xab200028, 0xeb200028 };
    const unsigned nslots = sizeof(slots) / sizeof(slots[0]);
    /* lw t1, 4(a0); bne zero, t1, +2 (rt pending); li ra, 1; bgezal ra, +2;
       li ra, 1; bltzal ra, +2; andi t0, s0, 1; beq t0, zero, +2 (direct);
       andi t0, s0, 1; beq t0, zero, +1 (target == next) */
    static const u32 tests[][2] = {
        { 0x8c880000, 0x11000002 }, { 0x8c890004, 0x14090002 },
        { 0x241f0001, 0x07f10002 }, { 0x241f0001, 0x07f00002 },
        { 0x32080001, 0x11000002 }, { 0x32080001, 0x11000001 },
    };
    /* The HLE check: none, next or target of the first branch, next or
       target of the loop branch */
    static const u32 bios[] = { ~0u, 0x80010010, 0x80010014, 0x80010024, 0x80010000 };
    /* main: s0++; jal 20; nop. 20: t2 = s0 < 20; bne t2, zero, main
       (outside the block); SLOT; b . */
    static const u32 outer[] = { 0x26100001, 0x0c004014, 0 };
    static const u32 inner[] = { 0x2a0a0014, 0x1540ffea, 0, 0x1000ffff, 0 };
    unsigned cases = 0;

    prepare = prepare_fused;
    initial_sr = 0x40000000;	/* COP2 usable */
    for (unsigned t = 0; t < sizeof(tests) / sizeof(tests[0]); t++)
    for (unsigned k = 0; k < nslots; k++)
    for (unsigned h = 0; h < 5; h++)
    for (unsigned stop = 3; stop < 90; stop += 7) {
        u32 src[11];

        memcpy(src, base, sizeof(src));
        src[1] = tests[t][0];
        src[2] = tests[t][1];
        src[3] = slots[k];
        load_words(0x80010000, src, 11);
        fused_bios = bios[h];
        stop_cycle = stop;
        run_check(0x80010000, 0, NULL);
        cases++;
    }
    for (unsigned k = 0; k < nslots; k++)
    for (unsigned h = 0; h < 2; h++)
    for (unsigned stop = 3; stop < 90; stop += 7) {
        u32 src[5];

        memcpy(src, inner, sizeof(src));
        src[2] = slots[k] == 0x00004012 ? 0x00005012 : slots[k];	/* mflo t2 */
        load_words(0x80010000, outer, 3);
        load_words(0x80010050, src, 5);
        fused_bios = h ? 0x80010000 : ~0u;
        stop_cycle = stop;
        run_check(0x80010000, 0, NULL);
        cases++;
    }
    prepare = NULL;
    initial_sr = 0;
    fused_bios = ~0u;
    printf("fused branch: %u cases\n", cases);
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
    ret = sim_run(&psxRegs, a, 10000);
    assert((u32)ret == 2 * RV32REC_X_CUT && ret >> 32 == RV32REC_BLOCK_INSNS);
    assert(psxRegs.pc == target && psxRegs.GPR.r[2] == RV32REC_BLOCK_INSNS);
    link_set(l, b);
    psxRegs.pc = 0xdeadbeec;
    ret = sim_run(&psxRegs, a, RV32REC_BLOCK_INSNS + 1);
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
        cursor_skip(3 << 19, 0);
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
        /* A training exit at the JR runs the branch test in the
           dispatcher instead. */
        assert((rec.stats.enters == 1 && rec.stats.reason[RV32REC_X_DUE] == 1)
               || rec.stats.jrc_trains);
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
    page_set(word / PAGE_WORDS, RV32REC_PAGE_CODE);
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

/* The loaded register's old and new values (spill_phase) */
static u32 spill_old, spill_new;

static void spill_prepare(void)
{
    psxRegs.GPR.r[2] = spill_old;
    psxRegs.GPR.r[3] = 0x80020000;
    ((u32 *)(ram + 0x20000))[0] = SWAPu32(spill_new);
}

/* A load in P's last word, a branch on the loaded register in Q's word 0
   (it reads the old value) and its slot in Q's word 1 (it sees the new
   one, or overwrites the branch operand), through three aliases, stopped
   at every point */
static void check_spill_phase(void)
{
    static const u32 pcs[] = { 0x00010ffc, 0x80010ffc, 0xa0210ffc };

    prepare = spill_prepare;
    for (unsigned p = 0; p < 3; p++)
    for (unsigned old = 0; old < 2; old++)
    for (unsigned clobber = 0; clobber < 2; clobber++)
    for (unsigned stop = 1; stop <= 12; stop++) {
        u32 code[] = {
            0x8c620000,		/* lw v0, 0(v1): P's last word */
            0x10400004,		/* beq v0, zero, taken: the old v0 */
            0x00402021,		/* addu a0, v0, zero: the new v0 */
            0x2405000b,		/* addiu a1, zero, 11: not taken */
            0x10000002, 0,
            0x24050016,		/* taken: addiu a1, zero, 22 */
            0x1000ffff, 0,
        };

        spill_old = old;
        spill_new = !old;
        if (clobber)
            code[2] = 0x24020000 | !old;	/* addiu v0, zero, !old */
        stop_cycle = stop;
        check_program(code, sizeof(code) / 4, pcs[p], 0);
        if (stop == 12) {
            assert(psxRegs.GPR.r[5] == (old ? 11 : 22));
            if (!clobber)
                assert(psxRegs.GPR.r[4] == spill_new);
        }
    }
    prepare = NULL;
    stop_cycle = 600;
}

/* Blocks may take the next page's first SPILL_WORDS words (spill): a
   load or branch at a page's end runs in the block, and writes to those
   words drop the block through the page before. */
static void check_page_spill(void)
{
    /* 80010ff0: the load at the page end, its user in the next page */
    const u32 load[] = {
        0x3c038002,		/* lui v1, 0x8002 */
        0x24110006,		/* addiu s1, zero, 6 */
        0x2631ffff,		/* loop: addiu s1, s1, -1 */
        0x94620000,		/* lhu v0, 0(v1): 80010ffc */
        0x00822021,		/* addu a0, a0, v0: the old v0 */
        0x00a22821,		/* addu a1, a1, v0 */
        0x1620fffb,		/* bne s1, zero, loop */
        0,
        0x1000ffff, 0,
    };
    /* 80010ff0: the load at the page end, then a branch in the next page's
       word 0 with its slot in word 1 */
    const u32 load_branch[] = {
        0x3c038002,		/* lui v1, 0x8002 */
        0x24110006,		/* addiu s1, zero, 6 */
        0x2631ffff,		/* loop: addiu s1, s1, -1 */
        0x94620000,		/* lhu v0, 0(v1): 80010ffc */
        0x1620fffd,		/* bne s1, zero, loop: 80011000 */
        0x00822021,		/* addu a0, a0, v0: 80011004 */
        0x1000ffff, 0,
    };
    /* 80010fe8: the branch at the page end, its slot in the next page,
       which the loop's store rewrites */
    const u32 branch[] = {
        0x3c038001,		/* lui v1, 0x8001 */
        0x3c092631,		/* lui t1, 0x2631 */
        0x3529ffff,		/* ori t1, t1, 0xffff: addiu s1, s1, -1 */
        0x2411000c,		/* addiu s1, zero, 12 */
        0xac691000,		/* loop: sw t1, 0x1000(v1) */
        0x1620fffe,		/* bne s1, zero, loop: 80010ffc */
        0x2631fffe,		/* addiu s1, s1, -2: 80011000 */
        0,			/* the end of the spill */
        0x1000ffff, 0,
    };
    const u32 P = 0x10ffc / 4 / PAGE_WORDS, Q = P + 1, qw = Q * PAGE_WORDS;
    int keep;

    stop_cycle = 600;
    check_program(load, sizeof(load) / 4, 0x80010ff0, 0);
    assert(!rec.stats.reason[RV32REC_X_EXEC] && !rec.stats.reason[RV32REC_X_SLOT]);
    assert(rec.spill[P] && (rec.code_bits[qw / 32] & 1));
    assert(rec.page_code[Q] & RV32REC_PAGE_CODE);
    check_program(load_branch, sizeof(load_branch) / 4, 0x80010ff0, 0);
    assert(!rec.stats.reason[RV32REC_X_EXEC] && !rec.stats.reason[RV32REC_X_SLOT]);
    /* The same for Q's word 1: the loop rewrites the slot of its branch in
       Q's word 0 */
    {
        static const u32 smc1[] = {
            0x3c038001, 0x3c092631, 0x3529ffff, 0x2411000c,
            0xac691004,		/* loop: sw t1, 0x1004(v1): Q's word 1 */
            0,			/* 80010ffc */
            0x1620fffd,		/* bne s1, zero, loop: 80011000 */
            0x2631fffe,		/* addiu s1, s1, -2: 80011004 */
            0,
            0x1000ffff, 0,
        };

        stop_cycle = 200;
        check_program(smc1, sizeof(smc1) / 4, 0x80010fe8, 0);
        assert(rec.stats.reason[RV32REC_X_DIRTY]);
        assert(((u32 *)ram)[0x11004 / 4] == SWAPu32(0x2631ffff));
        stop_cycle = 600;
    }
    check_spill_phase();
    check_program(branch, sizeof(branch) / 4, 0x80010fe8, 0);
    /* The generated store to the slot word goes through Clear and drops
       the running block each pass */
    assert(!rec.stats.reason[RV32REC_X_SLOT] && rec.stats.reason[RV32REC_X_DIRTY]);

    /* Q's word 2 is past the spill; Q's own blocks go with a write to them,
       which keeps Q a code page with its first words marked; word 0 (and
       word 1) then drop P */
    check_program(load, sizeof(load) / 4, 0x80010ff0, 0);
    assert(rec.blocks[0x10ff0 / 4] && rec.spill[P]);
    psxRec.Clear(0x80011008, 1);
    assert(rec.blocks[0x10ff0 / 4]);
    mark_word(qw + 5);
    psxRec.Clear(0x80011014, 1);
    assert(!rec.blocks[qw + 5] && rec.blocks[0x10ff0 / 4]);
    assert((rec.page_code[Q] & RV32REC_PAGE_CODE) && (rec.code_bits[qw / 32] & 3) == 3);
    psxRec.Clear(0x80011000, 1);
    assert(!rec.blocks[0x10ff0 / 4] && !rec.spill[P]);
    check_program(load, sizeof(load) / 4, 0x80010ff0, 0);
    psxRec.Clear(0x80011004, 1);
    assert(!rec.blocks[0x10ff0 / 4] && !rec.spill[P]);
    /* Byte and halfword writes anywhere in Q's first 8 bytes drop P */
    for (u32 off = 0; off < 8; off += 3) {
        check_program(load, sizeof(load) / 4, 0x80010ff0, 0);
        assert(rec.blocks[0x10ff0 / 4]);
        psxRec.Clear(0x80011000 + off, 1);
        assert(!rec.blocks[0x10ff0 / 4]);
    }
    /* A range ending at Q's word 0, through a KUSEG mirror */
    check_program(load, sizeof(load) / 4, 0x80010ff0, 0);
    psxRec.Clear(0x00210ff8, 3);
    assert(!rec.blocks[0x10ff0 / 4]);

    /* P - 1 covers P's word 0 and P covers Q's: a write to Q's word 0
       drops P only, one to P's word 0 then drops P - 1 */
    flush_all();
    rec.blocks[qw - PAGE_WORDS - 1] = code_addr(rec.code);
    mark_covered(qw - PAGE_WORDS - 1, 2);
    rec.blocks[qw - 1] = code_addr(rec.code);
    mark_covered(qw - 1, 2);
    mark_word(qw + 5);
    psxRec.Clear(0x80011014, 1);
    assert(rec.blocks[qw - 1] && rec.blocks[qw - PAGE_WORDS - 1]);
    psxRec.Clear(0x80011000, 1);
    assert(!rec.blocks[qw - 1] && rec.blocks[qw - PAGE_WORDS - 1]);
    psxRec.Clear(0x80000000 + 4 * (qw - PAGE_WORDS), 1);
    assert(!rec.blocks[qw - PAGE_WORDS - 1]);

    /* A block that stops before the page end was still given Q's words:
       they count as read (lookahead) */
    flush_all();
    {
        static const u32 stop[] = { 0x1000ffff, 0 };	/* b .: 80010ff4 */

        load_words(0x80010ff4, stop, 2);
        compile_at(0x80010ff4);
        assert(rec.spill[P] && (rec.code_bits[qw / 32] & 3) == 3);
        psxRec.Clear(0x80011004, 1);
        assert(!rec.blocks[0x10ff4 / 4]);
    }

    /* The last page takes no next word; a range wrapping to word 0 does
       not look at a page before 0 */
    assert(block_words(RAM_WORDS - 1) == 1 && block_words(RAM_WORDS - PAGE_WORDS) == PAGE_WORDS);
    assert(block_words(PAGE_WORDS - 1) == 1 + SPILL_WORDS);
    assert(block_words(0) == PAGE_WORDS + SPILL_WORDS);
    flush_all();
    mark_word(RAM_WORDS - 1);
    psxRec.Clear(0x801ffffc, 2);
    assert(!rec.spill[PAGES - 1] && !rec.blocks[RAM_WORDS - 1]);

    /* A load run in Q takes up to SPILL_MAX words: P records the words
       it covers, a write past them keeps P's block and one in them drops
       it; Q's own invalidation keeps them as P's code words */
    {
        u32 *m = (u32 *)psxRegs.ptrs.psxM;

        flush_all();
        for (unsigned k = 0; k < SPILL_MAX + 2; k++)
            m[qw + k] = SWAPu32(0x8c620000);	/* lw v0, 0(v1) */
        m[qw - 1] = SWAPu32(0x8c620000);
        assert(block_words(qw - 1) == 1 + SPILL_MAX);
        compile_at(0x80010ffc);
        assert(rec.blocks[qw - 1] && rec.spill[P] == SPILL_MAX);
        assert((rec.code_bits[qw / 32] & 255) == 255);
        psxRec.Clear(0x80000000 + 4 * (qw + SPILL_MAX), 1);
        assert(rec.blocks[qw - 1]);
        psxRec.Clear(0x80000000 + 4 * (qw + SPILL_MAX - 1), 1);
        assert(!rec.blocks[qw - 1] && !rec.spill[P]);
        flush_all();
        m[qw + 3] = 0;			/* the run ends at Q's word 3 */
        m[qw + 4] = SWAPu32(0x1000ffff);	/* b . */
        m[qw + 5] = 0;
        assert(block_words(qw - 1) == 1 + 4);
        compile_at(0x80010ffc);
        assert(rec.blocks[qw - 1] && rec.spill[P] == 4);
        assert((rec.code_bits[qw / 32] & 15) == 15);
        psxRec.Clear(0x80000000 + 4 * (qw + 6), 1);
        assert(rec.blocks[qw - 1] && rec.spill[P] == 4);
        mark_word(qw + 20);
        psxRec.Clear(0x80000000 + 4 * (qw + 20), 1);
        assert(rec.blocks[qw - 1] && (rec.code_bits[qw / 32] & 15) == 15);
        psxRec.Clear(0x80000000 + 4 * (qw + 3), 1);
        assert(!rec.blocks[qw - 1] && !rec.spill[P]);
    }

    /* A step entry at the page end that the interpreter runs (syscall)
       covers its slot word too */
    flush_all();
    ((u32 *)psxRegs.ptrs.psxM)[0x10ffc / 4] = SWAPu32(0x0000000c);
    ((u32 *)psxRegs.ptrs.psxM)[0x11000 / 4] = 0;
    assert(!compile_step(0x80010ffc, 0x10ffc / 4, &keep) && keep);
    assert(rec.spill[P] && (rec.code_bits[qw / 32] & 1));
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
    rv32rec_gte_unr = 0;
    {
        static int task;

        rv32rec_gte_self = &task;
        assert(psxRec.Init() == 0);
        /* The divide's constant for the RTPS routines; the task whose PIE
           use clears the rows bit */
        assert(rv32rec_gte_unr == 0x2000080 && rv32rec_gte_task == &task);
        rv32rec_gte_self = rv32rec_gte_task = NULL;
    }
    assert(rec.blocks == blocks && rec.code_bits == code_bits && rec.links == links);
    assert(rec.code == code);
    rec.env.ram = RAM_ADDR;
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
static struct { u32 pc, cycle, sub, seen; } cb_log[2][1024];
static unsigned cb_n[2], cb_nested;
/* The JIT run calls psxCpu->ExecuteBlocks for up to cb_chunk units, as
   softCallRun() does, and logs the state after each call; 0: one
   ExecuteBlock per unit. cb_skew: a nested callback ran inside such a
   call, so the log entries do not line up. */
static unsigned cb_chunk, cb_skew, cb_units[2], cb_cont_total;
static u8 cb_logged[2][1024];
/* branchSeen after each unit of the JIT run with one ExecuteBlock per unit,
   and whether that run had interpreter fallbacks (cb_int), whose places
   depend on which blocks were built */
static u32 cb_seen[1024], cb_seen_int;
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
/* Nonzero: the subCycle callback runs start from (check_tick()) */
static u32 tick_cb_sub;

/* psxBiosSoftcallEnded() */
static int cb_ended(void)
{
    return psxRegs.pc == CB_RA || psxRegs.pc == psxRegs.GPR.n.k0
        || psxRegs.pc == 0x80000080;
}

#ifndef RV32REC_TEST_BIOS
int psxBiosSoftcallEnded(void)
{
    return cb_ended();
}
#endif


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
        unsigned n = cb_n[cb_run]++, ran = 1;

        if (cb_run && cb_chunk) {
            u32 k = cb_lim_max - lim, nest = cb_nested;

            if (k > cb_chunk)
                k = cb_chunk;
            ran = psxCpu->ExecuteBlocks(&psxRegs, k);
            assert(ran >= 1 && ran <= k);
            cb_skew |= cb_nested != nest;
            lim += ran - 1;
            n += ran - 1;
            cb_n[cb_run] += ran - 1;
        } else if (cb_run)
            psxCpu->ExecuteBlock(&psxRegs, EXEC_CALLER_HLE);
        else
            psxInt.ExecuteBlock(&psxRegs, EXEC_CALLER_HLE);
        cb_units[cb_run] += ran;
        assert(n < 1024);
        cb_logged[cb_run][n] = 1;
        cb_log[cb_run][n].pc = psxRegs.pc;
        cb_log[cb_run][n].cycle = psxRegs.cycle;
        cb_log[cb_run][n].sub = psxRegs.subCycle;
        cb_log[cb_run][n].seen = psxRegs.branchSeen;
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
    cb_n[cb_run] = cb_units[cb_run] = 0;
    memset(cb_logged[cb_run], 0, sizeof(cb_logged[0]));
    Config.HLE = 1;
    if (cb_prepare)
        cb_prepare();
    if (tick_cb_sub)
        psxRegs.subCycle = tick_cb_sub;
}

static void cb_vsync_check(void)
{
    psxRegs.biosBranchCheck = 0x80030040;
}

static void cb_hooked(void)
{
    psxRegs.biosFuncsHooked = 1;
}

/* A nested callback from the BIOS jump hook */
static void cb_jump_nested(void)
{
    u32 pc = psxRegs.pc;

    cb_nested++;
    cb_soft_call(0x80030200);
    psxRegs.pc = pc;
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

/* Another main program for cb_check(), or NULL */
static const u32 *cb_main;
static unsigned cb_main_n;

/* Runs the main program, whose HLE op calls the functions, in both
   modes and compares the ExecuteBlock results. */
static void cb_check(const u32 *funcs, unsigned n, const u32 *code, unsigned count)
{
    /* li v0, 5; HLE op; nop; addiu v1, 1; b .; nop */
    const u32 main[] = {ADDIU(2, 0, 5), 0xec000001, 0, ADDIU(3, 3, 1),
        BEQ(0, 0, -1), 0};

    memcpy(cb_funcs, funcs, n * 4);
    cb_nfuncs = n;
    if (cb_main)
        load_words(0x80010000, cb_main, cb_main_n);
    else
        load_words(0x80010000, main, 6);
    load_words(0x80030000, code, count);
    load_words(0x80000080, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    load_words(0x80000040, (const u32[]){BEQ(0, 0, -1), 0}, 2);
    /* Reads v0, so a pending v0 load runs it at BEFORE_SAVE. */
    load_words(CB_RA, (const u32[]){ADDU(3, 2, 0), 0, BEQ(0, 0, -1), 0}, 4);
    stop_cycle = 4000;
    /* One ExecuteBlock per unit first (its branchSeen values), then chunked
       runs; the last run, one per unit again, leaves the counters the
       callers check. */
    static const unsigned chunks[] = {0, 1, 2, 3, 5, 0x100000, 0};
    unsigned nested = cb_nested, gte = gte_calls, cop2_mem = cop2_mem_calls;
    unsigned partial = partial_calls;

    for (unsigned c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
        cb_chunk = chunks[c];
        cb_skew = 0;
        cb_nested = nested;
        gte_calls = gte;
        cop2_mem_calls = cop2_mem;
        partial_calls = partial;
        cb_prepares = 0;
        rec.stats.cb_code = rec.stats.cb_int = rec.stats.cb_req = rec.stats.cb_cont = 0;
        memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
        memset(rec.stats.direct, 0, sizeof(rec.stats.direct));
        run_check(0x80010000, ~0u, cb_before);
        assert(cb_prepares == 2 && cb_units[0] == cb_units[1]);
        cb_cont_total += rec.stats.cb_cont;
        if (!cb_chunk) {
            assert(cb_n[0] == cb_n[1] && !rec.stats.cb_cont);
            for (unsigned i = 0; i < cb_n[1]; i++) {
                assert(cb_log[0][i].pc == cb_log[1][i].pc && cb_log[0][i].cycle == cb_log[1][i].cycle
                    && cb_log[0][i].sub == cb_log[1][i].sub);
                if (!c)
                    cb_seen[i] = cb_log[1][i].seen;
                else
                    assert(cb_log[1][i].seen == cb_seen[i]);
                cb_seen_int = rec.stats.cb_int;
            }
        } else if (!cb_skew) {
            /* The state after each call as after that many units; branchSeen
               as the JIT leaves it with one ExecuteBlock per unit. */
            assert(cb_n[0] == cb_n[1]);
            for (unsigned i = 0; i < cb_n[1]; i++)
                assert(!cb_logged[1][i] || (cb_logged[0][i] && cb_log[0][i].pc == cb_log[1][i].pc
                    && cb_log[0][i].cycle == cb_log[1][i].cycle && cb_log[0][i].sub == cb_log[1][i].sub
                    && (cb_seen_int || rec.stats.cb_int || cb_log[1][i].seen == cb_seen[i])));
        }
    }
    cb_chunk = 0;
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
    /* The return to CB_RA through a compiled block there: the end test of
       generated code stops at its head. */
    cb_compile = CB_RA;
    cb_before = cb_precompile;
    cb_check((const u32[]){0x80030000}, 1, a, 23);
    cb_before = NULL;
    /* Called twice, so the second call finds compiled code */
    cb_check((const u32[]){0x80030000, 0x80030000}, 2, a, 23);
    /* A fused branch to a delay slot, which has no label: an event due at
       it continues at the same exit as the branch */
    {
        static const u32 d[] = {
            ADDU(17, 31, 0),	/* s1 = ra */
            ADDIU(8, 0, 6),	/* t0 = 6 */
            ADDIU(8, 8, -1),	/* loop */
            0x310a0001,	/* andi t2, t0, 1 */
            BEQ(10, 0, 2),	/* to the delay slot below */
            ADDIU(12, 12, 1),
            BNE(8, 0, -5),
            ADDIU(13, 13, 1),
            ADDU(31, 17, 0),
            JR(31),
            ADDIU(15, 15, 1),
        };

        cb_check((const u32[]){0x80030000, 0x80030000}, 2, d, 11);
    }

    /* Events due in the middle of a callback loop: scheduled by an I/O
       write (the helper recomputes the budget), after cycles added by
       I/O, and after MFLO stalls (stall_add). Generated code goes on only
       up to the unit boundary where the event is due. */
    for (unsigned v = 0; v < 9; v++) {
        static const int mults[] = {CYCLE_MULT_DEFAULT, 133, 175};
        unsigned stalls = stall_add_calls;

        cycle_mult = mults[v / 3];

        n = 0;
        b[n++] = LUI(10, 0x1f80);
        b[n++] = ORI(10, 10, 0x1108);	/* t2 = IO_EVENT */
        /* Units that go on in generated code first */
        b[n++] = ADDIU(8, 0, 6);
        b[n++] = ADDIU(8, 8, -1);
        b[n++] = BNE(8, 0, -2);
        b[n++] = 0;
        /* With stalls, the event falls inside the first one. */
        b[n++] = ADDIU(9, 0, v % 3 == 2 ? 12 : 37);
        b[n++] = SW(9, 0, 10);	/* the event */
        b[n++] = ADDIU(8, 0, 24);
        if (v % 3 == 1)
            b[n++] = SW(9, -4, 10);	/* IO_BUMP: 37 cycles more */
        b[n++] = ADDIU(8, 8, -1);	/* loop */
        if (v % 3 == 2) {
            b[n++] = 0x0128001a;	/* div t1, t0 */
            b[n++] = 0x00006012;	/* mflo t4: a long stall */
        }
        b[n++] = BNE(8, 0, v % 3 == 2 ? -4 : -2);
        b[n++] = ADDIU(11, 11, 1);
        b[n++] = JR(31);
        b[n++] = 0;
        event_hits = 0;
        cb_check((const u32[]){0x80030000}, 1, b, n);
        assert(event_hits >= 1 && (v % 3 < 2 || stall_add_calls > stalls));
    }
    cycle_mult = CYCLE_MULT_DEFAULT;

    /* A callback that ends on the last unit the limit allows, and the same
       with one unit fewer allowed: it stops at the limit. */
    for (unsigned k = 0; k < 2; k++) {
        cb_lim_max = 12 - k;
        cb_check((const u32[]){0x80030000}, 1, a, 23);
        assert(cb_n[1] == 11 - k && cb_log[1][cb_n[1] - 1].pc == (k ? 0x80030044 : CB_RA));
    }
    cb_lim_max = 64;

    /* A pool value written before a not-taken branch and read after it,
       with the unit boundary between gone on in generated code */
    n = 0;
    b[n++] = ADDIU(8, 0, 6);
    b[n++] = ADDIU(8, 8, -1);
    b[n++] = BNE(8, 0, -2);
    b[n++] = 0;
    b[n++] = ADDIU(13, 13, 5);	/* t5 */
    b[n++] = BEQ(13, 0, 3);	/* not taken */
    b[n++] = ADDIU(14, 13, 1);
    b[n++] = ADDU(15, 13, 14);
    b[n++] = ADDU(24, 13, 15);
    b[n++] = JR(31);
    b[n++] = ADDU(25, 13, 24);
    cb_check((const u32[]){0x80030000}, 1, b, n);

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
       a miss, then a hit with the target compiled first. The site has no
       code cache here (with one, its first hit trains it through a JUMP
       exit, check_jrc3()). */
    int any = jrc_any;

    jrc_any = 0;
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
    jrc_any = any;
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

    /* After units that went on in generated code: a return through a
       compiled block at k0, and a jump to a compiled block at 0x80000080,
       end the call at the head of that block. */
    for (unsigned v = 0; v < 2; v++) {
        memset(b, 0, sizeof(b));
        n = 0;
        b[n++] = ADDIU(8, 0, 6);
        b[n++] = ADDIU(8, 8, -1);
        b[n++] = BNE(8, 0, -2);
        b[n++] = 0;
        if (!v) {
            b[n++] = LUI(26, 0x8003);
            b[n++] = ORI(26, 26, 0x100);
            b[n++] = JR(26);
        } else
            b[n++] = 0x08000020;	/* j 0x80000080 */
        b[n++] = ADDIU(9, 9, 1);
        b[0x100 / 4] = BEQ(0, 0, -1);
        cb_compile = v ? 0x80000080 : 0x80030100;
        cb_before = cb_precompile;
        cb_check((const u32[]){0x80030000}, 1, b, 0x100 / 4 + 2);
        cb_before = NULL;
        assert(psxRegs.GPR.r[9] == 1);
    }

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
    /* The same branch after units that went on in generated code, the
       next event far ahead: it still leaves for the check. */
    n = 0;
    b[n++] = ADDIU(9, 0, 6);
    b[n++] = ADDIU(9, 9, -1);
    b[n++] = BNE(9, 0, -2);
    b[n++] = 0;
    b[n++] = ADDIU(8, 8, 1);
    b[n] = BEQ(0, 0, 0x40 / 4 - (n + 1));	/* to 0x80030040 */
    n++;
    b[n++] = ADDIU(8, 8, 1);
    while (n < 0x40 / 4)
        b[n++] = 0;
    b[n++] = JR(31);
    b[n++] = 0;
    cb_check((const u32[]){0x80030000}, 1, b, n);
    assert(bios_hits == 1 && psxRegs.GPR.r[8] == 2);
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

    /* Nested callbacks while C finishes a run that went on in generated
       code: the vsync check runs an HLE op (the core's hack with v0 = 1),
       and the BIOS jump hook calls a function. */
    for (unsigned v = 0; v < 2; v++) {
        memset(b, 0, sizeof(b));
        n = 0;
        b[n++] = ADDIU(9, 0, 6);
        b[n++] = ADDIU(9, 9, -1);
        b[n++] = BNE(9, 0, -2);
        b[n++] = 0;
        if (!v) {
            b[n++] = ADDIU(2, 0, 1);
            b[n] = BEQ(0, 0, 0x40 / 4 - (n + 1));	/* to the check */
            n++;
            b[n++] = 0;
            b[0x40 / 4] = 0xec000001;
            b[0x40 / 4 + 1] = JR(31);
        } else {
            b[n++] = LUI(10, 0x8000);
            b[n++] = ORI(10, 10, 0xa0);
            b[n++] = JR(10);
        }
        b[0x200 / 4] = ADDIU(11, 11, 1);
        b[0x200 / 4 + 1] = JR(31);
        load_words(0x800000a0, (const u32[]){JR(31), 0}, 2);
        cb_prepare = v ? cb_hooked : cb_vsync_check;
        bios_exec = !v;
        bios_nested = v ? cb_jump_nested : NULL;
        cb_nested = 0;
        cb_check((const u32[]){0x80030000}, 1, b, 0x200 / 4 + 3);
        assert(cb_nested >= 1 && psxRegs.GPR.r[11] >= 1);
    }
    bios_exec = 0;
    bios_nested = NULL;
    cb_prepare = NULL;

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
    /* Training exits of the JR ra code cache leave as JR exits. */
    assert(rec.stats.reason[RV32REC_X_JUMP] == rec.stats.jrc_trains);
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
    /* A 0-cycle stall in a callback still sets the budget, so the code
       leaves at the next unit: a GTE command (NCLIP, 8 cycles) or MFLO
       after MULT with 15 cycles, as many words after the producer as
       take those cycles; one word more takes longer and needs no check. */
    for (int md = 0; md < 2; md++) {
        u32 step = 0x10000 * cycle_mult / 100, lat = md ? 15 : 8, cont[2];
        unsigned j = 1;

        while (((u64)j * step >> 16) < lat)
            j++;
        assert(((u64)j * step >> 16) == lat);
        for (int k = 0; k < 2; k++) {
            unsigned loop, before = cb_cont_total;

            n = 0;
            b[n++] = ADDU(17, 31, 0);
            b[n++] = ADDIU(8, 0, 6);
            b[n++] = LUI(2, 0x4000);
            b[n++] = ADDIU(3, 0, 77);
            loop = n;
            b[n++] = md ? 0x00430018 : NCLIP;	/* mult v0, v1 */
            for (unsigned i = 1; i < j + k; i++)
                b[n++] = ADDIU(9, 9, 1);
            b[n++] = md ? 0x00002812 : NCLIP;	/* mflo a1 */
            for (unsigned i = 0; i < 24; i++)
                b[n++] = ADDIU(10, 10, 1);
            b[n++] = ADDIU(8, 8, -1);
            b[n] = BNE(8, 0, (int)loop - (int)n - 1);
            n++;
            b[n++] = 0;
            b[n++] = ADDU(31, 17, 0);
            b[n++] = JR(31);
            b[n++] = 0;
            cb_prepare = cb_cu2;
            cb_check((const u32[]){0x80030000}, 1, b, n);
            cb_prepare = NULL;
            cont[k] = cb_cont_total - before;
        }
        assert(cont[0] == cont[1]);
    }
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
    /* SWL and SWR, in the body and in delay slots, merged inline */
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
    assert(partial_calls == 0 && rec.stats.cb_req == 0 && rec.stats.cb_code >= 2);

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
    /* Chunked runs went on in generated code. */
    printf("callback units continued in generated code: %u\n", cb_cont_total);
    assert(cb_cont_total > 0);
}

/* The pcs that end a callback other than k0 (0x80001000, 0x80000080):
   their blocks leave from the head check; islands still compare them.
   Callbacks that get there by a linked jump, a JR, an in-block branch, a
   jump at a block end and a branch not taken, and a normal run through
   both. */
#define CS_J(a)		(0x08000000 | ((a) >> 2 & 0x3ffffff))
static void check_cb_stop(void)
{
    /* A loop, then a jump to the return address */
    static const u32 linked[] = {
        ADDIU(8, 0, 3), ADDIU(8, 8, -1), BNE(8, 0, -2), 0,
        CS_J(CB_RA), 0,
    };
    /* A loop, then JR ra: the JR lookup enters 0x80001000 at its check */
    static const u32 ret_jr[] = {
        ADDIU(8, 0, 3), ADDIU(8, 8, -1), BNE(8, 0, -2), 0, JR(31), 0,
    };
    /* JR and J to the exception vector */
    static const u32 vec_jr[] = {
        LUI(8, 0x8000), ORI(8, 8, 0x80), ADDIU(9, 9, 1), JR(8), 0,
    };
    static const u32 vec_j[] = {
        ADDIU(9, 9, 1), CS_J(0x80000080), 0,
    };
    /* At 0x80000fe0: a loop and a taken conditional branch to 0x80001000,
       which the block runs on to */
    static const u32 label[] = {
        ADDIU(8, 0, 2), ADDIU(8, 8, -1), BNE(8, 0, -2), ADDIU(10, 0, 1),
        BNE(10, 0, 3), 0, ADDIU(9, 9, 1), ADDIU(9, 9, 1),
    };
    /* Normal mode: 0x80010000 -> 0x80000080 (loop) -> 0x80001000 -> back */
    static const u32 n_main[] = {CS_J(0x80000080), 0};
    static const u32 n_vec[] = {
        ADDIU(8, 0, 4), ADDIU(8, 8, -1), BNE(8, 0, -2), 0, CS_J(CB_RA), 0,
    };
    static const u32 n_ra[] = {ADDIU(9, 9, 1), CS_J(0x80000080), 0};

    ff_on = 0;
    prepare = prepare_cb;
    test_hle = cb_hle_op;
    /* Events far ahead, so boundaries go on in generated code */
    cb_future = 1;
    /* With and without a block at 0x80001000 to link to */
    for (unsigned pre = 0; pre < 2; pre++) {
        cb_compile = CB_RA;
        cb_before = pre ? cb_precompile : NULL;
        cb_check((const u32[]){0x80030000}, 1, linked, sizeof(linked) / 4);
        cb_check((const u32[]){0x80030000}, 1, ret_jr, sizeof(ret_jr) / 4);
    }
    cb_before = NULL;
    cb_check((const u32[]){0x80030000}, 1, vec_jr, sizeof(vec_jr) / 4);
    cb_check((const u32[]){0x80030000}, 1, vec_j, sizeof(vec_j) / 4);
    load_words(0x80000fe0, label, sizeof(label) / 4);
    cb_check((const u32[]){0x80000fe0, 0x80000fe0}, 2, (const u32[]){0}, 1);
    /* A branch not taken (on a loaded word) whose next word is the stop
       pc, with and without a load in its slot; then the stop pc as a
       delay slot and run on to in sequence (no unit boundary there) */
    for (unsigned k = 0; k < 5; k++) {
        static const u32 nt[][6] = {
            {LUI(10, 0x8002), LW(12, 0, 10), ADDIU(9, 9, 1), ADDIU(9, 9, 1),
             BEQ(12, 0, -2), 0},
            {LUI(10, 0x8002), LW(12, 0, 10), ADDIU(9, 9, 1), ADDIU(9, 9, 1),
             BEQ(12, 0, -2), LW(11, 4, 10)},
            {LUI(10, 0x8002), LW(12, 0, 10), ADDIU(9, 9, 1), ADDIU(9, 9, 1),
             BEQ(12, 0, -2), 0},
            {LUI(10, 0x8002), LW(12, 0, 10), ADDIU(9, 9, 1), ADDIU(9, 9, 1),
             ADDIU(9, 9, 1), BEQ(12, 0, 1)},
            {LUI(10, 0x8002), LW(12, 0, 10), ADDIU(9, 9, 1), ADDIU(9, 9, 1),
             ADDIU(9, 9, 1), ADDIU(9, 9, 1)},
        };
        u32 at = k == 2 ? 0x80000068 : 0x80000fe8;

        load_words(at, nt[k], 6);
        cb_check((const u32[]){at, at}, 2, (const u32[]){0}, 1);
    }
    cb_future = 0;
    prepare = NULL;
    test_hle = NULL;
    ff_on = 1;

    stop_cycle = 4000;
    load_words(0x80010000, n_main, 2);
    load_words(0x80000080, n_vec, sizeof(n_vec) / 4);
    load_words(CB_RA, n_ra, sizeof(n_ra) / 4);
    run_check(0x80010000, 0, NULL);
    assert(psxRegs.GPR.r[9] > 2);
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
    /* A failed T1 guard runs its access as a request. */
    if (!requests)
        assert(exec_calls == 0 || (rv32rec_t1_force && exec_calls <= t1_run_fails));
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
    assert(exec_calls == 0);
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

/* Entry with load slots. Layouts: 0 ready, 1 delayed, 2 both. */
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

static void check_step_link_gates(void)
{
    const u32 pc = 0x80010000, target = pc + 4;
    u32 word, source_word, link_index;
    struct link *l;
    struct step *s;
    u8 *body, *gate;
    int keep;

    load_words(pc, (const u32[]){ADDU(9, 8, 2), 0, BEQ(0, 0, -1), 0}, 4);
    program_pc = pc;
    setup_program();
    jit_setup();
    assert(ram_word(target, &word) && compile(target, word));
    assert(ram_word(pc, &source_word));
    body = compile_step(pc, source_word, &keep);
    assert(body && keep && !rec.failed);
    s = step_set(pc);
    s->pc = pc;
    s->body = body;
    s->valid = 1;
    link_index = rec.link_head[word / PAGE_WORDS];
    assert(link_index != NO_LINK);
    l = &rec.links[link_index];
    assert(l->prepare && l->target == target && l->linked && link_live(l));
    gate = l->slot - l->prepare;
    assert(!memcmp(gate, &(const u32){RV32_NOP_WORD}, 4));
    walk_links(word / PAGE_WORDS);
    assert(!l->linked && memcmp(gate, &(const u32){RV32_NOP_WORD}, 4));
    link_to(target, find_block(target));
    assert(l->linked && !memcmp(gate, &(const u32){RV32_NOP_WORD}, 4));
    /* A retired step block: its records go when it is freed. */
    retire(span_at(body - rec.code), 0);
    assert(!s->valid);
    link_to(target, find_block(target));
    assert(rec.link_head[word / PAGE_WORDS] == link_index);
    drain();
    assert(rec.link_head[word / PAGE_WORDS] != link_index);
    jit_free();
    psxInt.Shutdown();
}

/* MFC0 runs directly only when the fetched word is the RAM word: the
   fetched rd decides a reserved instruction exception. Both cases match
   one interpreter instruction, with and without pending loads. */
static u32 mf_fetch_word;

static u32 mf_fetch(psxRegisters *regs, const uintptr_t *lut, u32 pc)
{
    return pc == 0x80010000 ? mf_fetch_word : fetch_program(regs, lut, pc);
}

static void check_mfc0_direct(void)
{
    static const u32 pairs[][2] = {
        {0x40096000, 0x40090000},	/* RAM mfc0 t1, SR; fetched rd 0 */
        {0x40090000, 0x40096000},	/* RAM rd 0; fetched SR */
        {0x40096000, 0x40096000},
        {0x40096000, 0x40097000},	/* fetched EPC */
    };

    any_exc_test = 1;
    for (unsigned k = 0; k < sizeof(pairs) / sizeof(*pairs); k++)
    for (int pend = 0; pend < 2; pend++) {
        psxRegisters before, ref;

        load_words(0x80010000, (const u32[]){pairs[k][0], 0, BEQ(0, 0, -1), 0}, 4);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        mf_fetch_word = pairs[k][1];
        psxRegs.ptrs.intFetch = mf_fetch;
        psxRegs.CP0.n.SR = 0x1234;
        psxRegs.CP0.n.EPC = 0x80012340;
        psxRegs.next_interupt = 0x40000000;
        if (pend) {
            psxRegs.dloadSel = 1;
            psxRegs.dloadReg[0] = 9;
            psxRegs.dloadVal[0] = 0x99;
            psxRegs.dloadReg[1] = 10;
            psxRegs.dloadVal[1] = 0xaa;
        }
        before = psxRegs;
        execIOne(&psxRegs);
        ref = psxRegs;
        psxRegs = before;
        run_request(&psxRegs, RV32REC_X_COP0);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(!memcmp(&psxRegs.CP0, &ref.CP0, sizeof(ref.CP0)));
        assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle
            && psxRegs.subCycle == ref.subCycle);
        assert(psxRegs.dloadSel == ref.dloadSel);
        assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
        assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
        jit_free();
        psxInt.Shutdown();
    }
    any_exc_test = 0;
}

/* A load request (an unbuilt slow path or a failed T1 guard) runs the
   fetched word: a fetch other than the RAM word runs as the interpreter
   runs it, in both request kinds. */
static void check_fetch_mismatch(void)
{
    static const u32 ram_w = 0x8c880000;	/* lw t0, 0(a0) */
    static const u32 fetched[] = {
        0x25290005,	/* addiu t1, t1, 5 */
        0x8c8a0004,	/* lw t2, 4(a0) */
        0x8c880000,	/* the RAM word */
    };
    static const int reasons[] = {RV32REC_X_EXEC, RV32REC_X_GUARD};

    for (unsigned k = 0; k < sizeof(fetched) / sizeof(*fetched); k++)
    for (unsigned r = 0; r < 2; r++) {
        psxRegisters before, ref;

        load_words(0x80010000, (const u32[]){ram_w, 0, BEQ(0, 0, -1), 0}, 4);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        mf_fetch_word = fetched[k];
        psxRegs.ptrs.intFetch = mf_fetch;
        psxRegs.next_interupt = 0x40000000;
        ((u32 *)ram)[0x20000 / 4] = SWAP32(0x11223344);
        ((u32 *)ram)[0x20004 / 4] = SWAP32(0x55667788);
        before = psxRegs;
        execIOne(&psxRegs);
        ref = psxRegs;
        psxRegs = before;
        run_request(&psxRegs, reasons[r]);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle
            && psxRegs.subCycle == ref.subCycle);
        assert(psxRegs.dloadSel == ref.dloadSel);
        assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
        assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
        jit_free();
        psxInt.Shutdown();
    }
}

/* A requested word in a step block: a branch with its slot ends a
   guest branch, shown in branchSeen as after the interpreter, and the
   state matches one interpreter instruction. A pc whose request is being
   run is not run again (step_busy_pc). */
static int sr_force, sr_enters;

/* Generated code entry that once leaves at once with a request for pc */
static u64 sr_enter(psxRegisters *regs, void *body, s32 budget, u32 tg, u32 tm, u32 s3)
{
    sr_enters++;
    if (sr_force) {
        sr_force = 0;
        return RV32REC_X_EXEC << 1 | (u64)s3 << 32;
    }
    return sim_enter(regs, body, budget, tg, tm, s3);
}

static unsigned sr_alt;
static uintptr_t sr_low, sr_high;

/* As sr_enter, sr_alt times in turn at 0x80010000 and 0x80010008, noting
   the C stack it runs on */
static u64 sr_alt_enter(psxRegisters *regs, void *body, s32 budget, u32 tg, u32 tm, u32 s3)
{
    /* The frame itself: ASan may put locals on a separate fake stack */
    uintptr_t a = (uintptr_t)__builtin_frame_address(0);

    sr_low = a < sr_low ? a : sr_low;
    sr_high = a > sr_high ? a : sr_high;
    sr_enters++;
    if (sr_alt) {
        sr_alt--;
        regs->pc = regs->pc == 0x80010000 ? 0x80010008 : 0x80010000;
        return RV32REC_X_EXEC << 1 | (u64)s3 << 32;
    }
    return sim_enter(regs, body, budget, tg, tm, s3);
}

static int sr_found;

/* As sim_enter; notes whether the block at 0x80010000 is still there */
static u64 sr_drop_enter(psxRegisters *regs, void *body, s32 budget, u32 tg, u32 tm, u32 s3)
{
    sr_found = find_block(0x80010000) != NULL;
    return sim_enter(regs, body, budget, tg, tm, s3);
}

static int sr_fail_at;

/* Counts entries; with sr_fail_at, the first one leaves at once with a
   failed T1 guard at 0x80010008, and the next publication fails. */
static u64 sr_fail_enter(psxRegisters *regs, void *body, s32 budget, u32 tg, u32 tm, u32 s3)
{
    (void)body; (void)budget; (void)tg; (void)tm;
    sr_enters++;
    assert(sr_fail_at);
    sr_fail_at = 0;
    rec_t1_fail[0] = 0x80010000;
    rec_t1_fail[1] = regs->pc = 0x80010008;
    publish_left = 1;
    return RV32REC_X_GUARD << 1 | (u64)s3 << 32;
}

/* The block at 0x80010000, linked from a block at 0x80010100, and step
   blocks of its LWL words at 0x80010000 and 0x80010008 */
static void sr_fail_setup(void)
{
    u32 word;

    load_words(0x80010000, (const u32[]){LWL(8, 1, 4), 0, LWL(9, 1, 4), 0,
        BEQ(0, 0, -1), 0}, 6);
    load_words(0x80010100, (const u32[]){0x08000000 | (0x80010000 >> 2 & 0x3ffffff), 0}, 2);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    psxRegs.next_interupt = 0x40000000;
    assert(ram_word(0x80010000, &word) && compile(0x80010000, word));
    assert(ram_word(0x80010100, &word) && compile(0x80010100, word));
    psxRegs.pc = 0x80010008;
    assert(step_body(&psxRegs));
    psxRegs.pc = 0x80010000;
    assert(step_body(&psxRegs));
    publish_failed = 0;
    sr_enters = 0;
}

static void check_step_request(void)
{
    psxRegisters before, ref;

    load_words(0x80010000, (const u32[]){BEQ(0, 0, 2), ADDIU(9, 9, 5), 0,
        0, ADDIU(10, 10, 1), BEQ(0, 0, -1), 0}, 7);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    psxRegs.next_interupt = 0x40000000;
    psxRegs.branchSeen = 0;
    before = psxRegs;
    execIOne(&psxRegs);
    ref = psxRegs;
    assert(ref.branchSeen);
    psxRegs = before;
    step_busy_pc = 0x80010000;
    assert(!step_request(&psxRegs));
    assert(psxRegs.pc == before.pc && psxRegs.cycle == before.cycle);
    step_busy_pc = 1;
    assert(step_request(&psxRegs) && step_busy_pc == 1);
    assert(psxRegs.branchSeen);
    assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
    assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle
        && psxRegs.subCycle == ref.subCycle);
    jit_free();
    psxInt.Shutdown();

    /* The step block's exit asks for its own pc again (an LWL, which no C
       path runs): the second request runs one interpreter instruction,
       not the step block. */
    load_words(0x80010000, (const u32[]){LWL(8, 1, 4), 0, BEQ(0, 0, -1), 0}, 4);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    psxRegs.next_interupt = 0x40000000;
    before = psxRegs;
    execIOne(&psxRegs);
    ref = psxRegs;
    psxRegs = before;
    rec.enter = sr_enter;
    sr_force = 1;
    sr_enters = 0;
    exec_calls = 0;
    step_busy_pc = 0x80020000;
    assert(step_request(&psxRegs) && !sr_force);
    rec.enter = sim_enter;
    assert(sr_enters == 1 && exec_calls == 1 && step_busy_pc == 0x80020000);
    step_busy_pc = 1;
    assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
    assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle
        && psxRegs.subCycle == ref.subCycle);
    assert(psxRegs.dloadSel == ref.dloadSel);
    assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
    assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
    jit_free();
    psxInt.Shutdown();

    /* Two request sites in turn, each step block's exit asking for the
       other: the requests run one after another on the same stack. */
    load_words(0x80010000, (const u32[]){LWL(8, 1, 4), 0, LWL(9, 1, 4), 0,
        BEQ(0, 0, -1), 0}, 6);
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    psxRegs.next_interupt = 0x40000000;
    rec.enter = sr_alt_enter;
    sr_alt = 40;
    sr_enters = 0;
    sr_low = UINTPTR_MAX;
    sr_high = 0;
    exec_calls = 0;
    assert(step_request(&psxRegs));
    rec.enter = sim_enter;
    assert(sr_enters == 41 && step_busy_pc == 1 && sr_high - sr_low < 256);
    jit_free();
    psxInt.Shutdown();

    /* A guard of the block at 0x80010000 failed at its LWL: the block is
       dropped before the step block runs, which could link back to it. */
    {
        u32 word;

        load_words(0x80010000, (const u32[]){LWL(8, 1, 4), 0, BEQ(0, 0, -3), 0}, 4);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        psxRegs.next_interupt = 0x40000000;
        assert(ram_word(0x80010000, &word) && compile(0x80010000, word));
        assert(find_block(0x80010000));
        rec_t1_fail[0] = rec_t1_fail[1] = 0x80010000;
        t1_fail(0x80010000, 0x80010000);
        rec.enter = sr_drop_enter;
        sr_found = -1;
        run_request(&psxRegs, RV32REC_X_GUARD);
        rec.enter = sim_enter;
        assert(sr_found == 0 && !rec_t1_dropping);
        jit_free();
        psxInt.Shutdown();
    }

    /* The drop of a failed T1 block fails to publish: no generated code
       runs after it, and the request is left at pc for the dispatcher,
       which runs it once. First before any step block, then before the
       second one. */
    for (int second = 0; second < 2; second++) {
        psxRegisters ref;

        sr_fail_setup();
        if (!second) {
            rec_t1_fail[0] = rec_t1_fail[1] = 0x80010000;
            t1_fail(0x80010000, 0x80010000);
            publish_left = 1;
        }
        before = psxRegs;
        if (second)
            before.pc = 0x80010008;
        rec.enter = sr_fail_enter;
        sr_fail_at = second;
        /* Requests handled, not instructions run */
        exec_calls = 0;
        run_request(&psxRegs, RV32REC_X_GUARD);
        rec.enter = sim_enter;
        assert(sr_enters == (unsigned)second && rec.failed && step_busy_pc == 1);
        assert(exec_calls == 1u + second);
        /* Nothing ran: the state is as at the request */
        assert(!memcmp(&psxRegs.GPR, &before.GPR, sizeof(before.GPR)));
        assert(psxRegs.pc == before.pc && psxRegs.cycle == before.cycle
            && psxRegs.subCycle == before.subCycle);
        assert(psxRegs.dloadSel == before.dloadSel);
        assert(!memcmp(psxRegs.dloadReg, before.dloadReg, sizeof(before.dloadReg)));
        assert(!memcmp(psxRegs.dloadVal, before.dloadVal, sizeof(before.dloadVal)));
        /* One interpreter step from there is the interpreter's result */
        ref = before;
        execIOne(&ref);
        execIOne(&psxRegs);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)) && psxRegs.pc == ref.pc);
        assert(psxRegs.cycle == ref.cycle && psxRegs.subCycle == ref.subCycle);
        assert(psxRegs.dloadSel == ref.dloadSel);
        assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
        assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
        publish_left = 0;
        publish_failed = 0;
        jit_free();
        psxInt.Shutdown();
    }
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
        {0x40096000, 0},	/* mfc0 t1, SR: runs in C */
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

    /* An instruction that needs the interpreter (mtc0 zero, BPC; MFC0
       runs directly) is cached as such until its word changes. */
    {
        u32 word;

        load_words(0x80010000, (const u32[]){0x40801800, BEQ(0, 0, -1), 0}, 3);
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
        cursor_skip(0, 0);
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
        rec.stats.steps = rec.stats.step_int = rec.stats.ready_entries = 0;
        run_check(0x80010000, ~0u, NULL);
        any_exc_test = 0;
        prepare = NULL;
        /* MFC0 runs in C. A landing-only entry with a normal body
           can bypass the first step. */
        if (f == 13)
            assert(rec.stats.step_int == 0 && rec.stats.steps >= 1);
        else if (!en_layout)
            assert(rec.stats.ready_entries >= 1);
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
    gte_calls = cop2_mem_calls = partial_calls = exec_calls = mvmva_handler_calls = 0;
    dpcs_handler_calls = gpf_handler_calls = 0;
    stall_moves = stall_add_calls = 0;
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

/* A GTE command as psxCOP2_stall() runs it, with handler h; regs is
   psxRegs, which gteCheckStall() uses. The stall stays in the cycle
   count. */
static void cop2_cmd(psxRegisters *regs, u32 code, u32 n, gte_handler *h)
{
    u32 cycle = regs->cycle, next = regs->next_interupt;

    assert(regs == &psxRegs);
    add_insns(regs, n);
    if (!Config.DisableStalls)
        gteCheckStall(code & 0x3f);
    h(&regs->CP2, code);
    add_insns(regs, -(s32)n);
    if (regs->cycle != cycle || regs->next_interupt != next)
        rec_budget = budget(regs);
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
        rv32rec_gte_forget();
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
        if (memcmp(&psxRegs.CP2, &expected.CP2, sizeof(expected.CP2)))
            for (unsigned j = 0; j < 64; j++)
                if (((u32 *)&psxRegs.CP2)[j] != ((u32 *)&expected.CP2)[j])
                    fprintf(stderr, "CP2[%u] got %08x expected %08x\n", j,
                        ((u32 *)&psxRegs.CP2)[j], ((u32 *)&expected.CP2)[j]);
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

/* A GTE command calls its handler from generated code; a stall adds its
   cycles in the shared check. Busy time around the stall limit, with and
   without stalls. */
static void check_gte_direct(void)
{
    unsigned outcomes[2] = {0};
    int nclip = nclip_on;

    nclip_on = 0;
    for (int stalls = 0; stalls < 2; stalls++)
        for (u32 busy = 1; busy <= 60; busy++) {
            disable_stalls = !stalls;
            gte_busy = busy;
            stop_cycle = 400;
            cop2_n = 0;
            emit_word(NCLIP);
            gte_direct_calls = stall_moves = 0;
            assert(run_gte(NULL, 0) == 1 && exec_calls == 0);
            assert(gte_direct_calls == 1);
            if (!stalls)
                assert(!stall_moves);
            else
                outcomes[stall_moves != 0]++;
        }
    /* Both paths ran with stalls. */
    assert(outcomes[0] && outcomes[1]);
    disable_stalls = 0;
    gte_busy = 0;
    nclip_on = nclip;
}

/* NCLIP through its routine, against the interpreter: all CP2 registers
   and FLAG random first; SXY values with the 32-bit sum, at its bounds,
   past them in both signs and safe sums that take the handler; command
   words with other bits set; stalls on and off. Eight guest registers are
   loaded before each command and used after it, so the pool is full when
   the handler runs; the command sits in a load delay slot. */
static void check_gte_nclip(void)
{
    static const s16 edge[][6] = {
        /* SX0, SY0, SX1, SY1, SX2, SY2 */
        {0, 0, 0, 0, 0, 0},
        {-32768, 0, 0, 32767, 0, -32768},
        {-32768, -32768, -32768, 32767, 32767, -32768},
        {32767, -32768, 32767, 32767, 32767, 0},
        {-16384, 16383, -16384, -16384, 16383, 16383},
        {-32768, -32768, -32768, -32768, -32768, -32768},
        {1023, -1024, -1024, 1023, 1023, 1023},
        {12345, -321, -32768, 30000, 29999, -30001},
        /* Sums 2^31 - 1, 2^31 - 8 and -2^31: in range, through the handler */
        {-32768, -32768, 1, -32767, 0, 32767},
        {-32768, 32766, 32760, -32768, 0, 32767},
        {-32768, -32768, -32767, 1, 32767, -1},
    };
    enum { EDGES = sizeof(edge) / sizeof(*edge), RUNS = 22 };
    const u32 other = 0x01f00000 | 1u << 19 | 2u << 17 | 1u << 15 | 2u << 13 | 1u << 10;
    u32 seed = 0x2545f491;

    for (int stalls = 0; stalls < 2; stalls++) {
        unsigned slow;

        disable_stalls = !stalls;
        cop2_n = 0;
        gte_regs(3 + stalls);
        emit_word(LUI(4, 0x8002));
        for (unsigned k = 0; k < RUNS; k++) {
            s16 v[6];

            for (unsigned j = 0; j < 6; j++)
                v[j] = k < EDGES ? edge[k][j] : (s16)gte_rand(&seed);
            for (unsigned j = 0; j < 3; j++) {
                emit_li(8, (u32)(u16)v[2 * j + 1] << 16 | (u16)v[2 * j]);
                emit_word(MTC2(8, 12 + j));
            }
            for (unsigned r = 0; r < 8; r++)
                emit_word(LW(9 + r, 4 * r, 4));
            emit_word(LW(5, 32, 4));
            emit_word(k & 1 ? GTE(other, 6) : NCLIP);
            for (unsigned r = 0; r < 8; r++)
                emit_word(ADDU(17, 17, 9 + r));
            emit_word(ADDU(17, 17, 5));
            emit_word(MFC2(2, 24));
            emit_word(CFC2(3, 31));
            emit_word(SW(2, 64 + 8 * k, 4));
            emit_word(SW(3, 68 + 8 * k, 4));
        }
        emit_word(SW(17, 60, 4));
        stop_cycle = 60000;
        gte_direct_calls = 0;
        contract_calls[RV32_CALL_NCLIP] = 0;
        assert(run_gte(NULL, 0) == RUNS && EXEC_CALLS(0));
        slow = gte_direct_calls;
        /* Both paths of the routine ran (the three safe edge sums at
           least took the handler); without it, the handler only. */
        assert(nclip_on ? slow >= 3 && slow < RUNS && contract_calls[RV32_CALL_NCLIP] == RUNS
            : slow == RUNS && !contract_calls[RV32_CALL_NCLIP]);
    }
    disable_stalls = 0;
}

/* RTPS (sf = 1, lm = 0) through its routine, against the interpreter.
   Each case writes the rotation matrix, TR, OFX/OFY, H, DQA and DQB with
   CTC2, which clears the known ranges, and runs RTPS twice: the first
   takes the handler (it checks and records the ranges), the second the
   routine's own path when they are small; only V0 and the FIFOs change
   between. The second's results are stored. Cases: edges of the
   projection (Q at 0xffff, 0x10000 and the divide overflow, OFX/OFY and
   DQB at the 32-bit limits, IR at +-0x8000, SZ3, SX/SY and IR0 clamps),
   matrices and TR at and past their ranges, DQA and DQB at and past
   theirs, alone after a case that recorded them (dq), then random
   states. */
struct rtps_case {
	s16 m[9];
	s32 tr[3], of[2];
	u16 h;
	s16 dqa;
	s32 dqb;
	s16 v[3];
	/* 1: MVMVA rotation without translation before the second RTPS: it
	   records only the matrix range bit. 2 (dq): CTC2 to DQA and DQB
	   only, the rest stays from the case before. */
	u8 mv;
};

static void rtps_case_emit(const struct rtps_case *c, u32 seed, unsigned k)
{
	u32 s = seed;

	if (c->mv != 2) {
		for (unsigned j = 0; j < 4; j++) {
			emit_li(8, (u32)(u16)c->m[2 * j + 1] << 16 | (u16)c->m[2 * j]);
			emit_word(CTC2(8, j));
		}
		emit_li(8, (u16)c->m[8]);
		emit_word(CTC2(8, 4));
		for (unsigned j = 0; j < 3; j++) {
			emit_li(8, c->tr[j]);
			emit_word(CTC2(8, 5 + j));
		}
		emit_li(8, c->of[0]);
		emit_word(CTC2(8, 24));
		emit_li(8, c->of[1]);
		emit_word(CTC2(8, 25));
		emit_li(8, c->h);
		emit_word(CTC2(8, 26));
	}
	emit_li(8, (u32)(s32)c->dqa);
	emit_word(CTC2(8, 27));
	emit_li(8, c->dqb);
	emit_word(CTC2(8, 28));
	emit_li(8, gte_rand(&s));
	emit_word(MTC2(8, 0));
	emit_li(8, gte_rand(&s));
	emit_word(MTC2(8, 1));
	emit_word(RTPS);
	emit_li(8, (u32)(u16)c->v[1] << 16 | (u16)c->v[0]);
	emit_word(MTC2(8, 0));
	emit_li(8, (u32)(u16)c->v[2] | gte_rand(&s) << 16);
	emit_word(MTC2(8, 1));
	for (unsigned r = 12; r <= 19; r++) {
		if (r == 15)
			continue;
		emit_li(8, gte_rand(&s));
		emit_word(MTC2(8, r));
	}
	if (c->mv == 1)
		emit_word(GTE(1u << 19 | 3u << 13, 0x12));
	emit_word(RTPS);
	static const u8 out[] = { 8, 9, 10, 11, 12, 13, 14, 16, 17, 18, 19, 24, 25, 26, 27 };
	for (unsigned j = 0; j < sizeof(out); j++) {
		emit_word(MFC2(2, out[j]));
		emit_word(SW(2, 64 * k + 4 * j, 4));
	}
	emit_word(CFC2(3, 31));
	emit_word(SW(3, 64 * k + 60, 4));
}

/* A value in [lo, hi]; any s32 for the whole range */
static s32 rtps_pick(u32 *s, s32 lo, s32 hi)
{
	u32 n = (u32)hi - (u32)lo + 1;

	return (s32)((u32)lo + (n ? gte_rand(s) % n : gte_rand(s)));
}

/* DPCS (sf = 1) through the one-copy routine (lm = 0) or the handler
   (lm = 1, or FC out of [-2^30, 2^30)), as the interpreter: FC, IR0, IR,
   RGB and FLAG edges. Each case writes FC with CTC2, which clears the
   known FC range (bit 5), so the routine checks it again; a case may
   keep the FC of the one before (keep), which uses the known bit. */
struct dpcs_case {
	s32 fc[3];
	u32 rgbc;
	s16 ir0, ir[3];
	u8 lm, keep;
	/* An MVMVA with a small rotation matrix first: it sets the matrix
	   known bit (0), not FC's (5) */
	u8 mv;
};

/* The command the DPCS cases run: DPCS (0x10) or DCPL (0x29, the same
   steps from R IR1 << 4 ...; check_gte_dcpl()) */
static u32 dpcs_op = 0x10;

static void dpcs_case_emit(const struct dpcs_case *c, u32 seed, unsigned k)
{
	u32 s = seed;

	if (!c->keep)
		for (unsigned j = 0; j < 3; j++) {
			emit_li(8, c->fc[j]);
			emit_word(CTC2(8, 21 + j));
		}
	emit_li(8, c->rgbc);
	emit_word(MTC2(8, 6));
	emit_li(8, (u32)(s32)c->ir0);
	emit_word(MTC2(8, 8));
	for (unsigned j = 0; j < 3; j++) {
		emit_li(8, (u32)(s32)c->ir[j]);
		emit_word(MTC2(8, 9 + j));
	}
	for (unsigned r = 20; r <= 22; r++) {
		emit_li(8, gte_rand(&s));
		emit_word(MTC2(8, r));
	}
	if (c->mv) {
		for (unsigned j = 0; j < 5; j++) {
			emit_li(8, j == 4 ? 0x1000 : j % 2 ? 0 : 0x1000);
			emit_word(CTC2(8, j));
		}
		emit_word(GTE(1u << 19 | 3u << 13, 0x12));
		emit_li(8, (u32)(s32)c->ir0);
		emit_word(MTC2(8, 8));
		for (unsigned j = 0; j < 3; j++) {
			emit_li(8, (u32)(s32)c->ir[j]);
			emit_word(MTC2(8, 9 + j));
		}
	}
	/* DCPL: every fifth case with sf = 0, which keeps the handler */
	emit_word(GTE((dpcs_op == 0x29 && k % 5 == 4 ? 0 : 1u << 19) | (u32)c->lm << 10, dpcs_op));
	static const u8 out[] = { 8, 9, 10, 11, 20, 21, 22, 25, 26, 27 };
	for (unsigned j = 0; j < sizeof(out); j++) {
		emit_word(MFC2(2, out[j]));
		emit_word(SW(2, 64 * k + 4 * j, 4));
	}
	emit_word(CFC2(2, 31));
	emit_word(SW(2, 64 * k + 4 * sizeof(out), 4));
}

static int dpcs_fc_small(const s32 *fc)
{
	for (unsigned j = 0; j < 3; j++)
		if (fc[j] < -0x40000000 || fc[j] >= 0x40000000)
			return 0;
	return 1;
}

static void check_gte_dpcs(void)
{
	static const struct dpcs_case edge[] = {
		/* plain */
		{{0x800, 0x400, 0x200}, 0x20804020, 0x800, {100, -100, 0}, 0, 0, 0},
		/* the same FC: the known range, no check */
		{{0x800, 0x400, 0x200}, 0x3f102030, 0x1000, {0, 0, 0}, 0, 1, 0},
		/* IR0 edges */
		{{0x1000, -0x1000, 0}, 0xff808000, 0, {1, 2, 3}, 0, 0, 0},
		{{0x1000, -0x1000, 0}, 0x00ffff00, 0x7fff, {1, 2, 3}, 0, 0, 0},
		{{0x1000, -0x1000, 0}, 0x00ffff00, -0x8000, {1, 2, 3}, 0, 0, 0},
		{{0x1000, -0x1000, 0}, 0x00010203, -1, {1, 2, 3}, 0, 0, 0},
		/* FC at the range ends (native) */
		{{0x3fffffff, -0x40000000, 0}, 0x00ffffff, 0x1000, {0, 0, 0}, 0, 0, 0},
		{{-0x40000000, 0x3fffffff, 0x3fffffff}, 0x00000000, 0x0800, {0, 0, 0}, 0, 0, 0},
		/* FC out of range (the handler); then back in range */
		{{0x40000000, 0, 0}, 0x00808080, 0x800, {0, 0, 0}, 0, 0, 0},
		{{0, -0x40000001, 0}, 0x00808080, 0x800, {0, 0, 0}, 0, 0, 0},
		{{0x7fffffff, (s32)0x80000000, 0x12345678}, 0x00ff00ff, 0x7fff, {0, 0, 0}, 0, 0, 0},
		{{0x100, 0x100, 0x100}, 0x00808080, 0x800, {0, 0, 0}, 0, 0, 0},
		/* IR clamps in both steps, RGB 0 and 0xff */
		{{0x10000, -0x10000, 0x8000}, 0x00000000, 0x1000, {0, 0, 0}, 0, 0, 0},
		{{0x7ff0, -0x8010, 0x80ff}, 0x0000ff00, 0x0400, {0, 0, 0}, 0, 0, 0},
		{{0x3fffffff, 0x3fffffff, 0x3fffffff}, 0x00ffffff, 0x7fff, {0, 0, 0}, 0, 0, 0},
		{{-0x40000000, -0x40000000, -0x40000000}, 0x00ffffff, -0x8000, {0, 0, 0}, 0, 0, 0},
		/* the matrix known bit set by an MVMVA, FC out of range and in */
		{{0x40000000, 0x100, 0x100}, 0x00808080, 0x800, {1, 2, 3}, 0, 0, 1},
		{{0x100, 0x100, 0x100}, 0x00808080, 0x800, {1, 2, 3}, 0, 0, 1},
		/* lm = 1: the handler */
		{{0x800, -0x800, 0}, 0x00808080, 0x800, {0, 0, 0}, 1, 0, 0},
		{{0x10000, -0x10000, 0}, 0x00ffffff, 0x1000, {0, 0, 0}, 1, 0, 0},
	};
	enum { EDGES = sizeof(edge) / sizeof(*edge), CASES = 9 * 24 };
	u32 seed = 0x2545f491;
	unsigned routine = 0, handler = 0, want_routine = 0, want_handler = 0;
	struct dpcs_case last;

	memset(&last, 0, sizeof(last));

	for (unsigned b = 0; b < CASES / 9; b++) {
		disable_stalls = b & 1;
		unsigned batch_mvs = 0;

		cop2_n = 0;
		emit_word(LUI(4, 0x8002));
		for (unsigned k = 0; k < 9; k++) {
			unsigned i = 9 * b + k;
			struct dpcs_case c;

			if (i < EDGES)
				c = edge[i];
			else {
				for (unsigned j = 0; j < 3; j++) {
					unsigned r = gte_rand(&seed) % 4;

					c.fc[j] = r == 0 ? (s32)gte_rand(&seed) : r == 1
						? rtps_pick(&seed, -0x40000000, 0x3fffffff)
						: rtps_pick(&seed, -0x2000, 0x2000);
					c.ir[j] = (s16)gte_rand(&seed);
				}
				c.rgbc = gte_rand(&seed);
				c.ir0 = gte_rand(&seed) % 2 ? (s16)gte_rand(&seed) : (s16)rtps_pick(&seed, 0, 0x1000);
				c.lm = gte_rand(&seed) % 8 == 0;
				c.keep = k && gte_rand(&seed) % 4 == 0;
				c.mv = gte_rand(&seed) % 6 == 0;
			}
			if (c.keep)
				memcpy(c.fc, k ? last.fc : c.fc, sizeof(c.fc));
			if (!k)
				c.keep = 0;
			dpcs_case_emit(&c, gte_rand(&seed), k);
			batch_mvs += c.mv;
			if (dpcs_op == 0x29 ? dcpl_on && rtps_on && k % 5 != 4 : !c.lm && rtps_on) {
				want_routine++;
				want_handler += !dpcs_fc_small(c.fc);
			} else
				want_handler++;
			last = c;
		}
		stop_cycle = 60000;
		gte_direct_calls = 0;
		contract_calls[RV32_CALL_DPCS] = contract_calls[RV32_CALL_DCPL] = 0;
		assert(run_gte(NULL, 0) == 9 + batch_mvs);
		routine += contract_calls[dpcs_op == 0x29 ? RV32_CALL_DCPL : RV32_CALL_DPCS];
		/* MVMVA calls its handler without the routine (rtps off) */
		handler += gte_direct_calls - (rtps_on ? mvmva_handler_calls : batch_mvs);
	}
	printf("%s: %u commands, %u in the routine, %u through the handler\n",
		dpcs_op == 0x29 ? "dcpl" : "dpcs", CASES, routine, handler);
	assert(routine == want_routine && handler == want_handler);
	assert(!rtps_on || (dpcs_op == 0x29 && !dcpl_on) || routine > 0);
}

/* DCPL through its routine (lm 0 and 1) or the handler: the DPCS cases,
   with IR as input */
static void check_gte_dcpl(void)
{
	dpcs_op = 0x29;
	check_gte_dpcs();
	dpcs_op = 0x10;
}

/* RTPT (sf = 1, lm 0 and 1) through the routine, against the
   interpreter: edges, MAC3 = 2 VZ at 0x7ffe-0x8002 on each vertex in
   turn (FLAG bit 22 from one vertex), DQA and DQB at and past their
   ranges, then random states as gte_rtps. */
static void rtpt_case_emit(const struct rtps_case *c, const s16 v[3][3], u32 lm, u32 seed,
			   unsigned k)
{
	u32 s = seed;

	for (unsigned j = 0; j < 4; j++) {
		emit_li(8, (u32)(u16)c->m[2 * j + 1] << 16 | (u16)c->m[2 * j]);
		emit_word(CTC2(8, j));
	}
	emit_li(8, (u16)c->m[8]);
	emit_word(CTC2(8, 4));
	for (unsigned j = 0; j < 3; j++) {
		emit_li(8, c->tr[j]);
		emit_word(CTC2(8, 5 + j));
	}
	emit_li(8, c->of[0]);
	emit_word(CTC2(8, 24));
	emit_li(8, c->of[1]);
	emit_word(CTC2(8, 25));
	emit_li(8, c->h);
	emit_word(CTC2(8, 26));
	emit_li(8, (u32)(s32)c->dqa);
	emit_word(CTC2(8, 27));
	emit_li(8, c->dqb);
	emit_word(CTC2(8, 28));
	for (unsigned j = 0; j < 3; j++) {
		emit_li(8, (u32)(u16)v[j][1] << 16 | (u16)v[j][0]);
		emit_word(MTC2(8, 2 * j));
		emit_li(8, (u32)(u16)v[j][2] | gte_rand(&s) << 16);
		emit_word(MTC2(8, 2 * j + 1));
	}
	for (unsigned r = 12; r <= 19; r++) {
		if (r == 15)
			continue;
		emit_li(8, gte_rand(&s));
		emit_word(MTC2(8, r));
	}
	emit_word(GTE(1u << 19 | lm << 10, 0x30));
	static const u8 out[] = { 8, 9, 10, 11, 12, 13, 14, 16, 17, 18, 19, 24, 25, 26, 27 };
	for (unsigned j = 0; j < sizeof(out); j++) {
		emit_word(MFC2(2, out[j]));
		emit_word(SW(2, 64 * k + 4 * j, 4));
	}
	emit_word(CFC2(3, 31));
	emit_word(SW(3, 64 * k + 60, 4));
}

static void check_gte_rtpt(void)
{
	static const s16 z[] = { 0x3fff, 0x4000, 0x4001, 0x3ffe };
	/* DQA, DQB: MAC0 past the 32-bit limits, at and past the ranges */
	static const s32 dq[8][2] = {
		{32767, 0x7ffffff0}, {-32768, (s32)0x80000000}, {0x3fff, 0x3fffffff},
		{-0x4000, -0x40000000}, {0x4000, 0}, {0, 0x40000000}, {-0x4001, -0x40000001},
		{-100, 0x1400000},
	};
	enum { CASES = 9 * 24 };
	u32 seed = 0x2545f491;
	unsigned routine = 0, handler = 0, n = 0;

	for (int stalls = 0; stalls < 2; stalls++)
		for (unsigned b = 0; b < CASES / 9; b++) {
			disable_stalls = (b + stalls) & 1;
			cop2_n = 0;
			emit_word(LUI(4, 0x8002));
			for (unsigned k = 0; k < 9; k++) {
				unsigned i = 9 * b + k;
				struct rtps_case c = {{4096, 0, 0, 0, 4096, 0, 0, 0, 8192}, {0, 0, 0}, {0, 0}, 0x100,
						      1, 0, {0, 0, 0}, 0};
				s16 v[3][3];
				u32 lm = i & 1;

				if (i < 64 && !stalls) {
					/* MAC3 = 2 VZ: 0x7ffc-0x8002, one pattern per vertex */
					for (unsigned j = 0; j < 3; j++) {
						v[j][0] = (s16)(10 * j - 7);
						v[j][1] = (s16)(5 - 3 * j);
						v[j][2] = z[(i >> (1 + 2 * j)) & 3];
					}
				} else if (i < 72 && !stalls) {
					for (unsigned j = 0; j < 3; j++) {
						v[j][0] = (s16)(10 * j - 7);
						v[j][1] = (s16)(5 - 3 * j);
						v[j][2] = (s16)(0x1000 + j);
					}
					c.dqa = (s16)dq[i - 64][0];
					c.dqb = dq[i - 64][1];
				} else {
					s32 mlim = gte_rand(&seed) % 8 ? 16383 : 32767;
					s32 tlim = gte_rand(&seed) % 8 ? 0x3fffffff : 0x7fffffff;

					for (unsigned j = 0; j < 9; j++)
						c.m[j] = (s16)rtps_pick(&seed, -mlim - 1, mlim);
					for (unsigned j = 0; j < 3; j++)
						c.tr[j] = gte_rand(&seed) % 2 ? rtps_pick(&seed, -tlim - 1, tlim)
							: rtps_pick(&seed, -70000, 70000);
					for (unsigned j = 0; j < 2; j++)
						c.of[j] = gte_rand(&seed) % 4 ? rtps_pick(&seed, -0x4000000, 0x4000000)
							: (s32)gte_rand(&seed);
					c.h = gte_rand(&seed) % 2 ? (u16)gte_rand(&seed) : (u16)rtps_pick(&seed, 100, 1000);
					c.dqa = gte_rand(&seed) % 4 ? (s16)rtps_pick(&seed, -0x4000, 0x3fff)
						: (s16)gte_rand(&seed);
					c.dqb = gte_rand(&seed) % 2 ? (s32)gte_rand(&seed)
						: rtps_pick(&seed, -0x1000000, 0x1000000);
					for (unsigned j = 0; j < 3; j++)
						for (unsigned e = 0; e < 3; e++)
							v[j][e] = gte_rand(&seed) % 2 ? (s16)gte_rand(&seed)
								: (s16)rtps_pick(&seed, -2000, 2000);
				}
				rtpt_case_emit(&c, v, lm, gte_rand(&seed), k);
			}
			stop_cycle = 60000;
			gte_direct_calls = 0;
			contract_calls[RV32_CALL_RTPT] = 0;
			run_gte(NULL, 0);
			routine += contract_calls[RV32_CALL_RTPT];
			handler += gte_direct_calls;
			n += 9;
		}
	/* Each RTPT ran in the routine (with rtps on), the handler only for
	   states the routine does not take */
	if (rtps_on)
		assert(routine == n && handler < n);
	else
		assert(!routine);
	printf("rtpt: %u commands, %u through the handler\n", n, handler);
	disable_stalls = 0;
}

/* rv32rec_gte_known groups (rv32rec_gte_group()) against the interpreter:
   each program leaves a range known, then a CTC2 puts it out of range
   (row sums past 32 bits) before the next command. The CTC2 sits in a
   delay slot or at a join (both branch ways), or in the light group;
   commands also run with only part of a group known (MVMVA records the
   matrix and vector, not OF or DQ), and DPCS after RTPS knows byte 0. */
static void gk_ctc2(unsigned reg, u32 v)
{
	emit_li(8, v);
	emit_word(CTC2(8, reg));
}

static void gk_mtc2(unsigned reg, u32 v)
{
	emit_li(8, v);
	emit_word(MTC2(8, reg));
}

/* Small matrices and vectors; V0 = (-0x8000, -0x8000, 0) */
static void gk_base(void)
{
	static const u32 c[29] = {
		0x1000, 0, 0x1000, 0, 0x1000, 10, 20, 1000,
		0x800, 0, 0x800, 0, 0x800, 30, 40, 50,
		0x400, 0, 0x400, 0, 0x400, 60, 70, 80,
		160 << 16, 120 << 16, 200, (u32)-100, 0x1400000,
	};

	cop2_n = 0;
	emit_word(LUI(4, 0x8002));
	for (unsigned r = 0; r < 29; r++)
		gk_ctc2(r, c[r]);
	gk_mtc2(0, 0x80008000);
	gk_mtc2(1, 0);
}

/* gk_base() for RTPS only (control registers 0-7, 24-28) after a first
   branch (the first entry has no budget, see gte_start()): the rest is
   one block, where branches join inside */
static void gk_rtps_base(void)
{
	static const u8 r[] = { 0, 1, 2, 3, 4, 5, 6, 7, 24, 25, 26, 27, 28 };
	static const u32 c[] = { 0x1000, 0, 0x1000, 0, 0x1000, 10, 20, 1000,
		160 << 16, 120 << 16, 200, (u32)-100, 0x1400000 };

	cop2_n = 0;
	emit_word(BEQ(0, 0, 1));
	emit_word(0);
	emit_word(LUI(4, 0x8002));
	for (unsigned k = 0; k < sizeof(r); k++)
		gk_ctc2(r[k], c[k]);
	gk_mtc2(0, 0x80008000);
	gk_mtc2(1, 0);
}

#define GK_MVMVA(mx, cv)	GTE(1u << 19 | (u32)(mx) << 17 | (u32)(cv) << 13, 0x12)
#define GK_RTPT	0x4a280030
#define GK_DPCS	GTE(1u << 19, 0x10)

static void check_gte_known(void)
{
	unsigned handler = 0;

	stop_cycle = 60000;
	/* A CTC2 in a delay slot, the branch taken or not */
	for (unsigned taken = 0; taken < 2; taken++) {
		gk_base();
		emit_word(RTPS);
		emit_li(12, 0x80008000);
		/* 0x1234 from RAM (run_check()): not a constant at translation */
		emit_word(LW(13, 0, 4));
		emit_word(0);
		if (taken)
			emit_word(ADDIU(13, 13, -0x1234));
		emit_word(BEQ(13, 0, 2));
		emit_word(CTC2(12, 0));
		emit_word(RTPS);
		emit_word(RTPS);
		handler += run_gte(NULL, 0);
	}
	/* The light group: its matrix, then BK out of range after MVMVA;
	   a rotation CTC2 between keeps it */
	for (unsigned k = 0; k < 2; k++) {
		gk_base();
		emit_word(GK_MVMVA(1, 1));
		gk_ctc2(0, 0x1000);
		if (k)
			gk_ctc2(13, 0x7fffffff);
		else
			gk_ctc2(8, 0x80008000);
		emit_word(GK_MVMVA(1, 1));
		handler += run_gte(NULL, 0);
	}
	/* The vector of the site: TR or BK out of range, the matrix small */
	for (unsigned cv = 0; cv < 2; cv++) {
		gk_base();
		gk_ctc2(5 + 8 * cv, 0x7fffffff);
		gk_mtc2(0, 0x10001000);
		gk_mtc2(1, 0x1000);
		emit_word(GK_MVMVA(cv, cv));
		handler += run_gte(NULL, 0);
	}
	/* MVMVA records the rotation matrix and TR; DQB out of range for
	   RTPS and RTPT (MAC0 past 32 bits), then OFX for RTPS */
	for (unsigned k = 0; k < 3; k++) {
		gk_base();
		if (k < 2) {
			gk_ctc2(27, 0x7fff);
			gk_ctc2(28, 0x7fff0000);
		} else
			gk_ctc2(24, 0x7fffffff);
		gk_mtc2(0, 0x00100010);
		gk_mtc2(2, 0x00200020);
		gk_mtc2(4, 0x00300030);
		emit_word(GK_MVMVA(0, 0));
		emit_word(k == 1 ? GK_RTPT : RTPS);
		handler += run_gte(NULL, 0);
	}
	/* DPCS after RTPS (byte 0 known), FC out of range (FC - (R << 4)
	   past 32 bits) */
	gk_base();
	emit_word(RTPS);
	gk_ctc2(21, 0x80000000);
	gk_mtc2(6, 0x00808080);
	gk_mtc2(8, 0x1000);
	emit_word(GK_DPCS);
	handler += run_gte(NULL, 0);
	/* A join after a CTC2 to the same group: the branch way reaches it
	   with the range RTPS recorded; the join stays in the block */
	for (unsigned taken = 0; taken < 2; taken++) {
		unsigned join;

		gk_rtps_base();
		/* 0x1234 from RAM (run_check()): not a constant at translation */
		emit_word(LW(13, 0, 4));
		emit_word(0);
		if (taken)
			emit_word(ADDIU(13, 13, -0x1234));
		emit_word(RTPS);
		emit_li(10, 0x1000);
		emit_li(12, 0x80008000);
		emit_word(BEQ(13, 0, 2));
		emit_word(0);
		emit_word(CTC2(10, 1));
		join = cop2_n;
		emit_word(CTC2(12, 0));
		emit_word(RTPS);
		handler += run_gte(NULL, 0);
		assert(!find_block(0x80010000 + 4 * join));
	}
	/* RTPS in a delay slot (the branch not taken) records the range;
	   the CTC2 after it clears it again */
	gk_rtps_base();
	emit_word(LW(13, 0, 4));
	emit_word(0);
	emit_li(12, 0x80008000);
	emit_word(BEQ(13, 0, 3));
	emit_word(RTPS);
	emit_word(CTC2(12, 0));
	emit_word(RTPS);
	emit_word(0);
	handler += run_gte(NULL, 0);
	/* The rows in q4-q6 do not outlive an entry: RTPS (RTPT), then a
	   request (MFC0, the dispatcher and a new entry), then the same
	   command with the ranges still known */
	pie_scramble = 1;
	for (unsigned t = 0; t < 2; t++) {
		gk_rtps_base();
		gk_mtc2(0, 0x00400020);
		gk_mtc2(1, 0x0100);
		gk_mtc2(2, 0x00200040);
		gk_mtc2(3, 0x0200);
		gk_mtc2(4, 0x00300030);
		gk_mtc2(5, 0x0300);
		emit_word(t ? GK_RTPT : RTPS);
		emit_word(0x40026000);	/* mfc0 v0, SR */
		emit_word(0);
		emit_word(t ? GK_RTPT : RTPS);
		handler += run_gte(NULL, 0);
	}
	pie_scramble = 0;
	/* Each MVMVA routine entry's slow tail (sf, lm, v, cv): matrices out
	   of range, results stored */
	for (unsigned mx = 0; mx < 3; mx++) {
		unsigned k = 0;

		gk_base();
		for (unsigned r = 0; r < 5; r++)
			gk_ctc2(8 * mx + r, r & 1 ? 0xc0004000 : 0x4000c000);
		gk_mtc2(0, 0x7000f000);
		gk_mtc2(1, 0x0300);
		gk_mtc2(2, 0x90002000);
		gk_mtc2(3, 0x8100);
		gk_mtc2(4, 0x10007fff);
		gk_mtc2(5, 0x0800);
		gk_mtc2(9, 0x4000);
		gk_mtc2(10, (u32)-0x6000);
		gk_mtc2(11, 0x2000);
		for (unsigned sf = 0; sf < 2; sf++)
			for (unsigned lm = 0; lm < 2; lm++)
				for (unsigned v = 0; v < 4; v++)
					for (unsigned cv = 0; cv < 4; cv++, k++) {
						static const u8 out[] = { 9, 10, 11, 25, 26, 27 };

						if (cv == 2)
							continue;
						emit_word(GTE(sf << 19 | mx << 17 | v << 15 | cv << 13 | lm << 10, 0x12));
						for (unsigned j = 0; j < sizeof(out); j++) {
							emit_word(MFC2(2, out[j]));
							emit_word(SW(2, 32 * k + 4 * j, 4));
						}
						emit_word(CFC2(3, 31));
						emit_word(SW(3, 32 * k + 28, 4));
					}
		handler += run_gte(NULL, 0);
	}
	printf("gte_known: %u handler calls\n", handler);
}

static void check_gte_rtps(void)
{
	static const struct rtps_case edge[] = {
		/* plain: small matrix and TR, Q < 0x10000 */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 1000}, {160 << 16, 120 << 16}, 200,
		 -100, 0x1400000, {100, -50, 0}, 0},
		/* Q = 0x10000 (H = SZ3) and Q = 0xffff */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 300}, {0, 0}, 300, 1, 0, {32767, -32768, 0}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 301}, {0, 0}, 300, 1, 0, {32767, -32768, 0}, 0},
		/* divide overflow: H >= 2 SZ3, SZ3 = 0 */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 100}, {0, 0}, 200, -1, 5, {10, 10, 0}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, -5000}, {0, 0}, 1, 1, 0, {10, 10, 0}, 0},
		{{0, 0, 0, 0, 0, 0, 0, 0, 0}, {0, 0, 0}, {0, 0}, 0, 0, 0, {0, 0, 0}, 0},
		/* OFX/OFY, DQB near the 32-bit limits */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 400}, {0x7fffff00, -0x7fffff00}, 400,
		 32767, 0x7ffffff0, {32767, -32768, 0}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 100}, {(s32)0x80000000, 0x7fffffff}, 1000,
		 -32768, (s32)0x80000000, {-32768, 32767, 0}, 0},
		/* IR1/IR2 past +-0x8000, SZ3 past 0xffff and below 0 */
		{{16383, 16383, 16383, -16384, -16384, -16384, 16383, 16383, 16383}, {0x3fffffff, -0x40000000, 0x3fffffff},
		 {0, 0}, 0xffff, 100, 0, {32767, 32767, 32767}, 0},
		{{16383, -16384, 1, 2, 3, 4, -16384, -16384, -16384}, {-0x40000000, 0x3fffffff, -0x40000000},
		 {12345, -54321}, 0x8000, -200, 7, {-32768, 32767, -32768}, 0},
		/* SX/SY and IR0 clamps */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {2000, -2000, 50}, {160 << 16, 120 << 16}, 1000,
		 -4000, 0x1000000, {5000, -5000, 0}, 0},
		/* not small: a matrix entry of 0x4000, TR of 2^30, -2^30 - 1 */
		{{16384, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 1000}, {0, 0}, 200, 1, 0, {1, 2, 3}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0x40000000, 0, 1000}, {0, 0}, 200, 1, 0, {1, 2, 3}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, -0x40000001}, {0, 0}, 200, 1, 0, {1, 2, 3}, 0},
		{{-16384, 0, 0, 0, 4096, 0, 0, 0, -16384}, {0, 0, 0x3fffffff}, {0, 0}, 0xffff, 1, 0, {-32768, 0, -32768}, 0},
		/* Divide results at the 0x1ffff limit: 0x1fffe, 0x1ffff, 0x20000
		   (clamped) with SZ3 = TRZ (V0 Z = 0) */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 15422}, {0, 0}, 30843, 1, 0, {100, -100, 0}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 21384}, {0, 0}, 42767, 1, 0, {100, -100, 0}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 29122}, {0, 0}, 58243, 1, 0, {100, -100, 0}, 0},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 29420}, {0, 0}, 58839, -1, 7, {-5, 5, 0}, 0},
		/* Small matrix, TR out of range: an MVMVA without translation
		   records the matrix only, so the routine must still take the
		   handler */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0x40000000, 0, 1000}, {0, 0}, 200, 1, 0, {1, 2, 3}, 1},
		{{100, -200, 300, 400, 500, -600, 700, 800, 900}, {0, -0x40000001, 1000}, {7, 9}, 600, 3, 4,
		 {300, 200, 100}, 1},
		/* The same with a TR whose row sum wraps in 32 bits */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0x7fffff00, -0x7fffff00, 1000}, {0, 0}, 200, 1, 0,
		 {32767, -32768, 3}, 1},
		/* DQ in range (known), then DQA, DQB alone with MAC0 past
		   the 32-bit limits (cases 22-26, one batch) */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 300}, {160 << 16, 120 << 16}, 200,
		 -100, 0x1400000, {100, -50, 0}, 0},
		{{0}, {0}, {0}, 0, 32767, 0x7ffffff0, {100, -50, 0}, 2},
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 300}, {160 << 16, 120 << 16}, 200,
		 -100, 0x1400000, {100, -50, 0}, 0},
		{{0}, {0}, {0}, 0, -32768, (s32)0x80000000, {100, -50, 0}, 2},
		{{0}, {0}, {0}, 0, 0x3fff, 0x3fffffff, {100, -50, 0}, 2},
		/* DQA, DQB at the range ends (cases 27-31, one batch) */
		{{4096, 0, 0, 0, 4096, 0, 0, 0, 4096}, {0, 0, 300}, {160 << 16, 120 << 16}, 200,
		 -0x4000, -0x40000000, {100, -50, 0}, 0},
		{{0}, {0}, {0}, 0, 0x4000, 0, {100, -50, 0}, 2},
		{{0}, {0}, {0}, 0, 0, 0x40000000, {100, -50, 0}, 2},
		{{0}, {0}, {0}, 0, -0x4001, -0x40000001, {100, -50, 0}, 2},
		{{0}, {0}, {0}, 0, 0x3fff, 0x3fffffff, {100, -50, 0}, 2},
	};
	enum { EDGES = sizeof(edge) / sizeof(*edge), CASES = 9 * 40 };
	u32 seed = 0x6b8b4567;
	unsigned routine = 0, handler = 0, mvs = 0;

	for (int stalls = 0; stalls < 2; stalls++)
		for (unsigned b = 0; b < CASES / 9; b++) {
			disable_stalls = (b + stalls) & 1;
			unsigned batch_mvs = 0;

			cop2_n = 0;
			emit_word(LUI(4, 0x8002));
			for (unsigned k = 0; k < 9; k++) {
				unsigned i = 9 * b + k;
				struct rtps_case c;

				if (i < EDGES && !stalls)
					c = edge[i];
				else {
					/* Mostly small matrices; about one in eight not */
					s32 mlim = gte_rand(&seed) % 8 ? 16383 : 32767;
					s32 tlim = gte_rand(&seed) % 8 ? 0x3fffffff : 0x7fffffff;

					for (unsigned j = 0; j < 9; j++)
						c.m[j] = (s16)rtps_pick(&seed, -mlim - 1, mlim);
					for (unsigned j = 0; j < 3; j++)
						c.tr[j] = gte_rand(&seed) % 2 ? rtps_pick(&seed, -tlim - 1, tlim)
							: rtps_pick(&seed, -70000, 70000);
					for (unsigned j = 0; j < 2; j++)
						c.of[j] = gte_rand(&seed) % 4 ? rtps_pick(&seed, -0x4000000, 0x4000000)
							: (s32)gte_rand(&seed);
					c.h = gte_rand(&seed) % 2 ? (u16)gte_rand(&seed) : (u16)rtps_pick(&seed, 100, 1000);
					c.dqa = gte_rand(&seed) % 4 ? (s16)rtps_pick(&seed, -0x4000, 0x3fff)
						: (s16)gte_rand(&seed);
					c.dqb = gte_rand(&seed) % 2 ? (s32)gte_rand(&seed) : rtps_pick(&seed, -0x1000000, 0x1000000);
					for (unsigned j = 0; j < 3; j++)
						c.v[j] = gte_rand(&seed) % 2 ? (s16)gte_rand(&seed) : (s16)rtps_pick(&seed, -2000, 2000);
					c.mv = gte_rand(&seed) % 8 == 0;
				}
				rtps_case_emit(&c, gte_rand(&seed), k);
				batch_mvs += c.mv == 1;
			}
			stop_cycle = 60000;
			gte_direct_calls = 0;
			contract_calls[RV32_CALL_RTPS] = 0;
			/* The interpreter may run a few transfers; every RTPS is translated. */
			assert(run_gte(NULL, 0) == 18 + batch_mvs);
			routine += contract_calls[RV32_CALL_RTPS];
			/* MVMVA calls its handler too */
			handler += gte_direct_calls - (rtps_on ? mvmva_handler_calls : batch_mvs);
			mvs += batch_mvs;
		}
	/* Each RTPS ran in the routine; 820 with this seed took the handler:
	   the matrix or TR out of range, or OFX/OFY, DQB out of [-2^30, 2^30)
	   or DQA out of [-2^14, 2^14), which the routine checks before any
	   output. */
	if (rtps_on)
		assert(routine == 4 * CASES && handler == 820);
	else
		assert(!routine && handler == 4 * CASES);
	printf("rtps: %u commands (%u after an MVMVA), %u through the handler; routine %u bytes\n", 4 * CASES, mvs, handler,
	       rec.env.rtps && rec.env.nclip > rec.env.rtps ? (unsigned)(rec.env.nclip - rec.env.rtps) : 0);
	disable_stalls = 0;
}

/* RTPS (sf = 1, lm = 0) records of an S0 GTE trace (harness-gtecount.py:
   code, 64 registers before, 64 after) through the routine, from each
   record's registers, against the interpreter. clear: one RTPS, which
   takes the handler (no known ranges), also against the record's result.
   kept: RTPS twice; the second runs with the ranges the first recorded.
   Prints the records, mismatches, handler calls and the routine's
   instructions and model cycles per run without a handler call. */
static u32 rtps_rec[129];

static void rtps_rec_setup(void)
{
	memcpy(&psxRegs.CP2, rtps_rec + 1, 256);
}

static void check_rtps_trace(const char *path, int kept)
{
	FILE *f = fopen(path, "rb");
	unsigned long n = 0, bad = 0, handler = 0;
	unsigned long limit = getenv("RTPS_TRACE_N") ? strtoul(getenv("RTPS_TRACE_N"), NULL, 0) : ~0ul;

	assert(f);
	gte_setup = rtps_rec_setup;
	rtps_ins = rtps_cyc = rtps_fast_ins = rtps_fast_cyc = rtps_fast_runs = 0;
	while (n < limit && fread(rtps_rec, 4, 129, f) == 129) {
		u32 code = rtps_rec[0];

		if ((code & 0x3f) != 0x01 || !(code >> 19 & 1) || (code >> 10 & 1))
			continue;
		cop2_n = 0;
		emit_word(code);
		if (kept)
			emit_word(code);
		stop_cycle = 2000;
		gte_direct_calls = 0;
		assert(run_gte(NULL, 0) == 1u + kept);
		handler += gte_direct_calls;
		if (!kept)
			bad += memcmp(&psxRegs.CP2, rtps_rec + 65, 256) != 0;
		n++;
	}
	fclose(f);
	gte_setup = NULL;
	printf("rtps trace %s: %lu records, bad %lu (record), handler calls %lu; routine runs without the handler %llu:"
	       " ins %.2f cyc %.2f per run\n", kept ? "kept" : "clear", n, bad, handler,
	       (unsigned long long)rtps_fast_runs, rtps_fast_runs ? (double)rtps_fast_ins / rtps_fast_runs : 0,
	       rtps_fast_runs ? (double)rtps_fast_cyc / rtps_fast_runs : 0);
	assert(!bad);
}

/* rv32rec_shared() writes nothing past room and returns 0 when its output
   does not fit: rooms 2047, 2048, the size it needs less 1 and that size,
   with the RTPS routine (larger than 2048 bytes) and without it. Bytes
   past room keep a canary. */
static void check_shared_room(void)
{
    static u8 buf[32768];
    int saved = rtps_on;

    for (int on = 1; on >= 0; on--) {
        struct rv32rec_env e;
        size_t need, rooms[4];

        rtps_on = on;
        jit_setup();
        e = rec.env;
        need = rv32rec_shared(buf, CODE_ADDR, sizeof(buf), &e);
        assert(need > 0 && need < sizeof(buf));
        assert(on ? need > 2048 && e.rtps : !e.rtps);
        rooms[0] = 2047;
        rooms[1] = 2048;
        rooms[2] = need - 1;
        rooms[3] = need;
        for (unsigned k = 0; k < 4; k++) {
            size_t n;

            memset(buf, 0xa5, sizeof(buf));
            e = rec.env;
            n = rv32rec_shared(buf, CODE_ADDR, rooms[k], &e);
            assert(n == (rooms[k] >= need && rooms[k] >= 2048 ? need : 0));
            for (size_t i = rooms[k]; i < sizeof(buf); i++)
                assert(buf[i] == 0xa5);
        }
        printf("shared room: routine %s, %zu bytes\n", on ? "on" : "off", need);
    }
    rtps_on = saved;
    jit_setup();
}

/* NCLIP through its routine at a guest observation boundary: dirty guest
   registers in the pool, a T1 base used before and after, NCLIP on its
   fast path or through the handler (overflowing SXY), then an ADD that
   overflows. The observer compares the GPRs, pc, cycle and load slots at
   that exception with the interpreter's, and run_check() the whole state
   with CP2 and RAM after it. */
static void check_gte_nclip_obs(void)
{
    static const u32 sxy[2][3] = {
        { 0x00100010u, 0x00200005u, 0xfff00030u },	/* small: fast path */
        { 0x80008000u, 0x7fff8000u, 0x80007fffu },	/* overflow: the handler */
    };
    unsigned long seen = exc_obs_checked;

    any_exc_test = 1;
    for (int stalls = 0; stalls < 2; stalls++)
        for (unsigned k = 0; k < 2; k++) {
            disable_stalls = !stalls;
            cop2_n = 0;
            gte_regs(41 + k + 2 * stalls);
            for (unsigned j = 0; j < 3; j++) {
                emit_li(8, sxy[k][j]);
                emit_word(MTC2(8, 12 + j));
            }
            emit_word(LUI(4, 0x8002));
            for (unsigned r = 0; r < 8; r++) {
                emit_word(LW(9 + r, 4 * r, 4));
                emit_word(ADDIU(9 + r, 9 + r, 1 + r));	/* dirty in the pool */
            }
            emit_word(LW(5, 32, 4));
            emit_word(NCLIP);
            emit_word(LW(6, 36, 4));	/* the T1 base again */
            emit_word(MFC2(2, 24));
            emit_li(7, 0x7fffffff);
            emit_word(0x00e73820);	/* add a3, a3, a3: overflow */
            emit_word(0);
            stop_cycle = 20000;
            gte_direct_calls = 0;
            /* After the vector the run goes on in the zeroed exception
               code; the count of later exceptions does not matter. */
            run_gte(NULL, ~0u);
            /* The fast path calls no handler; the overflow does (the zeroed
               vector code runs on into the program again). */
            assert(k ? gte_direct_calls >= 1 : gte_direct_calls == 0);
        }
    assert(exc_obs_checked >= seen + 4);
    any_exc_test = 0;
    disable_stalls = 0;
}

/* Flagless commands: MVMVA's FLAG is dead when the next command writes
   FLAG first. Each barrier between keeps the full handler; a long ALU run
   between may cut the block (small rooms), which must not leave a
   flagless command without its writer. run_check() compares the state,
   the check mode every word but FLAG and every FLAG observation. */
static void check_gte_nf(void)
{
    const u32 mv = GTE(1u << 19 | 3u << 13, 0x12);
    static const u32 barrier[] = {
        LW(9, 0, 4), SW(9, 0, 4), CFC2(9, 31), CTC2(9, 31), MFC2(9, 15),
        0x01095020,	/* add t2, t0, t1 (traps on overflow) */
        GTE(0, 0x00),	/* no handler */
    };

    for (int stalls = 0; stalls < 2; stalls++) {
        disable_stalls = !stalls;
        /* Dead: ALU between, then MVMVA; then NCLIP ends the run. */
        cop2_n = 0;
        gte_regs(5 + stalls);
        emit_word(LUI(4, 0x8002));
        emit_word(mv);
        emit_word(ADDU(10, 9, 8));
        emit_word(MFC2(11, 9));
        emit_word(mv);
        emit_word(NCLIP);
        emit_word(CFC2(12, 31));
        emit_word(SW(12, 0, 4));
        gte_nf_calls = 0;
        stop_cycle = 20000;
        /* MFC2 then a command in its load delay slot runs as a request. */
        assert(run_gte(NULL, 0) == 3);
        /* Native MVMVA (rtps_on) gives FLAG exactly: fewer handler runs */
        assert(rtps_on ? gte_nf_calls <= (nf_on ? 2u : 0u)
            : gte_nf_calls == (nf_on ? 2u : 0u));
        /* Each barrier keeps FLAG live. */
        for (unsigned k = 0; k < sizeof(barrier) / sizeof(*barrier); k++) {
            cop2_n = 0;
            gte_regs(7 + k);
            emit_word(LUI(4, 0x8002));
            emit_word(mv);
            emit_word(barrier[k]);
            emit_word(mv);
            emit_word(CFC2(12, 31));
            emit_word(SW(12, 4, 4));
            gte_nf_calls = 0;
            stop_cycle = 20000;
            run_gte(NULL, 0);
            assert(gte_nf_calls == 0);
        }
        /* A cut before the writer: translated again with full handlers */
        if (nf_on) {
            extern int rv32rec_nf_force_cut;
            extern unsigned rv32rec_nf_retries;

            cop2_n = 0;
            gte_regs(23);
            emit_word(mv);
            emit_word(ADDU(10, 9, 8));
            emit_word(mv);
            emit_word(CFC2(12, 31));
            emit_word(LUI(4, 0x8002));
            emit_word(SW(12, 16, 4));
            gte_nf_calls = 0;
            rv32rec_nf_retries = 0;
            rv32rec_nf_force_cut = 1;
            stop_cycle = 20000;
            run_gte(NULL, 0);
            rv32rec_nf_force_cut = 0;
            assert(rv32rec_nf_retries > 0 && gte_nf_calls == 0);
        }
        /* An LWL/LWR pair between (E1's fused pair) through a T1 base
           that holds a scratchpad address: the pair's RAM guard fails and
           the run leaves before the second command. The first command
           keeps FLAG. */
        {
            unsigned pairs = rv32rec_pairs;
            int on = rv32rec_t1_on;

            rv32rec_t1_on = 1;
            cop2_n = 0;
            gte_regs(31);
            emit_word(LUI(5, 0x8002));
            emit_word(LUI(8, 0x1f80));
            emit_word(ORI(8, 8, 0x100));
            emit_word(SW(8, 0x40, 5));
            emit_word(LW(4, 0x40, 5));
            emit_word(0);
            emit_word(LW(10, 0, 4));
            emit_word(mv);
            emit_word(LWL(9, 7, 4));
            emit_word(LWR(9, 4, 4));
            emit_word(mv);
            emit_word(CFC2(12, 31));
            emit_word(SW(12, 20, 5));
            gte_nf_calls = 0;
            rv32rec_t1_fails = 0;
            stop_cycle = 20000;
            run_gte(NULL, 0);
            assert(gte_nf_calls == 0);
            assert(rv32rec_pairs > pairs && rv32rec_t1_fails > 0);
            rv32rec_t1_on = on;
        }
        /* A branch, and FLAG read in its delay slot */
        cop2_n = 0;
        gte_regs(17);
        emit_word(LUI(4, 0x8002));
        emit_word(mv);
        emit_word(BEQ(0, 0, 1));
        emit_word(CFC2(12, 31));
        emit_word(0);
        emit_word(mv);
        emit_word(SW(12, 8, 4));
        gte_nf_calls = 0;
        run_gte(NULL, 0);
        assert(gte_nf_calls == 0);
        /* Runs between: 40 ALU ops fit the block; 400 pass its size, so it
           is cut before the writer and translated again without the
           flagless form. In small rooms either may be cut. */
        for (unsigned len = 40; len <= 400; len += 360) {
            cop2_n = 0;
            gte_regs(19);
            emit_word(mv);
            for (unsigned k = 0; k < len; k++)
                emit_word(ADDU(10 + k % 4, 9, 8 + k % 3));
            emit_word(mv);
            emit_word(CFC2(12, 31));
            emit_word(LUI(4, 0x8002));
            emit_word(SW(12, 12, 4));
            gte_nf_calls = 0;
            stop_cycle = 40000;
            run_gte(NULL, 0);
#if RV32REC_INSN_ROOM >= 384
            assert(rtps_on ? gte_nf_calls <= (nf_on && len < 100 ? 1u : 0u)
                : gte_nf_calls == (nf_on && len < 100 ? 1u : 0u));
#endif
        }
    }
    disable_stalls = 0;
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
        gte_direct_calls = 0;
        assert(run_gte(NULL, 0) > 4 && exec_calls == 0);
        /* Each transfer here is checked. A command's busy cycle is
           stored only while it may be read ahead of the cycle. */
        assert(busy_same(psxRegs.gteBusyCycle, run_expected.gteBusyCycle,
            run_expected.cycle));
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

/* MULT/DIV busy and MFHI/MFLO checks at the budget cap with a long block
   after it, as check_gte_timing(): up to RV32REC_STEP32 block code computes
   the cycle in 32 bits, above it in 64. MULT operands of every latency
   (7, 11, 15; counted) and sign, DIV, a subCycle phase, the cycle counter
   wrapping. A step across RV32REC_STEP32 through ApplyConfig, both ways,
   drops the translated blocks, and the same code translates again in the
   other form. */
static void muldiv_phase(void)
{
    psxRegs.subCycle = 0xf000;
}

/* Whether a translation of the n words at pc has the 64-bit form (MULHU) */
static int muldiv_wide_code(u32 pc, const u32 *src, unsigned n)
{
    static u8 out[64 << 10];
    struct rv32rec_exit exits[RV32REC_MAX_EXITS];
    unsigned words, covered, ne;
    int first, rvc = rec.env.rvc, wide = 0;
    size_t len;

    rec.env.rvc = 0;
    len = rv32rec_translate(out, sizeof(out), &rec.env, pc, src, n, &words, &covered,
        exits, &ne, &first);
    rec.env.rvc = rvc;
    assert(len);
    for (size_t k = 0; k + 4 <= len; k += 4) {
        u32 w;

        memcpy(&w, out + k, 4);
        wide |= (w & 0xfe00707fu) == 0x02003033u;
    }
    return wide;
}

static void check_muldiv_timing(void)
{
    static const int mults[] = {100, 175, 6400, 6500, 30000};
    unsigned lat_seen = 0;

    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++) {
        u32 step = 0x10000u * (u32)mults[m] / 100;

        for (int v = 0; v < 4; v++) {
            int div = v & 1, wrap = v >> 1, wide = step > RV32REC_STEP32;
            const u32 loop_pc = 0x80010000 + 4 * 107;

            cycle_mult = mults[m];
            cop2_n = 0;
            for (unsigned k = 0; k < 105; k++)
                emit_word(ADDIU(9, 9, 1));
            emit_word(BEQ(0, 0, 1));
            emit_word(0);
            for (unsigned k = 0; k < 117; k++)
                emit_word(ADDIU(9, 9, 1));
            /* sll t3, t1, 19; srav t4, t3, t1: t1 grows by 222 a pass, so
               the shift and the operand size change */
            emit_word(9u << 16 | 11u << 11 | 19u << 6);
            emit_word(9u << 21 | 11u << 16 | 12u << 11 | 0x07);
            /* mult/div t4, t1; mflo t2; mfhi t3 */
            emit_word(12u << 21 | 9u << 16 | (div ? 0x1a : 0x18));
            emit_word(10u << 11 | 0x12);
            emit_word(11u << 11 | 0x10);
            emit_word(BEQ(0, 0, -230));
            emit_word(0);
            wrap_base = wrap ? 0xfffd0000 : 0;
            stop_cycle = wrap_base + 600000;
            gte_setup = muldiv_phase;
            run_gte(NULL, 0);
            gte_setup = NULL;
            assert(exec_calls == 0);
            assert(psxRegs.muldivBusyCycle == run_expected.muldivBusyCycle);
            assert(rec.env.stall == rec.env.stall_at[wide]);
            /* MULT latencies of the passes that ran (t1 = 222 at the first) */
            if (!div)
                for (u32 t = 222; t <= psxRegs.GPR.r[9]; t += 222) {
                    u32 rs = (u32)((s32)(t << 19) >> (t & 31));
                    u32 lz = __builtin_clz((rs ^ (u32)((s32)rs >> 21)) | 1);

                    lat_seen |= 1u << (7 + (2 - lz / 11) * 4);
                }

            /* The loop block is translated in this step's form; across
               RV32REC_STEP32 it is dropped and translates in the other. */
            assert(find_block(loop_pc));
            assert(muldiv_wide_code(loop_pc, cop2_src + 107, 124) == wide);
            {
                u32 flushes = rec.stats.flushes;

                Config.cycle_multiplier = wide ? 100 : 30000;
                psxRec.ApplyConfig();
                assert(rec.env.stall == rec.env.stall_at[!wide]);
                assert(rec.stats.flushes == flushes + 1);
                assert(!find_block(loop_pc));
                assert(muldiv_wide_code(loop_pc, cop2_src + 107, 124) == !wide);
            }
            jit_free();
            psxInt.Shutdown();
        }
    }
    assert(lat_seen == (1u << 7 | 1u << 11 | 1u << 15));
    wrap_base = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* Stall routine calls of COP2 transfers in the last translated run */
static unsigned transfer_checks(void)
{
    return contract_calls[RV32_CALL_STALL] + phase_calls[0];
}

static void phase_note(const void *p, int cmd, int reg)
{
    u32 a = code_addr(p);

    for (unsigned k = 0; k < phase_n; k++)
        if (phase_pc[k] == a) {
            phase_cmd[k] = cmd;
            phase_reg[k] = reg;
            return;
        }
    assert(phase_n < sizeof(phase_pc) / sizeof(*phase_pc));
    phase_pc[phase_n] = a;
    phase_reg[phase_n] = reg;
    phase_cmd[phase_n++] = cmd;
}

static unsigned run_gte_checks(void (*before)(void))
{
    rv32rec_phase_hook = phase_note;
    phase_n = 0;
    memset(contract_calls, 0, sizeof(contract_calls));
    memset(phase_calls, 0, sizeof(phase_calls));
    run_gte(before, 0);
    return transfer_checks();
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

/* A command's busy cycle is stored only while it may be read ahead of the
   cycle, so a saved state can hold another past busy cycle than the
   interpreter's (misc.c saves and loads gteBusyCycle as it is). From a
   busy cycle 1, 2, 45, 100000, 2^30 or 2^30 + 1 cycles past (the
   refresh age bound), each program ends with the
   same cycle, registers and CP2, and busy cycles equal under busy_same(). */
static void check_busy_state(void)
{
    static const u32 past[] = {(u32)-1, (u32)-2, (u32)-45, (u32)-100000,
        (u32)-(1u << 30), (u32)-(1u << 30) - 1};
    psxRegisters first;

    ff_on = 0;
    for (unsigned p = 0; p < 3; p++)
    for (unsigned k = 0; k < sizeof(past) / sizeof(*past); k++) {
        gte_busy = past[k];
        gte_start();
        emit_word(MFC2(11, 24));
        if (p == 0) {
            emit_word(NCLIP);
            emit_word(MFC2(12, 24));
            emit_word(ADDIU(10, 10, 1));
            emit_word(RTPS);
            emit_word(MFC2(13, 14));
        } else if (p == 1) {
            emit_word(GTE(0, 0x13));	/* NCDS, 19 cycles */
            emit_word(ADDIU(9, 0, 1));
            emit_word(BNE(9, 0, 1));
            emit_word(0);
            emit_word(MFC2(12, 24));
        } else {
            emit_word(RTPS);
            for (unsigned d = 0; d < 12; d++)
                emit_word(ADDIU(10, 10, 1));
            emit_word(NCLIP);
            emit_word(BEQ(0, 0, 1));
            emit_word(0);
            emit_word(MFC2(12, 24));
        }
        run_gte(NULL, 0);
        if (!k) {
            first = psxRegs;
            continue;
        }
        assert(psxRegs.cycle == first.cycle && psxRegs.subCycle == first.subCycle);
        assert(!memcmp(&psxRegs.GPR, &first.GPR, sizeof(first.GPR)));
        assert(!memcmp(&psxRegs.CP2, &first.CP2, sizeof(first.CP2)));
        assert(busy_same(psxRegs.gteBusyCycle, first.gteBusyCycle, first.cycle));
    }
    gte_busy = 0;
}

/* Each place that stores a pending command busy cycle (busy_store()), with
   a transfer inside the command's latency after it: a label, JR, the
   block's size cut, an MFC2 helper, LWC2, a slow path that moves the
   cycle (MFLO's stall) and a second command whose slow path does not run,
   loads that a failing T1 guard leaves through, two slow paths that move
   the cycle, a command that waits for the one before (stall_cmd), an LWC2
   helper whose stall moves the cycle and sets busy, a DMA6 start whose
   helper moves the cycle, a loop label reached again with another command
   pending, overflows whose handler reads busy (one after a transfer
   that waited), and a load between DIV and MFLO (the
   flag cleared beside the multiply/divide threshold). */
extern int test_otc_ok;

static void busy_dma_setup(void)
{
    psxRegs.GPR.r[9] = 2;
    psxRegs.GPR.r[10] = 0x11000002;
    psxRegs.GPR.r[12] = 0x1f800000;
    HW_DMA6_MADR = SWAP32(4);
    HW_DMA6_BCR = SWAP32(6);
    HW_DMA6_CHCR = 0;
    HW_DMA_PCR = SWAP32(8u << 24);
    dma6_test = test_otc_ok = 1;
}

/* A command's busy cycle pending at an HLE op whose callback runs another
   command and an LWC2 helper that stalls; the callback returns with its
   own command pending, and MFC2 after the HLE op waits for it. Also in
   chunks: the callback leaves and enters generated code between units
   (cb_check() runs one unit per call first, then chunks; each unit
   leaves generated code at its branch and the next one enters again).
   The second main program stores its busy cycle in an LWC2 helper (the
   flag set) before the HLE op. */
static void check_busy_callback(void)
{
    static const u32 mains[2][10] = {
        {ADDIU(2, 0, 5), GTE(0, 0x13), 0xec000001, 0, MFC2(11, 24), ADDIU(3, 3, 1),
         BEQ(0, 0, -1), 0},
        {ADDIU(2, 0, 5), LUI(8, 0x1f80), GTE(0, 0x13), LWC2(0, 0x1040, 8), 0xec000001, 0,
         MFC2(11, 24), ADDIU(3, 3, 1), BEQ(0, 0, -1), 0},
    };
    /* Branches split it into units, so chunked runs leave and enter
       generated code inside it with a command pending. */
    static const u32 cb[] = {
        GTE(0, 0x13),
        BEQ(0, 0, 1),
        0,
        LUI(8, 0x1f80),
        LWC2(0, 0x1040, 8),	/* I/O: the helper waits */
        BEQ(0, 0, 1),
        0,
        MFC2(12, 24),
        GTE(0, 0x13),
        BEQ(0, 0, 1),
        ADDIU(9, 9, 1),
        MFC2(13, 24),
        JR(31),
        0,
    };

    ff_on = 0;
    prepare = prepare_cb;
    test_hle = cb_hle_op;
    cb_prepare = cb_cu2;
    for (unsigned m = 0; m < 2; m++) {
        unsigned cont = cb_cont_total;

        cb_main = mains[m];
        cb_main_n = m ? 10 : 8;
        cb_check((const u32[]){0x80030000}, 1, cb, sizeof(cb) / sizeof(*cb));
        /* The paths ran: the callback's units, GTE handler and COP2 memory
           helper calls (both runs) and the generated code's exits */
        fprintf(stderr, "busy_callback main %u: units %u/%u, gte calls %u, cop2 mem calls %u, "
            "cb code %u int %u req %u, units continued in chunked runs %u, cycle %u busy %u\n", m,
            cb_units[0], cb_units[1], gte_calls, cop2_mem_calls, rec.stats.cb_code, rec.stats.cb_int,
            rec.stats.cb_req, cb_cont_total - cont, psxRegs.cycle, psxRegs.gteBusyCycle);
    }
    cb_prepare = NULL;
    test_hle = NULL;
    prepare = NULL;
    cb_main = NULL;
}

/* A stub with a command pending: its path is built, or with a small
   RV32REC_SLOW_MAX it is not, and generated code leaves for the
   dispatcher with the busy cycle stored. */
static void check_busy_retry(void)
{
    ff_on = 0;
    for (unsigned p = 0; p < 2; p++) {
        gte_start();
        emit_word(LUI(8, 0x1f80));
        emit_word(GTE(0, 0x16));	/* NCDT, 44 cycles */
        emit_word(LW(11, p ? 0x1044 : 0x1040, 8));	/* I/O: a stub */
        emit_word(MFC2(12, 24));
        run_gte(NULL, 0);
        assert(RV32REC_SLOW_MAX > 48 ? rec.builds && !rec.build_retries
               : rec.build_retries && !rec.builds);
    }
}

/* MFLO's stall moves the cycle after its slow path stored busy (frame
   flag). Then a trap (exits) or, with a small RV32REC_SLOW_MAX, a stub
   without a path (no_path) keeps that busy; the handler or the code
   after reads it before a timer read. */
static void check_busy_exits(int no_path)
{
    static const u32 handler[] = {MFC2(14, 24), LW(15, 0x1100, 10), 0, BEQ(0, 0, -1), 0};

    ff_on = 0;
    gte_start();
    emit_word(LUI(8, 0x7fff));
    emit_word(ORI(8, 8, 0xffff));
    emit_word(LUI(10, 0x1f80));
    emit_word(ADDIU(2, 0, 1000));
    emit_word(ADDIU(3, 0, 7));
    emit_word(GTE(0, 0x16));	/* NCDT, 44 cycles */
    emit_word(0x0043001a);	/* div v0, v1 */
    emit_word(0x00002812);	/* mflo a1: waits */
    if (no_path) {
        emit_word(LW(11, 0x1040, 10));	/* I/O: a stub */
        emit_word(MFC2(14, 24));
        emit_word(LW(15, 0x1100, 10));	/* timer 0 */
        emit_word(0);
    } else
        emit_word(ADD(9, 8, 8));	/* overflow */
    load_words(0x80000080, handler, sizeof(handler) / sizeof(*handler));
    run_gte(NULL, !no_path);
    assert(stall_add_calls > 0);
    if (no_path && RV32REC_SLOW_MAX == 48 && rec.env.lazy)
        assert(rec.build_retries > 0);
}

static void check_busy_points(void)
{
    ff_on = 0;
    static const u32 handler[] = {MFC2(14, 24), BEQ(0, 0, -1), 0};

    for (unsigned p = 0; p < 16; p++) {
        unsigned l, exc = 0;

        gte_start();
        stop_cycle = 4000;
        switch (p) {
        case 0:
            emit_word(ADDIU(9, 0, 2));
            emit_word(GTE(0, 0x13));	/* NCDS, 19 cycles */
            l = cop2_n;
            emit_word(MFC2(11, 24));
            emit_word(ADDIU(9, 9, -1));
            emit_word(BNE(9, 0, l - (cop2_n + 1)));
            emit_word(0);
            break;
        case 1:
            emit_word(LUI(31, 0x8001));
            emit_word(ORI(31, 31, 4 * 8));
            emit_word(GTE(0, 0x13));
            emit_word(JR(31));
            emit_word(0);
            emit_word(ADDIU(10, 10, 1));
            assert(cop2_n == 8);
            emit_word(MFC2(11, 24));
            break;
        case 2:
            while (cop2_n < RV32REC_BLOCK_INSNS)
                emit_word(ADDIU(10, 10, 1));
            emit_word(GTE(0, 0x13));
            emit_word(ADDIU(10, 10, 1));
            emit_word(MFC2(11, 24));
            break;
        case 3:
            emit_word(GTE(0, 0x13));
            emit_word(MFC2(11, 15));	/* a helper */
            break;
        case 4:
            emit_word(LUI(8, 0x8002));
            emit_word(GTE(0, 0x13));
            emit_word(LWC2(0, 0, 8));
            emit_word(MFC2(11, 24));
            break;
        case 5:
            emit_word(ADDIU(2, 0, 1000));
            emit_word(ADDIU(3, 0, 7));
            emit_word(GTE(0, 0x13));
            emit_word(0x0043001a);	/* div v0, v1 */
            emit_word(0x00002812);	/* mflo a1: waits */
            emit_word(MFC2(11, 24));
            emit_word(GTE(0, 0x13));
            emit_word(0x00430018);	/* mult v0, v1 */
            for (unsigned k = 0; k < 4; k++)
                emit_word(ADDIU(10, 10, 1));
            emit_word(0x00002812);	/* mflo a1: done */
            emit_word(MFC2(12, 24));
            break;
        case 6:
            emit_word(LUI(8, 0x8002));
            emit_word(GTE(0, 0x13));
            emit_word(LW(12, 0, 8));
            emit_word(LW(13, 4, 8));
            emit_word(MFC2(11, 24));
            break;
        case 7:
            emit_word(ADDIU(2, 0, 1000));
            emit_word(ADDIU(3, 0, 7));
            emit_word(GTE(0, 0x13));
            emit_word(0x0043001a);	/* div v0, v1 */
            emit_word(0x00002812);	/* mflo a1: waits */
            emit_word(0x0043001a);
            emit_word(0x00002812);	/* waits again */
            emit_word(MFC2(11, 24));
            break;
        case 8:
            emit_word(GTE(0, 0x13));
            emit_word(GTE(0, 0x13));	/* waits for the first */
            emit_word(MFC2(11, 24));
            break;
        case 9:
            emit_word(LUI(8, 0x1f80));
            emit_word(GTE(0, 0x13));
            emit_word(LWC2(0, 0x1040, 8));	/* I/O: the helper */
            emit_word(MFC2(11, 24));
            break;
        case 10:
            gte_setup = busy_dma_setup;
            emit_word(GTE(0, 0x13));
            emit_word(SW(10, 0x10e8, 12));	/* DMA6 CHCR: start */
            emit_word(MFC2(11, 24));
            break;
        case 11:
            emit_word(ADDIU(9, 0, 2));
            emit_word(GTE(0, 0x13));
            l = cop2_n;
            emit_word(MFC2(11, 24));
            emit_word(ADDIU(9, 9, -1));
            emit_word(GTE(0, 0x16));	/* NCDT, 44 cycles */
            emit_word(BNE(9, 0, l - (cop2_n + 1)));
            emit_word(0);
            break;
        case 12:
            emit_word(LUI(8, 0x7fff));
            emit_word(ORI(8, 8, 0xffff));
            emit_word(GTE(0, 0x16));
            emit_word(ADD(9, 8, 8));	/* overflow */
            exc = 1;
            break;
        case 13:
            emit_word(LUI(8, 0x7fff));
            emit_word(ORI(8, 8, 0xffff));
            emit_word(GTE(0, 0x16));
            emit_word(MFC2(11, 24));	/* waits */
            emit_word(ADD(9, 8, 8));	/* overflow */
            exc = 1;
            break;
        case 14:
            /* MFC2 15 is a helper call after the T1 pointer save, which
               moves sp: the busy cycle is stored before it */
            emit_word(GTE(0, 0x13));
            emit_word(LW(11, 0, 4));
            emit_word(MFC2(12, 15));
            emit_word(LW(13, 4, 4));
            emit_word(MFC2(14, 24));
            break;
        default:
            emit_word(ADDIU(2, 0, 1000));
            emit_word(ADDIU(3, 0, 7));
            emit_word(0x0043001a);	/* div v0, v1 */
            emit_word(GTE(0, 0x13));
            emit_word(LUI(8, 0x8002));
            emit_word(LW(12, 0, 8));
            emit_word(0x00002812);	/* mflo a1: waits */
            emit_word(MFC2(11, 24));
            break;
        }
        load_words(0x80000080, handler, 3);
        run_gte(NULL, exc);
        gte_setup = NULL;
        dma6_test = test_otc_ok = 0;
    }
}

/* COP2 transfers skip the stall check where translation shows no stall:
   after another transfer, and gte_cycletab cycles or more after a
   command at the code's step. Joins keep it. At run time, the check
   runs only while busy may be ahead (the entry and command thresholds). */

/* cpu0-clock-c1 Rule B: GTE and multiply/divide timing facts across
   in-block joins and loop headers, against the interpreter, for several
   steps, busy cycles and event deadlines. */
#define JB_MULT(s, t)	((s) << 21 | (t) << 16 | 0x18)
#define JB_MFLO(d)	((d) << 11 | 0x12)
static void jb_event(unsigned delay)
{
    if (!delay)
        return;
    emit_li(9, IO_EVENT);
    emit_word(ADDIU(10, 0, delay));
    emit_word(SW(10, 0, 9));
}

/* A diamond: sel != 0 runs way A, else way B; r13 = 1 or 2 tells which.
   The command runs 3 words after the start on both ways; MFC2 at the join
   (MAC0) is fa + 4 steps after it on way A and fb + 2 on way B. */
static void jb_diamond(unsigned sel, u32 ca, unsigned fa, u32 cb, unsigned fb)
{
    emit_word(ADDIU(9, 0, (int)sel));
    emit_word(BEQ(9, 0, (int)(fa + 5)));
    emit_word(0);
    emit_word(ca);
    emit_word(ADDIU(13, 0, 1));
    for (unsigned k = 0; k < fa; k++)
        emit_word(ADDIU(11, 11, 1));
    emit_word(BEQ(0, 0, (int)(fb + 3)));
    emit_word(0);
    emit_word(cb);
    emit_word(ADDIU(13, 0, 2));
    for (unsigned k = 0; k < fb; k++)
        emit_word(ADDIU(11, 11, 1));
    emit_word(MFC2(10, 24));
}

static u32 jb_sub;

static void jb_set_sub(void)
{
    psxRegs.subCycle = jb_sub;
}

static void check_gte_join(void)
{
    static const int mults[] = {100, 133, 175, 200};
    static const u32 busy[] = {1, 20, 44, 45, 60, (u32)-100};
    static const unsigned delays[] = {0, 1, 4, 7, 13, 22};

    ff_on = 0;
    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++)
    for (unsigned b = 0; b < sizeof(busy) / sizeof(*busy); b++)
    for (unsigned e = 0; e < sizeof(delays) / sizeof(*delays); e++) {
        unsigned checks;

        cycle_mult = mults[m];
        gte_busy = busy[b];
        /* A forward join 13 instructions after NCLIP on the short path:
           the MFC2 at the join needs no check. */
        gte_start();
        jb_event(delays[e]);
        emit_word(ADDIU(9, 0, 1));
        emit_word(NCLIP);
        for (unsigned k = 0; k < 10; k++)
            emit_word(ADDIU(11, 11, 1));
        emit_word(BNE(9, 0, 2));
        emit_word(0);
        emit_word(ADDIU(10, 10, 1));
        emit_word(MFC2(10, 24));
        checks = run_gte_checks(NULL);
        assert(checks == 0);
        /* Two ways in with different last commands and latencies (NCLIP 8,
           RTPS 15) at different distances; both ways run. Near ways
           stall, far ways do not. */
        for (unsigned o = 0; o < 2; o++)
        for (unsigned fa = 0; fa < 21; fa += 10)
        for (unsigned fb = 0; fb < 21; fb += 10)
        for (unsigned sel = 0; sel < 2; sel++) {
            u32 ca = o ? RTPS : NCLIP, cb = o ? NCLIP : RTPS;
            unsigned du = sel ? fa + 4 : fb + 2;

            gte_start();
            jb_event(delays[e]);
            jb_diamond(sel, ca, fa, cb, fb);
            checks = run_gte_checks(NULL);
            assert(psxRegs.GPR.r[13] == (sel ? 1u : 2u));
            if ((du * mults[m] + 99) / 100 < 8)
                assert(checks == 1);
            else if (du * mults[m] / 100 > 15)
                assert(checks == 0);
        }
        /* A loop whose header assumes the preheader's MTC2 (idle) while its
           back edge brings RTPS 3 words before the header: the block is
           emitted again with the header unknown, and the MFC2 there keeps
           its check in every pass. */
        gte_start();
        jb_event(delays[e]);
        emit_word(ADDIU(12, 0, 5));
        emit_word(MTC2(9, 0));
        emit_word(MFC2(10, 14));		/* header */
        emit_word(ADDIU(12, 12, -1));
        emit_word(RTPS);
        emit_word(BNE(12, 0, (u32)-4));
        emit_word(0);
        checks = run_gte_checks(NULL);
        assert(checks >= 4);
        /* Multiply/divide: MULT before a join, MFLO after it, near and
           far */
        for (unsigned far = 0; far < 2; far++) {
            gte_start();
            jb_event(delays[e]);
            emit_word(ADDIU(9, 0, 3));
            emit_word(JB_MULT(9, 9));
            for (unsigned k = 0; k < (far ? 12 : 1); k++)
                emit_word(ADDIU(11, 11, 1));
            emit_word(BNE(9, 0, 2));
            emit_word(0);
            emit_word(ADDIU(10, 10, 1));
            emit_word(JB_MFLO(10));
            run_gte_checks(NULL);
        }
    }
    /* step 1.75 (0x1c000): NCLIP (8 cycles) 5 steps before the MFC2 at the
       join on both ways, so the check is kept. With the command's fraction
       below 0x4000, 8 cycles pass (left = 0); from 0x4000, 9 pass (busy 1
       cycle past). A call shows which by busy before and after it; the
       threshold may skip the call when busy is past. 16 start fractions
       give 4 and 12 per way. Where the phase check has the command's busy
       (way B), busy - now is at most 0 whatever the fraction, so no check
       is emitted. */
    cycle_mult = 175;
    gte_busy = 0;
    gte_setup = jb_set_sub;
    for (unsigned sel = 0; sel < 2; sel++) {
        unsigned left0 = 0, past = 0, skipped = 0;

        for (unsigned f = 0; f < 16; f++) {
            unsigned checks;

            jb_sub = f << 12;
            gte_start();
            jb_diamond(sel, NCLIP, 1, NCLIP, 3);
            stall_left = 99;
            checks = run_gte_checks(NULL);
            assert(psxRegs.GPR.r[13] == (sel ? 1u : 2u));
            assert(checks <= 1);
            assert(!checks || stall_left == 0 || stall_left == -1);
            left0 += checks && stall_left == 0;
            past += !checks || stall_left == -1;
            skipped += !checks;
        }
        printf("gte_join way %c: %u left 0, %u past 1 (%u skipped)\n",
            sel ? 'A' : 'B', left0, past, skipped);
        /* Way B keeps the command's busy fact: no check; way A checks
           through the routine */
        assert(sel ? left0 == 4 && past == 12 : left0 == 0 && past == 16 && skipped == 16);
    }
    gte_setup = NULL;
    cycle_mult = CYCLE_MULT_DEFAULT;
    gte_busy = 0;
    ff_on = 1;
}

static void check_gte_static(void)
{
    static const u32 busy[] = {1, 20, 44, 45, 60, (u32)-100};

    ff_on = 0;
    for (int m = 0; m < 2; m++) {
        cycle_mult = m ? 175 : 100;
        /* Transfers after a transfer, also in a delay slot and after the
           branch (a load in the slot would end the block). busy is ahead
           or past at the first one. After the first block, 1 is past, and
           the branch test moves 60, over 44 ahead, to the cycle. */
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
            assert(run_gte_checks(NULL) == (busy[b] >= 20 && busy[b] <= 45)
                   || rv32rec_t1_force);
        }
        gte_busy = 0;
        /* MTC2, NCLIP (8 cycles), d - 1 adds, MFC2: MFC2 is checked below
           8 words and while d instructions take under 8 cycles. busy is
           past at MTC2. */
        for (unsigned d = 1; d <= 10; d++) {
            u32 step = 0x10000 * cycle_mult / 100;

            gte_start();
            emit_word(MTC2(9, 0));
            emit_word(NCLIP);
            for (unsigned k = 1; k < d; k++)
                emit_word(ADDIU(9, 9, 1));
            emit_word(MFC2(10, 24));
            assert(gte_cycletab[NCLIP & 0x3f] == 8);
            /* At d step >> 16 = 8, busy - now <= 0: no check emitted */
            assert(run_gte_checks(NULL) == (d < 8 && (u64)d * step >> 16 < 8));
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
    /* So does another step with a cycle per instruction, not the same one. */
    for (int k = 0; k < 3; k++) {
        u32 flushes = rec.stats.flushes;

        Config.cycle_multiplier = k ? 200 : 175;
        psxRec.ApplyConfig();
        assert(rec.env.step == psxRegs.subCycleStep);
        assert(rec.stats.flushes == flushes + (k < 2));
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

    /* MTC2, 40 adds, MTC2 without the check; busy is too far ahead to
       stall at the first one, which sets it to the cycle. */
    stop_cycle = 400;
    cop2_n = 0;
    gte_busy = 100;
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
       61 cycles ahead modulo 2^32, the unmoved one would be 20. The moved
       one is past at entry, so the check does not run. */
    cop2_n = 0;
    gte_busy = 0;
    gte_setup = wrap_int_busy;
    wrap_int = int_busy;
    wrap_base = jit_busy - 20;
    stop_cycle = wrap_base + 400;
    emit_word(MFC2(10, 0));
    assert(run_gte_checks(wrap_jit_busy) == 0);
    gte_setup = NULL;
    wrap_base = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* No free link record: links and code cache ways stay unlinked. */
static void links_full(void)
{
    rec.link_used = LINKS;
    rec.link_free = NO_LINK;
}

/* JR ra cache ways of SUB lead to the return blocks in MAIN's page.
   jrc_run() fills them; jrc_links() collects SUB's linked records. */
static void jrc_run(void)
{
    enum { MAIN = 0x80010000, SUB = 0x80012000 };
    const u32 sub[] = {ADDIU(2, 2, 1), JR(31), 0};
    u32 src[16];
    unsigned n = 0, loop;

    src[n++] = ADDIU(8, 0, 30);
    loop = n;
    for (unsigned k = 0; k < 3; k++) {
        src[n++] = JAL(SUB);
        src[n++] = 0;
    }
    src[n++] = ADDIU(8, 8, -1);
    src[n] = BNE(8, 0, (int)loop - (int)n - 1);
    n++;
    src[n++] = 0;
    src[n++] = BEQ(0, 0, -1);
    src[n++] = 0;
    load_words(MAIN, src, n);
    load_words(SUB, sub, 3);
    stop_cycle = 4000;
    rec.stats.jrc_fills = 0;
    run_check(MAIN, 0, data_on);
    assert(rec.stats.jrc_fills == jrc_ways);
}

static unsigned jrc_links(u32 id, struct link **out, int linked)
{
    unsigned n = 0;

    for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next)
        if ((rec.links[i].target & ~0xfffu) == 0x80010000 && (!linked || rec.links[i].linked))
            out[n++] = &rec.links[i];
    return n;
}

/* A live owner's ways into an invalidated page are cleared; a dormant
   owner's ways stay, and its revival clears those whose targets are gone. */
static void check_kept_jrc(void)
{
    struct link *l[8];
    u32 id, word;
    unsigned n;

    if (!jrc_ways)
        return;
    jrc_run();
    id = span_at(find_block(0x80012000) - rec.code);
    n = jrc_links(id, l, 1);
    assert(n >= 1);
    rec_clear(0x80010000, 1);
    assert(rec.spans[id].kind == SP_BLOCK && !jrc_links(id, l, 1));
    regions_check();
    data_off();

    jrc_run();
    id = span_at(find_block(0x80012000) - rec.code);
    n = jrc_links(id, l, 1);
    assert(n >= 1);
    rec_clear(0x80012000, 1);
    rec_clear(0x80010000, 1);
    assert(rec.spans[id].kind == SP_DORMANT && jrc_links(id, l, 1) == n);
    for (u32 s = 1; s < rec.span_count; s++)
        if (rec.spans[s].kind == SP_DORMANT && ram_word(rec.spans[s].pc, &word)
            && word / PAGE_WORDS == (0x10000 >> 2) / PAGE_WORDS)
            retire(s, 1);
    drain();
    load_words(0x80014000, (const u32[]){ADDIU(2, 2, 1), BEQ(0, 0, -2), 0}, 3);
    compile_at(0x80014000);
    compile_at(0x80012000);
    assert(rec.spans[id].kind == SP_BLOCK && !jrc_links(id, l, 1) && jrc_links(id, l, 0) == n);
    regions_check();
    data_off();
}

/* Forward joins (4b-join): random blocks of ALU work, loads and forward
   branches to labels, in a loop, against the interpreter. Pool registers
   kept over a label must hold the same guest register on every arrival. */
static u32 js_seed;

static u32 js_rand(unsigned n)
{
    js_seed = js_seed * 1103515245u + 12345u;
    return (js_seed >> 8) % n;
}

/* 4b-join: pool slot s0 holds r9 on the first branch arrival at L and on
   the fall arrival, r17 on the second (the pool takes slots in turn). The
   label keeps no register that differs between arrivals; the second branch
   is taken, so a kept r9 would read r17. */
static void check_join_arrivals(void)
{
    enum { PC0 = 0x80010000, PC = 0x80010100 };
    u32 src[32];
    unsigned n = 0;

    load_words(PC0, (const u32[]){ADDIU(10, 0, 0), ADDIU(18, 0, 1), ADDIU(9, 0, 5),
        ADDIU(17, 0, 99), 0x08000000 | (PC >> 2 & 0x3ffffff), 0}, 6);
    src[n++] = ADDIU(9, 9, 1);
    src[n++] = BNE(10, 0, 17);
    src[n++] = 0;
    for (unsigned r = 11; r <= 17; r++)
        src[n++] = ADDU(r, r, 0);
    src[n++] = BNE(18, 0, 8);
    src[n++] = 0;
    for (unsigned r = 19; r <= 24; r++)
        src[n++] = ADDU(r, r, 0);
    src[n++] = ADDU(9, 9, 0);
    assert(n == 19);
    src[n++] = ADDU(25, 9, 0);	/* L */
    src[n++] = BEQ(0, 0, -1);
    src[n++] = 0;
    load_words(PC, src, n);
    stop_cycle = 200;
    run_check(PC0, 0, NULL);
    assert(psxRegs.GPR.r[25] == 6);
}

/* 4b-join: as check_join_arrivals(), but the second branch has a load in
   its slot, an arrival the join does not see: with arrivals missing the
   label keeps nothing. */
static void check_join_unseen(void)
{
    enum { PC0 = 0x80010000, PC = 0x80010100 };
    u32 src[32];
    unsigned n = 0;

    load_words(PC0, (const u32[]){ADDIU(10, 0, 0), ADDIU(18, 0, 1), ADDIU(9, 0, 5),
        ADDIU(17, 0, 99), 0x08000000 | (PC >> 2 & 0x3ffffff), 0}, 6);
    src[n++] = ADDIU(9, 9, 1);
    src[n++] = BNE(10, 0, 17);
    src[n++] = 0;
    for (unsigned r = 11; r <= 17; r++)
        src[n++] = ADDU(r, r, 0);
    src[n++] = BNE(18, 0, 8);
    src[n++] = LW(27, 0x100, 0);
    for (unsigned r = 19; r <= 24; r++)
        src[n++] = ADDU(r, r, 0);
    src[n++] = ADDU(9, 9, 0);
    assert(n == 19);
    src[n++] = ADDU(25, 9, 0);	/* L */
    src[n++] = BEQ(0, 0, -1);
    src[n++] = 0;
    load_words(PC, src, n);
    stop_cycle = 200;
    run_check(PC0, 0, NULL);
    assert(psxRegs.GPR.r[25] == 6);
}

/* 4b-join keeps pool registers over a label only when the words after it
   up to the next branch are plain ALU work: not before a load. */
static void check_join_plain(void)
{
    enum { PC = 0x80010000 };

    for (int load = 0; load < 2; load++) {
        const u32 src[] = {
            ADDIU(9, 9, 1),
            BEQ(10, 0, 2),
            0,
            ADDIU(11, 11, 1),
            load ? LW(12, 0, 28) : ADDU(12, 9, 11),
            ADDU(13, 9, 12),
            BEQ(0, 0, -1),
            0,
        };
        unsigned kept = rv32rec_join_kept;

        load_words(PC, src, 8);
        program_pc = PC;
        setup_program();
        jit_setup();
        compile_at(PC);
        assert(load ? rv32rec_join_kept == kept : rv32rec_join_kept > kept);
        jit_free();
        psxInt.Shutdown();
    }
}

static void check_join_stress(void)
{
    static const u8 regs[] = {6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25};
    enum { NR = sizeof(regs), PC = 0x80010000, MAX = 96 };

    js_seed = 1;
    for (unsigned prog = 0; prog < 400; prog++) {
        u32 src[MAX + 8];
        u8 slot[MAX + 8] = {0};
        unsigned n = 0, top;
        int pend[MAX + 8];

        for (unsigned k = 0; k < MAX + 8; k++)
            pend[k] = -1;
        src[n++] = LUI(28, 0x8002);
        for (unsigned k = 0; k < 6; k++)
            src[n++] = ADDIU(regs[js_rand(NR)], 0, (int)js_rand(64) - 32);
        top = n;
        while (n < MAX - 12) {
            unsigned c = js_rand(10), a = regs[js_rand(NR)], b = regs[js_rand(NR)];

            if (c < 4)
                src[n++] = ADDU(regs[js_rand(NR)], a, b);
            else if (c < 6)
                src[n++] = ADDIU(a, b, (int)js_rand(8) - 4);
            else if (c < 7)
                src[n++] = LW(a, 4 * (int)js_rand(16), 28);
            else {
                /* A branch to a word that is no delay slot: often one of a
                   few shared labels, sometimes backward */
                unsigned to = js_rand(4) ? 16 + 16 * js_rand(5) : n + 3 + js_rand(10);
                unsigned d = js_rand(4);

                if (to <= n + 1 && (js_rand(3) || to <= top))
                    to = n + 3 + js_rand(6);
                while (to < MAX - 8 && slot[to])
                    to++;
                if (to >= MAX - 8 || to == n + 1)
                    continue;
                src[n] = (c & 1 ? BEQ(a, b, 0) : BNE(a, b, 0)) | ((to - n - 1) & 0xffff);
                pend[n] = (int)to;
                n++;
                slot[n] = 1;
                /* No load in the slot: a frame that ends at the branch
                   would leave it pending. */
                src[n++] = d == 0 ? 0 : ADDU(regs[js_rand(NR)], a, b);
            }
        }
        /* Targets past the end land on the loop branch. */
        for (unsigned k = 0; k < n; k++)
            if (pend[k] >= (int)n || slot[pend[k] >= 0 ? pend[k] : 0])
                src[k] = (src[k] & 0xffff0000u) | ((n - k - 1) & 0xffff);
        src[n] = BEQ(0, 0, 0) | (((int)top - (int)n - 1) & 0xffff);
        n++;
        src[n++] = ADDIU(regs[js_rand(NR)], regs[js_rand(NR)], 1);
        load_words(PC, src, n);
        for (unsigned k = 0; k < 16; k++)
            ((u32 *)ram)[(0x20000 >> 2) + k] = js_rand(1u << 16) - (1u << 15);
        stop_cycle = 400 + js_rand(400);
        run_check(PC, 0, NULL);
    }
}

/* JR ra code cache (RV32REC_TEST_JRC ways): a callee returns to three
   call sites in a loop, also with ra written in its delay slot and with a
   pending load to ra there, and after its return block was rewritten. All
   runs match the interpreter; the ways fill at most once each. */
static void check_jrc(void)
{
    enum { MAIN = 0x80010000, SUB = 0x80012000 };
    static const u32 subs[][3] = {
        {ADDIU(2, 2, 1), JR(31), 0},
        {ADDIU(2, 2, 1), JR(31), ADDIU(31, 31, 8)},	/* the slot writes ra */
        {ADDIU(2, 2, 1), JR(31), LW(31, 0, 29)},	/* a pending load to ra */
    };

    for (unsigned v = 0; v < 4; v++) {
        u32 src[32], word;
        unsigned n = 0, loop;

        src[n++] = ADDIU(8, 0, 30);
        src[n++] = LUI(29, 0x8002);
        if (v == 3) {
            /* the return block's first word, rewritten with itself */
            src[n++] = LUI(10, (MAIN + 4 * 7) >> 16);
            src[n++] = ORI(10, 10, (MAIN + 4 * 7) & 0xffff);
        } else {
            src[n++] = 0;
            src[n++] = 0;
        }
        loop = n;
        for (unsigned k = 0; k < 3; k++) {
            src[n++] = JAL(SUB);
            src[n++] = 0;
        }
        if (v == 3) {
            src[n++] = LW(11, 0, 10);
            src[n++] = SW(11, 0, 10);
        }
        src[n++] = ADDIU(8, 8, -1);
        src[n] = BNE(8, 0, (int)loop - (int)n - 1);
        n++;
        src[n++] = 0;
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        assert(n <= 32);
        load_words(MAIN, src, n);
        load_words(SUB, subs[v < 3 ? v : 0], 3);
        assert(ram_word(0x80020000, &word));
        ((u32 *)ram)[word] = MAIN + 4 * (loop + 2);
        stop_cycle = 4000;
        rec.stats.jrc_fills = rec.stats.jrc_trains = 0;
        run_check(MAIN, 0, NULL);
        assert(psxRegs.GPR.r[2] == 90 || v == 2);
        /* The frame ends at the first branch at or after stop_cycle, also
           at the return block's event check after a cached JR. */
        if (v == 0)
            for (stop_cycle = 120; stop_cycle < 700; stop_cycle += 23)
                run_check(MAIN, 0, NULL);
        /* With the link pool full a way gets no record: it stays unfilled
           (the lookup trains it again later) and the code goes on to the
           lookup. */
        if (v == 0) {
            u32 full;

            /* With records: each way fills once */
            stop_cycle = 4000;
            rec.stats.jrc_fills = 0;
            run_check(MAIN, 0, NULL);
            assert(rec.stats.jrc_fills == jrc_ways);
            full = rec.stats.link_full;
            rec.stats.jrc_fills = 0;
            run_check(MAIN, 0, links_full);
            assert(psxRegs.GPR.r[2] == 90 && rec.stats.link_full > full);
            assert(!rec.stats.jrc_fills);
        }
        assert(rec.stats.jrc_fills <= 3 * jrc_ways);
        if (!jrc_ways)
            assert(!rec.stats.jrc_fills && !rec.stats.jrc_trains);
        if (v == 2)
            assert(!rec.stats.jrc_fills);
    }
}

#define JALR(rd, rs)	((rs) << 21 | (rd) << 11 | 9)
/* The code cache at JR and JALR sites other than JR ra (env.jrc_any), and
   JR targets in each RAM segment: a function called through t9 (JALR)
   from three sites, which returns through a jump table (JR t1) to KSEG0,
   KUSEG and KSEG1 mirrors of the return points. All runs match the
   interpreter; with ways, the JALR sites fill theirs. */
static void check_jrc3(void)
{
    enum { MAIN = 0x80010000, SUB = 0x80012000 };
    static const u32 seg[3] = { 0x80000000, 0x00000000, 0xa0000000 };
    u32 src[40], sub[8];
    unsigned n = 0, loop;

    src[n++] = ADDIU(8, 0, 30);
    src[n++] = LUI(25, SUB >> 16);
    src[n++] = ORI(25, 25, SUB & 0xffff);
    loop = n;
    for (unsigned k = 0; k < 3; k++) {
        /* t1 = the return point (the ADDIU below) in segment k */
        u32 ret = seg[k] | ((MAIN + 4 * (n + 4)) & 0x1fffffff);

        src[n++] = LUI(9, ret >> 16);
        src[n++] = ORI(9, 9, ret & 0xffff);
        src[n++] = JALR(31, 25);
        src[n++] = 0;
        src[n++] = ADDIU(3, 3, 1);
    }
    src[n++] = ADDIU(8, 8, -1);
    src[n] = BNE(8, 0, (int)loop - (int)n - 1);
    n++;
    src[n++] = 0;
    src[n++] = BEQ(0, 0, -1);
    src[n++] = 0;
    assert(n <= 40);
    sub[0] = ADDIU(2, 2, 1);
    sub[1] = JR(9);
    sub[2] = 0;
    load_words(MAIN, src, n);
    load_words(SUB, sub, 3);
    stop_cycle = 6000;
    rec.stats.jrc_fills = rec.stats.jrc_trains = 0;
    run_check(MAIN, 0, NULL);
    assert(psxRegs.GPR.r[2] == 90 && psxRegs.GPR.r[3] == 90);
    /* Three JALR sites with one target each, and the JR t1 site with three
       return points: each way fills once. */
    /* Each training exit fills a way: JALR sites train too (their exit is
       a JUMPL), so they do not go back to the dispatcher on every run. */
    if (jrc_ways && jrc_any)
        assert(rec.stats.jrc_fills >= 4 && rec.stats.jrc_fills <= 4 * jrc_ways
            && rec.stats.jrc_trains <= rec.stats.jrc_fills + 4);
    else
        assert(!rec.stats.jrc_fills);
    if (!jrc_ways)
        assert(!rec.stats.jrc_fills && !rec.stats.jrc_trains);
}

/* Before the translated run: four 16 KiB code regions, each large enough
   for the shared routine copy and room for blocks */
static void jrc_regions(void)
{
    rec.region_size = 16 << 10;
    rec.code_end = rec.code_start + (64 << 10);
    flush_all();
    assert(rec.regions == 4);
}

/* r9 = addiu v0, v0, 100 for check_jrc2() */
static void jrc_word(void)
{
    psxRegs.GPR.r[9] = ADDIU(2, 2, 100);
}

/* Links whose target is pc and are linked */
static unsigned links_to(u32 pc)
{
    unsigned n = 0;

    for (u32 i = 0; i < rec.link_used; i++)
        n += rec.links[i].target == pc && rec.links[i].linked;
    return n;
}

static void regions_check(void);
static int code_live(const u8 *p);

enum { JRC_SUB = 0x80012000, JRC_A = 0x80014008, JRC_B = 0x80015008 };
#define RV_NOP	0x00000013

/* The block of pc as [*lo, *hi), or 0 */
static int block_range(u32 pc, u8 **lo, u8 **hi)
{
    u8 *body = find_block(pc);

    if (!body)
        return 0;
    *lo = body - RV32REC_BODY - BLOCK_FIRST - SIZE_WORD;
    *hi = *lo + rd32(*lo);
    return 1;
}

/* The link record from pc's block to target, or -1 */
static int jrc_record(u32 pc, u32 target)
{
    u8 *lo, *hi;

    if (!block_range(pc, &lo, &hi))
        return -1;
    for (u32 pg = 0; pg < PAGES; pg++)
        for (u32 i = rec.link_head[pg]; i != NO_LINK; i = rec.links[i].next)
            if (rec.links[i].target == target && rec.links[i].slot >= lo
                && rec.links[i].slot < hi)
                return i;
    return -1;
}

/* A way's li, bne and link slot */
static void jrc_words(int i, u32 *w)
{
    const u8 *way = rec.links[i].slot - RV32REC_JRC_SLOT;

    for (unsigned k = 0; k < 5; k++)
        w[k] = rd32(way + 4 * k);
}

/* check_jrc2() A and B, at each entry: 1 both ways linked; 2 A's slot
   cleared; 3 A linked again by the same record. B's way stays as it was. */
static unsigned jab_stage;
static int jab_rec[2];
static u32 jab_code[2][5];

static void jab_hook(void)
{
    int a = jrc_record(JRC_SUB, JRC_A), b = jrc_record(JRC_SUB, JRC_B);
    u32 w[5];

    regions_check();
    if (!jab_stage) {
        if (a < 0 || b < 0 || !rec.links[a].linked || !rec.links[b].linked)
            return;
        jab_rec[0] = a;
        jab_rec[1] = b;
        jrc_words(a, jab_code[0]);
        jrc_words(b, jab_code[1]);
        jab_stage = 1;
        return;
    }
    assert(a == jab_rec[0] && b == jab_rec[1] && rec.links[b].linked);
    jrc_words(b, w);
    assert(!memcmp(w, jab_code[1], sizeof(w)));
    jrc_words(a, w);
    assert(!memcmp(w, jab_code[0], 12));
    if (jab_stage == 1 && !rec.links[a].linked) {
        assert(w[3] == RV_NOP && w[4] == RV_NOP);
        jab_stage = 2;
    } else if (jab_stage == 2 && rec.links[a].linked) {
        assert(w[3] != RV_NOP);
        jab_stage = 3;
    }
    assert(rec.links[a].linked == (jab_stage != 2));
}

static void jab_before(void)
{
    jab_stage = 0;
    enter_hook = jab_hook;
}

/* check_jrc2() lifetime, at each entry: 1 SUB's ways are all filled (its
   region moves on); 2 a way's slot ran twice, and at an entry whose body
   stays, SUB's region is dropped with its way records; 3 code is built
   over SUB's old way. */
static unsigned jlf_stage;
static u32 jlf_region;
static u8 *jlf_lo, *jlf_hi, *jlf_slot;

static void jlf_hook(void)
{
    u8 *lo, *hi;
    unsigned n = 0;
    u32 r;

    regions_check();
    switch (jlf_stage) {
    case 0:
        if (!block_range(JRC_SUB, &lo, &hi))
            return;
        for (u32 pg = 0; pg < PAGES; pg++)
            for (u32 i = rec.link_head[pg]; i != NO_LINK; i = rec.links[i].next)
                if (rec.links[i].linked && rec.links[i].slot >= lo && rec.links[i].slot < hi) {
                    n++;
                    jlf_slot = rec.links[i].slot;
                }
        if (!jrc_ways || n != jrc_ways)
            return;
        jlf_lo = lo;
        jlf_hi = hi;
        jlf_region = region_of(code_addr(lo), 0);
        if (rec.region == jlf_region)
            next_region();
        fix_watch[0] = code_addr(jlf_slot);
        memset(fix_seen, 0, sizeof(fix_seen));
        jlf_stage = 1;
        return;
    case 1:
        if (fix_seen[0] < 2)
            return;
        /* The regions dropped are those after the current one up to SUB's. */
        for (r = rec.region; r != jlf_region; )
            if ((r = (r + 1) % rec.regions) == (u32)region_of(code_addr(sim_body), 0))
                return;
        do
            next_region();
        while (rec.region != jlf_region);
        assert(!find_block(JRC_SUB));
        for (u32 pg = 0; pg < PAGES; pg++)
            for (u32 i = rec.link_head[pg]; i != NO_LINK; i = rec.links[i].next)
                assert(rec.links[i].slot < jlf_lo || rec.links[i].slot >= jlf_hi);
        fix_watch[0] = 0;
        jlf_stage = 2;
        return;
    case 2:
        if (code_live(jlf_slot))
            jlf_stage = 3;
        return;
    }
}

/* Before the translated run: four 64 KiB code regions */
static void jlf_before(void)
{
    rec.region_size = 64 << 10;
    rec.code_end = rec.code_start + (256 << 10);
    flush_all();
    assert(rec.regions == 4);
    jlf_stage = 0;
    enter_hook = jlf_hook;
}

/* JR ra code cache, targeted:
   - two return targets A and B in their own pages fill the ways; in one pass the code
     rewrites A's first word: A's way slot is cleared and B's way stays, then A is rebuilt
     and its way linked again by the same record (with 2 ways);
   - the loop runs again at its KUSEG mirror: the KSEG0 blocks are replaced, their sites
     and records die, the KUSEG sites fill afresh;
   - the call loop inside a BIOS callback: units, pc and cycles match the interpreter with
     filled hits (cb_check). */
static void check_jrc2(void)
{
    enum { MAIN = 0x80010000, SUB = JRC_SUB, CA = JRC_A - 8, CB = JRC_B - 8 };
    const u32 sub[] = {ADDIU(2, 2, 1), JR(31), 0};
    const u32 call_a[] = {JAL(SUB), 0, 0, 0x08000000 | (CB >> 2 & 0x3ffffff), 0};
    const u32 call_b[] = {JAL(SUB), 0, 0x08000000 | ((MAIN + 4 * 6) >> 2 & 0x3ffffff), 0};
    u32 src[32];
    unsigned n = 0;

    /* A and B, A rewritten when t0 == 20 */
    src[n++] = ADDIU(8, 0, 40);
    src[n++] = ADDIU(11, 0, 20);
    src[n++] = LUI(10, JRC_A >> 16);
    src[n++] = ORI(10, 10, JRC_A & 0xffff);
    src[n++] = 0x08000000 | (CA >> 2 & 0x3ffffff);	/* 4: loop */
    src[n++] = 0;
    src[n++] = ADDIU(8, 8, -1);	/* 6: after B */
    src[n++] = BNE(8, 11, 3);
    src[n++] = 0;
    src[n++] = SW(9, 0, 10);	/* A becomes addiu v0, v0, 100 */
    src[n++] = 0;
    src[n++] = BNE(8, 0, -8);	/* 11 */
    src[n++] = 0;
    src[n++] = BEQ(0, 0, -1);
    src[n++] = 0;
    load_words(MAIN, src, n);
    load_words(SUB, sub, 3);
    load_words(CA, call_a, 5);
    load_words(CB, call_b, 4);
    stop_cycle = 20000;
    prepare = jrc_word;
    run_check(MAIN, 0, jab_before);
    enter_hook = NULL;
    prepare = NULL;
    /* 20 passes with two calls, then 20 with the new A */
    assert(psxRegs.GPR.r[2] == 20 * 2 + 20 * 102);
    assert(jab_stage == (jrc_ways == 2 ? 3 : 0));
    if (jrc_ways) {
        assert(rec.stats.unlinks >= 1 && rec.stats.jrc_fills >= 1);
        assert(links_to(JRC_A) >= 1);
    }

    /* KSEG0, then the same loop at its KUSEG mirror */
    n = 0;
    src[n++] = ADDIU(8, 0, 12);
    src[n++] = 0;
    src[n++] = JAL(SUB);		/* 2: loop */
    src[n++] = 0;
    src[n++] = ADDIU(8, 8, -1);
    src[n++] = BNE(8, 0, -4);
    src[n++] = 0;
    src[n++] = BNE(12, 0, 7);	/* 7: after the second pass */
    src[n++] = 0;
    src[n++] = ADDIU(12, 0, 1);
    src[n++] = ADDIU(8, 0, 12);
    src[n++] = LUI(13, 0x0001);
    src[n++] = ORI(13, 13, 4 * 2);
    src[n++] = JR(13);		/* the loop at 0x00010008 */
    src[n++] = 0;
    src[n++] = BEQ(0, 0, -1);	/* 15 */
    src[n++] = 0;
    load_words(MAIN, src, n);
    stop_cycle = 6000;
    run_check(MAIN, 0, NULL);
    assert(psxRegs.GPR.r[2] == 24 && psxRegs.pc >> 28 == 0);

    /* Small code regions: a chain of 96 blocks ending in JR ra fills them, so
       regions are recycled while the loop runs. */
    {
        enum { CHAIN = 0x80040000 };
        u32 chain[3];

        n = 0;
        src[n++] = ADDIU(8, 0, 6);
        src[n++] = 0;
        src[n++] = JAL(SUB);		/* 2: loop */
        src[n++] = 0;
        src[n++] = JAL(CHAIN);
        src[n++] = 0;
        src[n++] = ADDIU(8, 8, -1);
        src[n++] = BNE(8, 0, -6);
        src[n++] = 0;
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        load_words(MAIN, src, n);
        for (unsigned k = 0; k < 96; k++) {
            chain[0] = ADDIU(9, 9, 1);
            chain[1] = k < 95 ? 0x08000000 | ((CHAIN + 0x40 * (k + 1)) >> 2 & 0x3ffffff)
                : JR(31);
            chain[2] = 0;
            load_words(CHAIN + 0x40 * k, chain, 3);
        }
        stop_cycle = 20000;
        run_check(MAIN, 0, jrc_regions);
        assert(rec.recycles > 0 && psxRegs.GPR.r[8] == 0);
    }

    /* SUB's region dropped after its ways are filled and hit (jlf_hook):
       two call sites, and once at t0 == 10 a new block (LATE) the drop
       runs at */
    {
        enum { LATE = 0x80018000 };
        const u32 late[] = {ADDIU(3, 3, 1), 0x08000000 | ((MAIN + 4 * 10) >> 2 & 0x3ffffff), 0};

        n = 0;
        src[n++] = ADDIU(8, 0, 30);
        src[n++] = ADDIU(11, 0, 10);
        src[n++] = JAL(SUB);		/* 2: loop */
        src[n++] = 0;
        src[n++] = JAL(SUB);
        src[n++] = 0;
        src[n++] = BNE(8, 11, 3);
        src[n++] = 0;
        src[n++] = 0x08000000 | (LATE >> 2 & 0x3ffffff);
        src[n++] = 0;
        src[n++] = ADDIU(8, 8, -1);	/* 10 */
        src[n++] = BNE(8, 0, -10);
        src[n++] = 0;
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        load_words(MAIN, src, n);
        load_words(SUB, sub, 3);
        load_words(LATE, late, 3);
        stop_cycle = 20000;
        run_check(MAIN, 0, jlf_before);
        enter_hook = NULL;
        fix_watch[0] = 0;
        assert(psxRegs.GPR.r[2] == 60 && psxRegs.GPR.r[3] == 1);
        assert(jlf_stage == (jrc_ways ? 3 : 0));
    }

    /* In a callback */
    {
        u32 b[40] = {0};

        n = 0;
        b[n++] = ADDU(17, 31, 0);
        b[n++] = ADDIU(8, 0, 6);
        b[n++] = JAL(0x80030080);	/* 2: loop */
        b[n++] = 0;
        b[n++] = JAL(0x80030080);
        b[n++] = 0;
        b[n++] = ADDIU(8, 8, -1);
        b[n++] = BNE(8, 0, -6);
        b[n++] = 0;
        b[n++] = ADDU(31, 17, 0);
        b[n++] = JR(31);
        b[n++] = 0;
        b[32] = ADDIU(3, 3, 1);
        b[33] = JR(31);
        b[34] = 0;
        prepare = prepare_cb;
        test_hle = cb_hle_op;
        cb_check((const u32[]){0x80030000}, 1, b, 35);
        test_hle = NULL;
        prepare = NULL;
    }
}

/* Before the translated run: no room for built paths, so they run from
   the scratch slot */
static void eb_no_room(void)
{
    compile_at(0x80010000);
    rec.build_ptr = rec.code_ptr;
}

/* Built with a small RV32REC_INSN_ROOM or RV32REC_SLOW_MAX, translations or
   built slow paths pass their ends. Eight cached registers, then not-taken
   BNEs with partial, byte and word accesses at 16-bit offsets from sp in
   their slots, and ADDUs or I/O loads (through the helper) between them, in
   a loop, also with built paths in the scratch slot. Such translations are
   made again with fewer words, such slow paths run through the dispatcher;
   all runs match the interpreter. */
static void check_emit_bound(void)
{
    enum { MAIN = 0x80010000 };
    static const u32 ops[] = {0x22, 0x26, 0x2a, 0x2e, 0x28, 0x29, 0x23, 0x2b};
    static const u16 offs[] = {0x800, 0x7f00, 0x10};
    unsigned drops = rv32rec_emit_drops, retries = 0;

    stop_cycle = 3000;
    for (unsigned o = 0; o < 8; o++)
    for (unsigned f = 0; f < 3; f++) {
        u32 src[64];
        unsigned n = 0, loop;

        src[n++] = LUI(29, 0x8002);
        src[n++] = LUI(30, 0x1f80);
        src[n++] = ADDIU(20, 0, 6);
        loop = n;
        for (unsigned k = 0; k < 8; k++)
            src[n++] = ADDU(8 + k, 16, 17);
        for (unsigned k = 0; k < 6; k++) {
            src[n] = BNE(8, 9, 1);
            n++;
            src[n++] = ops[(o + k) % 8] << 26 | 29 << 21 | 2 << 16 | (offs[f] + 4 * k);
            /* lw a0, 0x1074(s8): I/O through the helper */
            src[n++] = k % 2 ? 0x8c000000 | 30 << 21 | 4 << 16 | 0x1074 : ADDU(3, 3, 2);
        }
        src[n++] = ADDIU(20, 20, -1);
        src[n] = BNE(20, 0, (int)loop - (int)n - 1);
        n++;
        src[n++] = 0;
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        load_words(MAIN, src, n);
        run_check(MAIN, 0, NULL);
        retries += rec.build_retries;
        run_check(MAIN, 0, eb_no_room);
        retries += rec.build_retries;
    }
    assert(RV32REC_INSN_ROOM >= 384 || rv32rec_emit_drops > drops);
    assert(RV32REC_SLOW_MAX >= 256 || retries);
}

/* Before the translated run: the publication link_fail_at fails */
static unsigned link_fail_at;

static void link_fail_before(void)
{
    publish_left = link_fail_at;
}

/* Link patches stop at the first failed publication: unlink_block(),
   walk_links() clearing a page, link_to() setting links to a block, and
   add_link() publish nothing after it. Three blocks of MAIN's page call
   SUB, so three links lead to SUB. Then the same loop with JR ra code cache training runs
   with each of its publications failing in turn: once rec.failed is set,
   nothing but the recovery's routine copies is published, and the run
   matches the interpreter. Then jrc_train() on the last way: its link
   publication failing leaves the way unfilled and the gate closed after two
   publications; entered after a failure it publishes nothing; so does
   ff_off(). A pending T1 drop or a rotation whose unlink fails leaves
   block_at(), compile() and compile_step() without a block and without
   further publications. publish() publishes nothing after a failure; a
   failed block publication alone, a failed resident routine and the
   flush's routine copies keep today's policies. compile() and
   compile_step() entered after a failure neither flush nor publish. */
static void check_link_fail(void)
{
    enum { MAIN = 0x80010000, SUB = 0x80012000 };
    const u32 src[] = {JAL(SUB), 0, JAL(SUB), 0, JAL(SUB), 0, BEQ(0, 0, -1), 0};
    const u32 sub[] = {ADDIU(2, 2, 1), JR(31), 0};
    u32 word;

    load_words(MAIN, src, 8);
    load_words(SUB, sub, 3);
    assert(ram_word(SUB, &word));
    stop_cycle = 2000;
    for (unsigned k = 0; k < 4; k++) {
        u32 page = word / PAGE_WORDS;
        u8 *body;

        run_check(MAIN, 0, NULL);
        assert(psxRegs.GPR.r[2] == 3 && links_to(SUB) == 3);
        body = find_block(SUB);
        if (k == 2) {
            /* All unlinked first; setting them again fails. */
            unlink_block(SUB);
            assert(!rec.failed && !links_to(SUB));
        }
        publish_left = 1;
        pub_calls = 0;
        if (k == 0)
            unlink_block(SUB);
        else if (k == 1)
            walk_links(page);
        else if (k == 2)
            link_to(SUB, body);
        else {
            /* After a failure: nothing published, no record */
            u32 used = rec.link_used, free = rec.link_free;

            rec.failed = 1;
            add_link(rec.code_ptr, span_at(rec.blocks[word] - rec.code_addr), SUB, 0);
            assert(!pub_calls && rec.link_used == used && rec.link_free == free);
            pub_calls = 1;
        }
        assert(rec.failed && pub_calls == 1);
        rec.failed = 0;
        publish_left = 0;
        publish_failed = 0;
    }
    {
        const u32 loop[] = {
            ADDIU(8, 0, 20), JAL(SUB), 0, JAL(SUB), 0, ADDIU(8, 8, -1), BNE(8, 0, -6), 0,
            BEQ(0, 0, -1), 0,
        };
        unsigned failed = 0;

        load_words(MAIN, loop, 10);
        for (link_fail_at = 1; link_fail_at <= 16; link_fail_at++) {
            publish_left = 0;
            publish_failed = 0;
            pub_after_fail = 0;
            run_check(MAIN, 0, link_fail_before);
            assert(psxRegs.GPR.r[2] == 40 && !pub_after_fail);
            failed += publish_failed;
        }
        /* Every publication of the run failed once (12 today) */
        assert(failed >= 8 && failed < 16);
        publish_left = 0;
        publish_failed = 0;
    }
    {
        const u32 calls[] = {JAL(SUB), 0, JAL(SUB), 0, JAL(SUB), 0, BEQ(0, 0, -1), 0};
        struct rv32rec_jrc d;
        u8 *body, *start, *desc = NULL;

        load_words(MAIN, calls, 8);
        for (int prior = 0; prior < 2; prior++) {
            run_check(MAIN, 0, NULL);
            /* The descriptor of SUB's JR ra site */
            body = find_block(SUB);
            start = body - RV32REC_BODY - BLOCK_FIRST - SIZE_WORD;
            desc = NULL;
            for (u8 *p = body; p + sizeof(d) <= start + *(u32 *)start; p += 2) {
                memcpy(&d, p, sizeof(d));
                if (d.pc == SUB && d.ways == 1 && d.gate && d.gate <= p - start
                    && d.way[0] && d.way[0] <= p - start) {
                    assert(!desc);
                    desc = p;
                }
            }
            assert(desc);
            memcpy(&d, desc, sizeof(d));
            d.filled = 0;
            memcpy(desc, &d, sizeof(d));
            memcpy(desc - d.gate, &(u32){0x0000006f}, 4);	/* closed (not run here) */
            pub_calls = 0;
            rec.failed = prior;
            publish_left = prior ? 0 : 2;	/* the way's pc, then its link */
            jrc_train(code_addr(desc), MAIN + 8);
            memcpy(&d, desc, sizeof(d));
            assert(rec.failed && pub_calls == (prior ? 0u : 2u) && !d.filled);
            assert(rd32(desc - d.gate) == 0x0000006f);
            rec.failed = 0;
            publish_left = 0;
            publish_failed = 0;
        }
        /* A pending T1 drop whose unlink fails: block_at() builds nothing */
        run_check(MAIN, 0, NULL);
        assert(links_to(SUB) == 3);
        rec_t1_drop = SUB;
        rec_t1_dropping = 1;
        psxRegs.pc = SUB;
        publish_left = 1;
        publish_failed = 0;
        pub_calls = pub_after_fail = 0;
        assert(!block_at(&psxRegs) && rec.failed && pub_calls == 1 && !pub_after_fail);
        rec.failed = 0;
        publish_left = 0;
        publish_failed = 0;
        /* A rotation whose unlink fails: compile() and compile_step() build
           nothing. SUB is in region 0, MAIN (linked to it) in region 1; the
           next translation needs a rotation, which drops region 0. */
        for (int step = 0; step < 2; step++) {
            u32 w;
            int keep = 1;

            jit_free();
            psxInt.Shutdown();
            setup_program();
            jit_setup();
            rec.region_size = 256 << 10;
            rec.code_end = rec.code_start + (512 << 10);
            flush_all();
            assert(rec.regions == 2);
            compile_at(SUB);
            /* No free room left in SUB's region: the next block retires it. */
            cursor_skip(0, 0);
            next_region();
            assert(rec.region == 1);
            compile_at(MAIN);
            assert(links_to(SUB) == 1);
            cursor_skip(rec.spans[rec.cursor].size - 64, 0);
            publish_left = 1;
            pub_calls = pub_after_fail = 0;
            assert(ram_word(MAIN + 8, &w));
            assert(!(step ? compile_step(MAIN + 8, w, &keep) : compile(MAIN + 8, w)));
            assert(rec.failed && pub_calls == 1 && !pub_after_fail && (!step || !keep));
            rec.failed = 0;
            publish_left = 0;
            publish_failed = 0;
        }
        jit_free();
        psxInt.Shutdown();
        /* Policies kept: a failed block publication leaves pc to the
           interpreter without rec.failed; a failed resident routine leaves
           none; the flush after a failure publishes the routine copies and
           keeps rec.failed; publish() publishes nothing after a failure. */
        setup_program();
        jit_setup();
        {
            u32 w;

            assert(ram_word(MAIN, &w));
            publish_left = 1;
            assert(!compile(MAIN, w) && publish_failed && !rec.failed);
            publish_left = 0;
            publish_failed = 0;
            assert(compile(MAIN, w));
            publish_left = 1;
            resident_setup();
            assert(!rec.env.resident && !rec.failed);
            publish_left = 0;
            publish_failed = 0;
            rec.failed = 1;
            pub_calls = 0;
            flush_all();
            assert(rec.failed && pub_calls == (rec.env.shared_size ? rec.regions : 0));
            pub_calls = 0;
            assert(!publish(rec.code_ptr, 4) && !pub_calls);
            assert(!compile(MAIN, w) && !pub_calls);
            rec.failed = 0;
        }
        /* compile() and compile_step() entered after a failure, with one
           region and no room: no flush, no publication at all */
        for (int step = 0; step < 2; step++) {
            u32 w, flushes;
            int keep = 1;

            rec.region_size = sizeof(code_buf);
            flush_all();
            assert(rec.regions == 1);
            cursor_skip(rec.spans[rec.cursor].size - 64, 0);
            flushes = rec.full_flushes;
            rec.failed = 1;
            pub_calls = 0;
            assert(ram_word(MAIN + 8, &w));
            assert(!(step ? compile_step(MAIN + 8, w, &keep) : compile(MAIN + 8, w)));
            assert(!pub_calls && rec.full_flushes == flushes && (!step || !keep));
            rec.failed = 0;
        }
        /* ff_off() after a failure, on fresh code: the cursor above was left
           64 bytes before the end */
        {
            struct rv32rec_ff *f;

            flush_all();
            f = (void *)(rec.code_ptr + 64);

            memset(rec.code_ptr, 0xa5, 64);
            memset(f, 0, sizeof(*f));
            f->site = 64;
            rec.failed = 1;
            pub_calls = 0;
            ff_off(f, 0);
            /* Nothing published and the site not written */
            assert(!pub_calls && rd32(rec.code_ptr) == 0xa5a5a5a5);
            rec.failed = 0;
        }
    }
}

/* Start phase and multiply/divide busy for check_busy_thresholds() */
static u32 thr_phase, thr_md;

static void thr_setup(void)
{
    psxRegs.subCycle = thr_phase;
    if (thr_md)
        psxRegs.muldivBusyCycle = psxRegs.cycle + thr_md;
}

/* The phase stall check between two GTE commands (stall_phase()): each
   latency, d words between, steps 1x..2.25x and start phases on both sides
   of each 0x4000 step (the check's x = 2^16 - dl - 1 and 2^16 - dl), so
   the constant (dl = 0), certain (left > 1) and SLTU forms all run; the
   run matches the interpreter. */
static void check_gte_phase_edges(void)
{
    static const u32 mults[] = {100, 125, 150, 175, 200, 225};
    static const u32 phases[] = {0, 1, 0x3fff, 0x4000, 0x7fff, 0x8000, 0xbfff, 0xc000, 0xffff};

    ff_on = 0;
    gte_setup = thr_setup;
    thr_md = 0;
    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++)
    for (unsigned ph = 0; ph < sizeof(phases) / sizeof(*phases); ph++) {
        u32 seen = 0;

        cycle_mult = mults[m];
        thr_phase = phases[ph];
        for (unsigned f = 0; f < 64; f++) {
            u32 lat = gte_cycletab[f];

            if (!lat || seen >> (lat & 31) & 1)
                continue;
            seen |= 1u << (lat & 31);
            for (unsigned d = 0; d < lat + 3; d++) {
                gte_start();
                emit_word(ADDIU(9, 0, 1));
                emit_word(GTE(0, f));
                for (unsigned k = 0; k < d; k++)
                    emit_word(ADDIU(10, 10, 1));
                emit_word(NCLIP);
                emit_word(MFC2(11, 24));
                run_gte_checks(NULL);
            }
        }
    }
    gte_setup = NULL;
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* Stalls while the next event (the test's stop_cycle) comes from far
   above the budget cap down through it: a loop of two commands (the
   phase check) and a transfer (the stall routine) runs from stop_cycle =
   cap + 0x1000 + j, so the stalls see next - cycle above the cap by up to
   0x1000, at it and below it; with j in steps of one cycle the cap and
   cap + 1 fall on stalls. At each return of a stall routine its s4 and
   budget word are budget() (the CF_SETS_BUDGET check in sim_enter()). */
static void check_gte_stall_cap(void)
{
    ff_on = 0;
    for (unsigned m = 0; m < 2; m++)
    for (u32 j = 0; j < 24; j++) {
        unsigned l;

        cycle_mult = m ? 175 : 100;
        gte_start();
        stop_cycle = RV32REC_BUDGET_CYCLES + 0x1000 + j;
        emit_word(ADDIU(9, 0, 0x7fff));
        l = cop2_n;
        emit_word(NCLIP);
        emit_word(NCLIP);
        emit_word(MFC2(11, 24));
        emit_word(ADDIU(9, 9, -1));
        emit_word(BNE(9, 0, l - (cop2_n + 1)));
        emit_word(0);
        run_gte_checks(NULL);
        assert(stall_add_calls > 0);
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
}

/* A producer, a join, then its user d instructions after the join, at
   several steps and start phases: the full check runs below the
   threshold and the run matches the interpreter. The join keeps the
   command, so at a step of 1 or more a transfer lat or more words after
   it has no check (busy is at most the cycle). Also a busy cycle ahead
   at entry. */
static void check_busy_thresholds(void)
{
    static const u32 mults[] = {100, 125, 150, 175, 200, 225};
    static const u32 md_rs[] = {1, 0x800, 0x40000000};

    ff_on = 0;
    gte_setup = thr_setup;
    for (unsigned m = 0; m < sizeof(mults) / sizeof(*mults); m++)
    for (unsigned ph = 0; ph < 4; ph++) {
        u32 step = 0x10000 * mults[m] / 100, seen = 0;

        cycle_mult = mults[m];
        thr_phase = ph * 0x4000 + 0x123;
        /* A command of each latency, BNE to the next word after its slot,
           d adds, MFC2: j instructions after the command */
        for (unsigned f = 0; f < 64; f++) {
            u32 lat = gte_cycletab[f];

            if (!lat || seen >> (lat & 31) & 1)
                continue;
            seen |= 1u << (lat & 31);
            for (unsigned d = 0; d < 28; d++) {
                u32 j = d + 3, t = (((u64)lat + 1) << 16) + step - 1;

                gte_start();
                emit_word(ADDIU(9, 0, 1));
                emit_word(GTE(0, f));
                emit_word(BNE(9, 0, 1));
                emit_word(0);
                for (unsigned k = 0; k < d; k++)
                    emit_word(ADDIU(10, 10, 1));
                emit_word(MFC2(11, 24));
                assert(run_gte_checks(NULL)
                    == (j < t / step && !(step >= 0x10000 && j >= lat)));
            }
        }
        /* Busy ahead at entry: MFC2 first after the first block */
        for (u32 b = 1; b <= 50; b++) {
            gte_busy = b;
            gte_start();
            emit_word(MFC2(11, 24));
            emit_word(MFC2(12, 25));
            run_gte_checks(NULL);
        }
        gte_busy = 0;
        /* A command in the slot of a branch not taken replaces the
           transfer before it; MFC2 right after waits for it. */
        gte_start();
        emit_word(ADDIU(9, 0, 1));
        emit_word(MTC2(9, 0));
        emit_word(BEQ(9, 0, 4));
        emit_word(NCLIP);
        emit_word(MFC2(11, 24));
        emit_word(ADDIU(10, 10, 1));
        emit_word(ADDIU(10, 10, 1));
        assert(run_gte_checks(NULL) == 1);
        /* A MULT/DIV stall between a command and its transfer adds cycles
           the threshold does not count; it stays an upper bound. */
        for (unsigned d = 0; d < 10; d++) {
            gte_start();
            emit_word(ADDIU(2, 0, 1000));
            emit_word(ADDIU(3, 0, 7));
            emit_word(GTE(0, 0x13));	/* NCDS, 19 cycles */
            emit_word(0x0043001a);	/* div v0, v1 */
            for (unsigned k = 0; k < d; k++)
                emit_word(ADDIU(10, 10, 1));
            emit_word(0x00002812);	/* mflo a1: waits */
            emit_word(MFC2(11, 24));
            run_gte_checks(NULL);
        }
        /* MULT of each operand latency and DIV, the join, MFLO and MFHI */
        for (unsigned op = 0; op < 4; op++)
        for (unsigned d = 0; d < 44; d++) {
            u32 rs = op < 3 ? md_rs[op] : 1000;

            gte_start();
            emit_word(LUI(2, rs >> 16));
            emit_word(ORI(2, 2, rs));
            emit_word(ADDIU(3, 0, 77));
            emit_word(ADDIU(9, 0, 1));
            emit_word(op < 3 ? 0x00430018 : 0x0043001a);	/* mult/div v0, v1 */
            emit_word(BNE(9, 0, 1));
            emit_word(0);
            for (unsigned k = 0; k < d; k++)
                emit_word(ADDIU(10, 10, 1));
            emit_word(0x00002812);	/* mflo a1 */
            emit_word(0x00003010);	/* mfhi a2 */
            run_gte_checks(NULL);
        }
        /* Multiply/divide busy ahead at entry, also too far for the first
           MFLO but not for MFHI four words later */
        for (u32 b = 1; b <= 60; b++) {
            thr_md = b;
            gte_start();
            emit_word(0x00002812);	/* mflo a1 */
            for (unsigned k = 0; k < 4; k++)
                emit_word(ADDIU(10, 10, 1));
            emit_word(0x00003010);	/* mfhi a2 */
            run_gte_checks(NULL);
        }
        thr_md = 0;
    }
    gte_setup = NULL;
    thr_phase = 0;
    cycle_mult = CYCLE_MULT_DEFAULT;
    ff_on = 1;
}

/* DMA6 BCR for check_md_dma_wrap() */
static u32 wrap_bcr;
extern int test_otc_ok;
extern void (*test_rcnt)(void);

/* The root counters as a later update: the cycle passes any limit after
   the wrap. */
static void wrap_rcnt(void)
{
    psxRegs.psxNextsCounter = psxRegs.cycle;
}

static void dma_wrap_prepare(void)
{
    HW_DMA6_MADR = SWAP32(4);	/* the table stops at the RAM start */
    HW_DMA6_BCR = SWAP32(wrap_bcr);
    HW_DMA6_CHCR = 0;
    HW_DMA_PCR = SWAP32(8u << 24);
    psxRegs.psxNextCounter = 0x40000000;
}

/* MULT or DIV, 20 instructions, a DMA6 start that adds BCR cycles, then
   MFLO and MFHI in the same block: after 2^32 - 32 cycles the old busy
   cycle is ahead again and they wait. With idle, an MFLO right after
   the producer first leaves the unit idle (threshold 0). With runs, that
   many DMA6 runs of BCR cycles (start, stop, start, ...) add up to the
   wrap. */
static void check_md_dma_wrap(void)
{
    static const struct { u32 bcr, runs; } cases[] = {
        {0xffffffe0, 1}, {0xffffffc0, 1}, {0xfffffff0, 1}, {0x80000000, 1}, {1000, 1},
        {0xffffffe0, 2}, {0x7ffffff0, 2}, {0x7fffffe0, 2}, {0x8000, 2}, {0x1ffffffc, 8},
    };

    for (unsigned c = 0; c < sizeof(cases) / sizeof(*cases); c++)
    for (int div = 0; div < 2; div++)
    for (int idle = 0; idle < 2; idle++) {
        u32 src[64];
        unsigned n = 0;

        src[n++] = ADDIU(2, 0, 1000);
        src[n++] = ADDIU(3, 0, 7);
        src[n++] = LUI(12, 0x1f80);
        src[n++] = LUI(10, 0x1100);
        src[n++] = ORI(10, 10, 2);
        src[n++] = ADDIU(9, 0, 2);
        src[n++] = div ? 0x0043001a : 0x00430018;	/* div/mult v0, v1 */
        if (idle)
            src[n++] = 0x00003812;	/* mflo a3: waits */
        for (unsigned k = 0; k < 20; k++)
            src[n++] = ADDIU(9, 9, 1);
        src[n++] = 0xad8a10e8;	/* sw t2, 0x10e8(t4): DMA6 start */
        for (u32 r = 1; r < cases[c].runs; r++) {
            src[n++] = 0xad8910e8;	/* sw t1, 0x10e8(t4): stop */
            src[n++] = 0xad8a10e8;	/* start again */
        }
        src[n++] = 0x00002812;	/* mflo a1 */
        src[n++] = 0x00003010;	/* mfhi a2 */
        src[n++] = BEQ(0, 0, -1);
        src[n++] = 0;
        assert(n <= sizeof(src) / sizeof(*src));
        wrap_bcr = cases[c].bcr;
        prepare = dma_wrap_prepare;
        stop_cycle = 400;
        dma6_test = test_otc_ok = 1;
        test_rcnt = wrap_rcnt;
        load_words(0x80010000, src, n);
        run_check(0x80010000, 0, NULL);
        dma6_test = test_otc_ok = 0;
        test_rcnt = NULL;
        prepare = NULL;
    }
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
        assert(run_gte(NULL, 0) == 5 && EXEC_CALLS(0));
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
       the first 2 MiB of KSEG0, predicted RAM images and the KUSEG
       scratchpad. LWC2 28 and SWC2 15, 28 and 29 use the helper.
       SWC2 also checks page_code. */
    static const struct { u32 base; unsigned calls[2]; } bases[] = {
        { 0x80020100, { 4, 4 } },	/* KSEG0 */
        { 0x00020100, { 64, 4 } },	/* KUSEG */
        { 0xa0020100, { 64, 4 } },	/* KSEG1 */
        { 0x1f800000, { 4, 4 } },	/* scratchpad */
        { 0x9f800000, { 64, 64 } },	/* scratchpad through KSEG0 */
        { 0x80020102, { 64, 64 } },	/* misaligned */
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
        assert(run_gte(NULL, 0) == 0 && EXEC_CALLS(0));
        assert(cop2_mem_calls == bases[b].calls[!!rv32rec_img_on]);
    }

    /* The same with the cache isolated: SWC2 to RAM takes the helper
       (page_code bytes); KSEG1 and the scratchpad stay writable. */
    static const struct { u32 base; unsigned calls[2]; } isolated[] = {
        { 0x80020100, { 33, 33 } },
        { 0xa0020100, { 64, 33 } },
        { 0x1f800000, { 4, 4 } },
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
        assert(run_gte(NULL, 0) == 0 && EXEC_CALLS(0));
        assert(cop2_mem_calls == isolated[b].calls[!!rv32rec_img_on]);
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
        /* Stalls add cycles in the shared check: the SWC2 after RTPS, and
           the first LWC2 while busy is at most 44 cycles ahead of it */
        assert(run_gte(NULL, 0) == 1 && EXEC_CALLS(0) && cop2_mem_calls == 0);
        assert(rv32rec_t1_force
            || stall_moves == (stalls ? 0 : 1 + (busy >= 40 && busy <= 45)));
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
        assert(run_gte_io(0) == 1 && cop2_mem_calls == 8 && EXEC_CALLS(0));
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
            /* SWC2 writes the code page through the helper. A forced
               T1 miss can rebuild the KUSEG LWC2 with an image hint. */
            int retry = rv32rec_t1_force && !(ram_addr & 0xfff);
            unsigned calls = rv32rec_img_on && retry ? 1 : 2;

            assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == calls && EXEC_CALLS(0));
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
    assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 0 && EXEC_CALLS(0));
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
    assert(run_gte(NULL, 0) == 0 && EXEC_CALLS(0) && psxRegs.GPR.r[14] == 100);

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
    assert(run_gte(NULL, 0) == 0 && EXEC_CALLS(0) && psxRegs.GPR.r[14] == 100);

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
    assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 0 && EXEC_CALLS(0));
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
        assert(run_gte(NULL, 0) == 0 && cop2_mem_calls == 6 && EXEC_CALLS(0));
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
        assert(cop2_mem_calls == 1 && EXEC_CALLS(0));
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
            /* A stall adds its cycles in the shared check; the SWC2 to
               t0 + 0x18 once t0 has the loaded 0x2222 (misaligned) takes
               the helper. */
            assert(rec.stats.steps == 1);
            assert(cop2_mem_calls == (o == 5 && psxRegs.GPR.r[8] == 0x2222));
            assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
            assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
            assert(busy_same(psxRegs.gteBusyCycle, ref.gteBusyCycle, ref.cycle));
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

    /* RAM: every offset; the bytes as the merge table has them. Inline,
       and through the helper on the program's page, which has code. */
    for (int stalls = 0; stalls < 2; stalls++)
    for (int code = 0; code < 2; code++) {
        u32 at = code ? 0x80010800 : 0x80020100;

        disable_stalls = stalls;
        cop2_n = 0;
        emit_li(9, v);
        emit_li(10, at);
        for (int r = 0; r < 2; r++)
            for (u32 o = 0; o < 4; o++)
                emit_word((r ? SWR(9, 0, 10) : SWL(9, 0, 10)) | (8 * (4 * r + o) + o));
        for (unsigned k = 0; k < 8; k++)
            want[k] = 0xa0a1a2a3;
        load_words(at, (const u32[]){0xa0a1a2a3, 0, 0xa0a1a2a3, 0,
            0xa0a1a2a3, 0, 0xa0a1a2a3, 0, 0xa0a1a2a3, 0, 0xa0a1a2a3, 0,
            0xa0a1a2a3, 0, 0xa0a1a2a3, 0}, 16);
        stop_cycle = 400;
        assert(run_gte(NULL, 0) == 0 && partial_calls == (code ? 8 : 0) && exec_calls == 0);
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
                assert(!memcmp(ram + (at & 0x1fffff) + 8 * (4 * r + o), m, 4));
                assert(!memcmp(ram + (at & 0x1fffff) + 8 * (4 * r + o) + 4, (u32[]){0}, 4));
            }
    }
    disable_stalls = 0;

    /* The scratchpad in its mirrors and I/O: the writes in order, with the
       cycle, equal in both runs and as the table has them. With split
       tails, the KUSEG scratchpad is merged inline: its words only. */
    for (unsigned s = 0; s < 4; s++) {
        static const u32 bases[] = {0x1f800100, 0x9f800120, 0xbf800140, 0x1f801200};
        static u32 model[256];
        unsigned nw = 0;
        int helper = s;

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
        memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
        assert((helper ? run_gte_io(0) : run_gte(NULL, 0)) == 0
            && partial_calls == (helper ? 9 : 0) && exec_calls == 0);
        /* The inline slot SWL does not exit as a store into code would. */
        assert(helper || rec.stats.reason[RV32REC_X_DIRTY] == 0);
        gte_setup = NULL;
        for (u32 k = 0; k < 256; k++)
            model[k] = 0x5c000000 + k;
        /* In program order: SWL offsets 0-3, SWR offsets 0-3, the slot SWL */
        for (u32 e = 0; e < 9; e++) {
            int r = e >= 4 && e < 8;
            u32 w[2][3], a = base + (e < 8 ? 8 * e + (e & 3) : 0x41);
            unsigned n = swlr_writes(r, a, v, w);

            for (unsigned k = 0; k < n; k++, nw++) {
                assert(!helper || (io_log[nw].addr == w[k][0] && io_log[nw].value == w[k][1]));
                assert(!helper || io_log[nw].write == w[k][2]);
                if (s < 3)
                    memcpy((u8 *)model + (w[k][0] & (0x400 - w[k][2])), &w[k][1], w[k][2]);
            }
        }
        assert(io_n == (helper ? nw : 0));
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

    /* Sources (inline): rt zero, rt == rs, fixed and pool registers, and
       the old rt and base with loads pending */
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
    assert(run_gte(NULL, 0) == 0 && partial_calls == 0
        && (exec_calls == 0 || (rv32rec_t1_force && exec_calls <= t1_run_fails)));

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
        assert(run_gte(NULL, 0) == 0 && partial_calls == 0
        && (exec_calls == 0 || (rv32rec_t1_force && exec_calls <= t1_run_fails)));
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
            /* RAM without code is merged inline. */
            assert(rec.stats.steps == 1 && partial_calls <= 1);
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

/* A branch with a load in its slot to a store into the KUSEG scratchpad
   (tested against P1): the store completes in the block, no exit per
   pass. */
static void check_slot_load_spad_store(void)
{
    const u32 src[] = {LUI(4, 0x1f80), LUI(5, 0x8002),
        BEQ(0, 0, 1), LW(8, 0, 5),
        SW(9, 0x10, 4), ADDIU(3, 3, 1), BEQ(0, 0, -5), 0};

    load_words(0x80010000, src, 8);
    stop_cycle = 600;
    memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
    run_check(0x80010000, 0, NULL);
    assert(psxRegs.GPR.r[3] >= 10 && rec.stats.reason[RV32REC_X_BRANCH] < 4);
}

/* L; N, a load that is a request for a join after it: both are
   translated (a failing T1 guard may run its access in the
   interpreter). */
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
        assert(EXEC_CALLS(0));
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

        assert(direct_run(src, 7, 0x80010000, RV32REC_X_EXEC, 0) == 0);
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

        assert(direct_run(src, 7, 0x80010000, RV32REC_X_COP0, 0) >= 1);
        assert(rec.stats.direct[RV32REC_X_COP0] + rec.stats.reason[RV32REC_X_COP0] >= 2);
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
        u8 *start, *header, *body;
        size_t pad;

        load_words(0x80010000, (const u32[]){0x40096000, 0}, 2);
        program_pc = 0x80010000;
        setup_program();
        jit_setup();
        start = rec.code_ptr;
        body = compile(0x80010000, 0x10000 / 4);
        assert(body);
        header = body - RV32REC_BODY - BLOCK_FIRST - SIZE_WORD;
        pad = header - start;
        assert(pad < 128 && !(pad & 3));
        assert(!(code_addr(body - RV32REC_BODY + RV32REC_CHECK) & 127));
        if (pad)
            assert(*(u32 *)start == (pad | STEP_BIT));
        assert(block_first(body) == 2 * RV32REC_X_COP0);
        assert(*(u32 *)header == (u32)(rec.code_ptr - header));
        assert(pub_code == start && pub_size > SIZE_WORD + BLOCK_FIRST + RV32REC_BODY);
        assert(pub_code + pub_size <= rec.code_ptr && rec.code_ptr - (pub_code + pub_size) < 4);
        jit_free();
        psxInt.Shutdown();
    }
    /* A linked J and a JR lookup hit reach a request-only block: its
       generated exit runs the request, as two interpreter steps. The JR
       site has no code cache here, so the first hit enters the block. */
    int any = jrc_any;

    jrc_any = 0;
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
        ret = run_code(&psxRegs, from, NULL);
        assert(ret == 2 * RV32REC_X_COP0 && psxRegs.pc == target);
        run_exit(&psxRegs, ret);
        assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
        assert(!memcmp(&psxRegs.CP0, &ref.CP0, sizeof(ref.CP0)));
        assert(psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
        assert(psxRegs.subCycle == ref.subCycle);
        jit_free();
        psxInt.Shutdown();
    }
    jrc_any = any;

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

    /* The store is a join: the load is still translated. */
    {
        const u32 join[] = {LW(8, 0, 9), SW(3, 0, 4), ADDU(10, 8, 0),
            BEQ(0, 0, -1), 0, BEQ(0, 0, -5), 0};

        assert(early_stop(join, 7, 0x80010000) == 0);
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
    check_slot_load_spad_store();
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
    /* The routine, the shared routines and the scratch slots */
    static u8 copy[32768];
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
    assert(rec.code_start == start && rec.code_ptr == region_code(0));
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
        assert(cop2_calls == 0 && EXEC_CALLS(0));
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
                assert(run_gte(lz_count, 0) == 0 && EXEC_CALLS(0) && cop2_calls == 0);
                /* A stall of 1-44 cycles moves the cycle count. */
                assert(stall_moves == (!off && left - 1 < 44));
                slow += stall_moves;
            }
            assert(slow == (off ? 0 : 44));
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
        assert(run_gte(lz_count, 0) == 0 && cop2_calls == 0 && stall_moves == stall);
    }
    lz_busy_set = 0;

    /* Cached registers stay in their host registers across the stall
       check, with and without a stall. */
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
        assert(run_gte(lz_count, 0) == 0 && cop2_calls == 0 && stall_moves == stall);
        for (unsigned r = 10; r < 15; r++)
            /* Failed guards rebuild the block, which reads them again. */
            assert(gpr_reg_loads[r] == 0 || rv32rec_t1_force);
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

    /* A stall that passes an event deadline: the shared check sets the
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
        assert(run_gte(lz_count, 0) == 1 && cop2_calls == 0 && stall_moves == 1);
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
                cop2_calls = stall_moves = 0;
                run_exit(&psxRegs, run_step(&psxRegs));
                assert(rec.stats.steps == 1 && cop2_calls == 0 && stall_moves == stall);
                assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
                assert(!memcmp(&psxRegs.CP2, &ref.CP2, sizeof(ref.CP2)));
                assert(busy_same(psxRegs.gteBusyCycle, ref.gteBusyCycle, ref.cycle));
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
        /* MTC2 28; MFC2 15, 28 and 29. The stores through a0
           share a T1 fact over the MFC2 helper: a failing guard runs its
           access as a request. */
        assert(run_cop2() == 4 && EXEC_CALLS(0));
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
            /* MFC2 from SXYP, the IRGB, ORGB and FLAG transfers call their
               helper; the CFC2 at word 255 is translated too. */
            assert(run_cop2() == 5 && EXEC_CALLS(0));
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
            assert(run_gte(lz_count, 0) == 0 && EXEC_CALLS(0) && cop2_calls == 0);
            /* A stall of 1-44 cycles moves the cycle count. */
            assert(stall_moves == (!off && left - 1 < 44));
            slow += stall_moves;
        }
        assert(slow == (off ? 0 : 44));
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
        /* Helpers: MTC2 28, CTC2 31, MFC2 15, 28 and 29. With
           stalls, the 5 MFC2 after NCLIP stall in the shared check. */
        assert(run_cop2() == 5u && gte_calls == 5 && stall_moves == (off ? 0u : 5u));
        assert(EXEC_CALLS(0) && rec.stats.reason[RV32REC_X_SLOT] == 0);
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
            assert(run_gte(lz_count, 0) == 0 && EXEC_CALLS(0));
            assert(rec.stats.reason[RV32REC_X_SLOT] == 0 && cop2_calls == 0);
            /* A stall of 1-44 cycles moves the cycle count. */
            assert(stall_moves == (!off && left - 1 < 44));
            slow += stall_moves;
        }
        assert(slow == (off ? 0 : 44));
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
            assert(run_cop2() == 0 && stall_moves == 1 && exec_calls == 0);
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

/* LWC2 and SWC2 with low parts of the RAM and scratchpad bases that are
   0, positive, negative and unequal. */
static void check_cop2_fold(void)
{
    const u32 rams[] = {0x60000000, 0x60000484, 0x60000800, 0x60000ffc};
    const u32 hws[] = {0x62000000, 0x62000100, 0x62000e00};

    for (unsigned i = 0; i < sizeof(rams) / sizeof(*rams); i++)
        for (unsigned j = 0; j < sizeof(hws) / sizeof(*hws); j++) {
            ram_addr = rams[i];
            hw_addr = hws[j];
            check_gte_mem();
        }
    ram_addr = 0x60000484;
    hw_addr = 0x62000000;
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
/* The timer reads of psxcounters.c (timer 0 outside its sync modes) */
static u32 rcnt_count(u32 index)
{
    u32 count = psxRegs.cycle - rcnts[index].cycleStart;

    if (rcnts[index].rate > 1)
        count /= rcnts[index].rate;
    return count & 0xffff;
}

u32 psxRcntRcount0(void) { return rcnt_count(0); }
u32 psxRcntRcount1(void) { return rcnt_count(1); }
u32 psxRcntRcount2(void) { return rcnt_count(2); }
u32 psxRcntRmode(u32 index)
{
    u16 mode = rcnts[index].mode;

    rcnts[index].mode &= 0xe7ff;
    return mode;
}
u32 psxRcntRtarget(u32 index) { return rcnts[index].target; }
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
/* Fast-forward calls of the last ff_check() with a part of an instruction
   in s3 (rec.stats.ff_frac) */
static unsigned ff_last_frac;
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
            ff_last_frac = rec.stats.ff_frac;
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

/* The same after mult a0, a1; mflo t0: the stall is added before the wait
   starts. With stalls added to s3 (rv32rec_tick.add), the passes start a
   part of an instruction in. */
static const u32 ff_stall_ready[] = {
    0x00850018, 0x00004012,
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
            /* The new block may take the old one's freed place. */
            body = compile(pc + 0x40, word);
            assert(body);
            {
                const struct span *t = &rec.spans[span_at(body - rec.code)];

                d = ff_find_desc(rec.code + t->start, rec.code + t->start + t->size);
            }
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

/* ff_last_frac of the waits after a stall */
static unsigned ff_frac_total;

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
            /* The ready wait after a multiply stall of several lengths;
               ready at each cycle of a few passes, before the first event
               (an entry after it starts at a whole instruction) */
            for (unsigned g = 0; g < 4 * 36; g++) {
                static const u32 a[] = { 4, 0x900, 0x123456, 0x7fffffff };

                ff_defaults();
                ff_start = starts[wrap][0];
                ff_sub = starts[wrap][1];
                stop_cycle = ff_start + 3000;
                ff_idle = 300 + g / 4;
                ff_a0 = a[g % 4];
                n = ff_check(0x80010400, ff_stall_ready, 13, 5);
                assert(n > 0);
                ff_frac_total += ff_last_frac;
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
    /* 175 % has ticks: some wait started a part of an instruction in */
    assert(rv32rec_tick_on < 2 || ff_frac_total > 0);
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
        check_callbacks();
        assert(rvc_on ? rvc_steps > 0 : rvc_steps == 0);
    }
    rvc_on = 1;
}

/* Code at p is in an owner span that is not freed yet. */
static int code_live(const u8 *p)
{
    u32 id = p >= rec.code_start && p < rec.code_end ? span_at(p - rec.code) : 0;

    return id && rec.spans[id].kind != SP_FREE && rec.spans[id].kind != SP_CHILD;
}

/* Bodies of the translations in the regions, with bit 0 set for step
   blocks */
static uintptr_t live_body[8192];
static unsigned live_n;

static int live_kind(const u8 *body, unsigned step)
{
    for (unsigned k = 0; k < live_n; k++)
        if (live_body[k] == ((uintptr_t)body | step))
            return 1;
    return 0;
}

/* Each region's translations end at its fill, inside the region.
   blocks[] and the step table point at live translations of their kind;
   link records are in live code, and linked slots jump to the current
   block of their target. */
static void regions_check(void)
{
    live_n = 0;
    for (u32 r = 0; r < rec.regions; r++) {
        u32 at = region_code(r) - rec.code, prev = 0;

        /* Spans tile the region in order; free neighbors are joined. */
        for (u32 id = rec.region_first[r]; id; prev = id, id = rec.spans[id].next) {
            const struct span *t = &rec.spans[id];

            assert(t->start == at && t->region == r && t->prev == prev && t->size);
            assert(span_at(t->start) == id && span_at(t->start + t->size - 1) == id);
            assert(!(t->kind == SP_FREE && prev && rec.spans[prev].kind == SP_FREE));
            /* Each granule that starts in the span points at it. */
            for (u32 g = (t->start + (1u << GRAN_SHIFT) - 1) >> GRAN_SHIFT;
                 g << GRAN_SHIFT < t->start + t->size; g++)
                assert(rec.gran[g] == id);
            if (t->kind == SP_BLOCK || t->kind == SP_STEP) {
                assert(live_n < sizeof(live_body) / sizeof(*live_body));
                live_body[live_n++] = (uintptr_t)span_body(t) | (t->kind == SP_STEP);
            }
            at += t->size;
        }
        assert(rec.code + at == region_limit(r));
    }
    /* The cursor is a free span of code (or none). */
    assert(!rec.cursor || (rec.spans[rec.cursor].kind == SP_FREE && rec.spans[rec.cursor].size
        && (!rec.data_region || rec.spans[rec.cursor].region != rec.data_region)));
    /* Pages without translated code have no blocks. */
    for (u32 w = 0; w < RAM_WORDS; w++) {
        if (!(rec.page_code[w / PAGE_WORDS] & RV32REC_PAGE_CODE)) {
            w += PAGE_WORDS - 1;
            continue;
        }
        if (rec.blocks[w])
            assert(live_kind(rec.code + (rec.blocks[w] - rec.code_addr), 0));
    }
    for (unsigned s = 0; s < STEPS; s++)
        if (rec.steps[s].valid && rec.steps[s].body)
            assert(live_kind(rec.steps[s].body, 1));
    for (u32 pg = 0; pg < PAGES; pg++)
        for (u32 i = rec.link_head[pg]; i != NO_LINK; i = rec.links[i].next) {
            const struct link *l = &rec.links[i];
            u32 w = rd32(l->slot), dest;
            u8 *body;

            assert(code_live(l->slot));
            /* Dormant owners' links are checked at revival; retired
               owners are not entered again. */
            if (!l->linked || !link_live(l))
                continue;
            if ((w & 3) != 3)
                w = rv32rec_rvc_expand(w & 0xffff);
            /* jal or c.j, or lui and jalr */
            if ((w & 0x7f) == 0x6f)
                dest = code_addr(l->slot) + ((s32)(w & 0x80000000) >> 11 | (w & 0xff000)
                    | (w >> 9 & 0x800) | (w >> 20 & 0x7fe));
            else
                dest = (w & 0xfffff000) + ((s32)rd32(l->slot + 4) >> 20);
            body = find_block(l->target);
            assert(body && dest == code_addr(l->check ? body - (RV32REC_BODY - RV32REC_CHECK) : body));
        }
    /* Each record is in its target pc's chain once, and the chains hold
       the records of the page lists. */
    u32 listed = 0, chained = 0;

#ifdef __GLIBC__
    assert((u8 *)(link_chains() + TCHAINS) <= (u8 *)rec.links + malloc_usable_size(rec.links));
#endif
    for (u32 pg = 0; pg < PAGES; pg++)
        for (u32 i = rec.link_head[pg], prev = NO_LINK, w; i != NO_LINK;
             prev = i, i = rec.links[i].next) {
            assert(rec.links[i].prev == prev && ram_word(rec.links[i].target, &w)
                && w / PAGE_WORDS == pg && listed < LINKS
                && rec.spans[rec.links[i].owner].kind != SP_DORMANT);
            listed++;
        }
    for (u32 c = 0; c < TCHAINS; c++)
        for (u32 i = link_chains()[c], prev = NO_LINK; i != NO_LINK;
             prev = i, i = rec.links[i].tnext) {
            assert(TCHAIN(rec.links[i].target) == c && rec.links[i].tprev == prev
                && chained < LINKS);
            chained++;
        }
    /* Dormant owners' records are out of the lists; retired owners'
       records leave them at the retirement or stay until drain(). */
    u32 detached = 0;

    for (u32 id = 1; id < rec.span_count; id++) {
        u8 kind = rec.spans[id].kind;

        if (kind != SP_BLOCK && kind != SP_STEP && kind != SP_DORMANT && kind != SP_DEAD)
            continue;
        for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next) {
            assert(rec.links[i].owner == id && detached < LINKS);
            if (rec.links[i].prev == LINK_DETACHED)
                detached++;
            else
                assert(kind != SP_DORMANT);
        }
    }
    assert(listed + detached == rec.link_n && chained == listed);
    /* Each dormant block is in the list of its first word's group once. */
    u32 dormant = 0, kept = 0;

#ifdef __GLIBC__
    assert((u8 *)(rec.t1_sigs + T1_SIG_N) <= (u8 *)rec.spans + malloc_usable_size(rec.spans));
#endif
    for (u32 id = 1; id < rec.span_count; id++)
        dormant += rec.spans[id].kind == SP_DORMANT;
    for (u32 g = 0; g < DGROUPS; g++)
        for (u32 id = rec.dormant[g], prev = 0; id; prev = id, id = rec.spans[id].bnext) {
            u32 w;

            assert(rec.spans[id].kind == SP_DORMANT && rec.spans[id].bprev == prev
                && kept < rec.span_count);
            assert(ram_word(rec.spans[id].pc, &w) && w / DGROUP_WORDS == g);
            kept++;
        }
    assert(kept == dormant);
}

static unsigned regions_checks;

static void regions_hook(void)
{
    regions_check();
    regions_checks++;
}

/* Before the translated run: 4 regions of 16 KiB, checked at each entry
   to generated code */
static void regions_small(void)
{
    rec.region_size = 16 << 10;
    rec.code_end = rec.code_start + (64 << 10);
    flush_all();
    assert(rec.regions == 4);
    enter_hook = regions_hook;
}

#define JUMP(a)		(0x08000000 | ((a) >> 2 & 0x3ffffff))

/* Before the translated run: small regions, translations in the second */
static void regions_second(void)
{
    rec.env.cu2 = psxRegs.CP0.n.SR >> 30 & 1;	/* no flush at entry */
    regions_small();
    next_region();
    assert(rec.region == 1);
}

/* Before the translated run: one region, code 1.5 MiB after its start */
static void code_far(void)
{
    rec.env.cu2 = psxRegs.CP0.n.SR >> 30 & 1;	/* no flush at entry */
    rec.region_size = sizeof(code_buf);
    flush_all();
    cursor_skip(3 << 19, 0);
}

/* Region FIFO: a loop through 160 blocks of 118 adds or, in every fifth
   block, 118 stores (a few KiB of code), each jumping to the next (every
   third with a load in the slot, which the next block takes in a step
   block), runs in a 64 KiB cache of 4 regions. Each block also has a
   branch to the first block that is not taken, so newer blocks link to
   older ones. Regions are dropped in turn while blocks link across them,
   and later blocks are built where dropped ones were. */
static void check_regions(void)
{
    static u32 src[160 * 128];
    unsigned n = 0;

    for (unsigned b = 0; b < 160; b++) {
        for (unsigned k = 0; k < 118; k++)
            src[n++] = b % 5 ? ADDIU(9 + k % 4, 9 + k % 4, 0x123) : SW(9 + k % 4, 0x100 + 4 * k, 4);
        src[n] = BNE(14, 0, -(int)n - 1);
        n++;
        src[n++] = 0;
        src[n++] = JUMP(0x80040000 + 4 * 128 * ((b + 1) % 160));
        src[n++] = b % 3 ? 0 : LW(13, 0, 4);
        while (n % 128)
            src[n++] = 0;
    }
    stop_cycle = 400000;
    load_words(0x80040000, src, n);
    regions_checks = 0;
    run_check(0x80040000, 0, regions_small);
    enter_hook = NULL;
    assert(rec.recycles > 8 && rec.full_flushes == 0 && rec.stats.steps > 0);
    assert(regions_checks > 8);
    regions_check();

    /* Shared routine calls go to the copy in their region, here the
       second one; jal does not reach the copy 1.5 MiB back in one large
       region, so those calls take the shared code. */
    for (int far = 0; far < 2; far++) {
        copy_entries = copy_far = 0;
        gte_busy = 20;
        gte_start();
        emit_word(MTC2(9, 0));
        emit_word(NCLIP);
        emit_word(MFC2(10, 24));
        assert(run_gte_checks(far ? code_far : regions_second) == 2 && !copy_far);
        assert(far ? !copy_entries : copy_entries >= 2);
        enter_hook = NULL;
        gte_busy = 0;
    }
}

/* T1 guarded loads */
static u32 t1_i(u32 op, u32 rs, u32 rt, u32 imm)
{
    return op << 26 | rs << 21 | rt << 16 | (imm & 0xffff);
}

static u32 t1_addu(u32 rd, u32 rs, u32 rt)
{
    return rs << 21 | rt << 16 | rd << 11 | 0x21;
}

enum { T1_LW = 0x23, T1_LB = 0x20, T1_LBU = 0x24, T1_LH = 0x21, T1_LHU = 0x25, T1_SW = 0x2b,
    T1_ADDIU = 0x09, T1_ORI = 0x0d, T1_LUI = 0x0f };
static const u32 *t1_table;
static unsigned t1_table_n;

/* Data the T1 programs read: RAM patterns, the scratchpad, a pointer
   table at 0x80030000 */
static void t1_data(void)
{
    for (u32 a = 0x30000; a < 0x32000; a += 4)
        *(u32 *)(ram + a) = a * 0x9e3779b1u;
    for (u32 a = 0x1ffc00; a < 0x200000; a += 4)
        *(u32 *)(ram + a) = a * 0x85ebca6bu;
    for (unsigned i = 0; i < t1_table_n; i++)
        *(u32 *)(ram + 0x30000 + 4 * i) = t1_table[i];
}

static void t1_prepare(void)
{
    for (unsigned i = 0; i < 0x400; i++)
        hw_regs[i] = i * 13 + 5;
}

static void t1_run(const u32 *src, unsigned n, u32 stop)
{
    unsigned guards = rv32rec_t1_guards;

    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = stop;
    rv32rec_t1_fails = 0;
    check_program(src, n, 0x80010000, 0);
    prepare = NULL;
    assert(rv32rec_t1_guards > guards);
}

/* One compiled loop body reads through a0 in KSEG0 RAM, KUSEG RAM, the
   three scratchpad segments, region ends, then bases that fail: KSEG1
   RAM, past the RAM and scratchpad ends, misaligned, I/O. */
static void check_t1_regions(void)
{
    static const u32 bases[] = { 0x80031000, 0x00031100, 0x1f800100, 0x9f800200,
        0xbf800300, 0x1f7ffffc, 0x801ffff0, 0x1f8003f4, 0x80031000, 0xa0031200,
        0x801ffff8, 0x1f8003f8, 0x80031002, IO_TIMER - 4, 0x00031100, 0x9f800000 };
    const u32 n = sizeof(bases) / sizeof(bases[0]);
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4),
        t1_i(T1_LW, 4, 8, 4), t1_i(T1_LW, 4, 9, 8), t1_i(T1_LBU, 4, 10, 6),
        t1_i(T1_LH, 4, 11, 10), t1_addu(2, 2, 8), t1_addu(2, 2, 9), t1_addu(2, 2, 10),
        t1_addu(2, 2, 11), t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 14), 0,
        0x1000ffff, 0,
    };

    t1_table = bases;
    t1_table_n = n;
    t1_run(src, sizeof(src) / 4, 2000);
    assert(rv32rec_t1_covered > 0 && psxRegs.GPR.r[17] == 0);
    t1_table_n = 0;
}

/* A guard fails inside a block after a store and with a load pending:
   the store runs once, the access once, the pending load lands. The base
   is loaded in the block; without load values (peek_on) its prediction
   ends there. */
static void check_t1_interior(void)
{
    static const u32 table[] = { 0xa0030000 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 19, 0x8003), t1_i(T1_LW, 19, 4, 0), t1_i(T1_ORI, 19, 19, 0x100),
        t1_i(T1_LW, 19, 11, 0), 0, t1_i(T1_ADDIU, 11, 11, 1), t1_i(T1_SW, 19, 11, 0),
        t1_i(T1_LW, 19, 12, 4), t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, 4),
        t1_addu(2, 8, 9), t1_addu(3, 12, 0), 0x1000ffff, 0,
    };
    int peek = peek_on;

    t1_table = table;
    t1_table_n = 1;
    peek_on = 0;
    t1_run(src, sizeof(src) / 4, 200);
    peek_on = peek;
    assert(rv32rec_t1_force || rv32rec_t1_fails >= 1);
    t1_table_n = 0;
}

/* Two pointers live, one of ra, across an I/O load's helper call (the
   slow path saves them), with guest registers in the other pool slots */
static void check_t1_slots(void)
{
    static const u32 table[] = { 0x80031000, 0x80031040 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 31, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LUI, 0, 20, IO_TIMER >> 16), t1_i(T1_ORI, 20, 20, IO_TIMER & 0xffff),
        t1_addu(2, 3, 6), t1_addu(7, 14, 15), t1_addu(24, 25, 22), t1_addu(23, 1, 30),
        t1_i(T1_LW, 31, 8, 0), t1_i(T1_LW, 5, 9, 0),
        t1_addu(2, 2, 3), t1_addu(6, 6, 7), t1_addu(14, 14, 15), t1_addu(22, 22, 23),
        t1_i(T1_LW, 20, 10, 0), t1_i(T1_LW, 31, 11, 4), t1_i(T1_LW, 5, 12, 4),
        t1_i(T1_LHU, 31, 13, 8), t1_i(T1_LB, 5, 15, 9), t1_addu(2, 2, 11),
        t1_addu(2, 2, 12), t1_addu(2, 2, 13), t1_addu(2, 2, 10), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 2;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--)
        t1_run(src, sizeof(src) / 4, 300);
    rvc_on = 1;
    t1_table_n = 0;
}

/* Five pointers live across an I/O load's helper call: the slow path
   saves and reloads them, and the accesses after it stay covered. */
static void check_t1_slots5(void)
{
    static const u32 table[] = { 0x80031000, 0x80031040, 0x80031080, 0x800310c0,
        0x80031100 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 31, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LW, 16, 4, 8), t1_i(T1_LW, 16, 2, 12), t1_i(T1_LW, 16, 16, 16),
        t1_i(T1_LUI, 0, 20, IO_TIMER >> 16), t1_i(T1_ORI, 20, 20, IO_TIMER & 0xffff),
        t1_i(T1_LW, 31, 8, 0), t1_i(T1_LW, 5, 3, 0), t1_addu(8, 8, 3),
        t1_i(T1_LW, 4, 3, 0), t1_addu(8, 8, 3), t1_i(T1_LW, 2, 3, 0), t1_addu(8, 8, 3), t1_i(T1_LW, 16, 3, 0), t1_addu(8, 8, 3),
        t1_i(T1_LW, 20, 3, 0), t1_addu(8, 8, 3),
        t1_i(T1_LW, 31, 3, 4), t1_addu(8, 8, 3), t1_i(T1_LW, 5, 3, 4), t1_addu(8, 8, 3),
        t1_i(T1_LW, 4, 3, 4), t1_addu(8, 8, 3), t1_i(T1_LW, 2, 3, 4), t1_addu(8, 8, 3),
        t1_i(T1_LW, 16, 3, 4), t1_addu(8, 8, 3),
        0x1000ffff, 0,
    };
    t1_table = table;
    t1_table_n = 5;
    rv32rec_t1_saved = 0;
    t1_run(src, sizeof(src) / 4, 300);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_saved == 5);
    t1_table_n = 0;
}

/* Writes end facts: a load into its own base (the next instruction still
   reads the old base), an ALU write, a pointer read from memory */
static void check_t1_writes(void)
{
    static const u32 table[] = { 0, 0x80031000, 0x80031800 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 4, 0x8003), t1_i(T1_LW, 4, 8, 0x10), t1_i(T1_LW, 4, 4, 4),
        t1_i(T1_LW, 4, 9, 0x14), t1_i(T1_LW, 4, 10, 0), t1_i(T1_LW, 4, 11, 4),
        t1_i(T1_ADDIU, 4, 4, 8), t1_i(T1_LW, 4, 12, 0), t1_i(T1_LW, 4, 13, 4),
        t1_i(T1_LUI, 0, 6, 0x8003), t1_i(T1_LW, 6, 14, 0x10), t1_i(T1_LW, 6, 6, 8), 0,
        t1_i(T1_LW, 6, 15, 0), t1_i(T1_LW, 6, 24, 4), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 3;
    t1_run(src, sizeof(src) / 4, 200);
    t1_table_n = 0;
}

/* Displacements at the 12-bit limits and beyond; a scratchpad interval
   of 1024 bytes, and of 1028 (I/O after it: the guard fails) */
static void check_t1_bounds(void)
{
    static const u32 table[] = { 0x80031800, 0x1f800000, 0x9f800000 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LW, 16, 6, 8), t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, -2048), t1_i(T1_LW, 4, 10, 2040),
        t1_i(T1_LW, 4, 11, 2044), t1_i(T1_LBU, 4, 12, 2047), t1_i(T1_LW, 4, 13, -2052),
        t1_i(T1_LW, 5, 14, 0), t1_i(T1_LW, 5, 15, 1020),
        t1_i(T1_LW, 6, 24, 4), t1_i(T1_LW, 6, 25, 1024), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 3;
    t1_run(src, sizeof(src) / 4, 200);
    t1_table_n = 0;
}

static void t1_prepare_ram0(void)
{
    t1_prepare();
    memcpy(ram, "\x5a\xa5\x3c\xc3", 4);
}

/* A fact of bytes lo and hi through a base read from the table: its last
   byte at the RAM end runs covered; one byte further fails the guard (the
   access at 0x80200000 reads the mirror of RAM's first word). Without
   load values (peek_on), as the base is loaded in the block. */
static void t1_ram_end(u32 base, s16 lo, s16 hi, int fail)
{
    const u32 table[] = { base };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
        t1_i(T1_LBU, 4, 8, lo), t1_i(T1_LBU, 4, 9, hi), t1_addu(2, 8, 9), 0x1000ffff, 0,
    };
    unsigned guards = rv32rec_t1_guards;
    int peek = peek_on;

    t1_table = table;
    t1_table_n = 1;
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare_ram0;
    stop_cycle = 200;
    rv32rec_t1_fails = 0;
    peek_on = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    peek_on = peek;
    prepare = NULL;
    assert(rv32rec_t1_guards > guards);
    if (!rv32rec_t1_force)
        assert(fail ? rv32rec_t1_fails >= 1 : !rv32rec_t1_fails);
    t1_table_n = 0;
}

/* The T1 guard's RAM end for spans 1, 4 and 4092 (displacements
   -2048..2043, the planner's widest): the last valid start and the first
   invalid one */
static void check_t1_ram_end(void)
{
    t1_ram_end(0x801fffff, 0, 0, 0);
    t1_ram_end(0x80200000, 0, 0, 1);
    t1_ram_end(0x801ffffc, 0, 3, 0);
    t1_ram_end(0x801ffffd, 0, 3, 1);
    t1_ram_end(0x801ff804, -2048, 2043, 0);
    t1_ram_end(0x801ff805, -2048, 2043, 1);
}

/* A loop whose block has an I/O fact (a1) before a RAM fact (a0): after
   the I/O guard fails, the rebuilt block keeps the RAM fact. */
static void check_t1_keep(void)
{
    static const u32 table[] = { 0x80031000, IO_TIMER };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_ADDIU, 0, 17, 6),
        /* loop: */
        t1_i(T1_LW, 5, 8, 0), t1_i(T1_LW, 5, 9, 0), t1_i(T1_LW, 4, 10, 0),
        t1_i(T1_LW, 4, 11, 4), t1_addu(2, 2, 8), t1_addu(2, 2, 9), t1_addu(2, 2, 10),
        t1_addu(2, 2, 11), t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 4 - 14), 0,
        0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 2;
    rv32rec_t1_watch = 0x80010010;
    t1_run(src, sizeof(src) / 4, 400);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_fails >= 1 && rv32rec_t1_watch_covered >= 1);
    rv32rec_t1_watch = 0;
    t1_table_n = 0;
}

/* Two I/O facts in one loop block fail one after the other; the
   block keeps its RAM fact until the failure limit. */
static void check_t1_chain(void)
{
    static const u32 table[] = { 0x80031000, IO_TIMER, IO_TIMER - 8 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LW, 16, 6, 8), t1_i(T1_ADDIU, 0, 17, 8),
        /* loop: */
        t1_i(T1_LW, 4, 10, 0), t1_i(T1_LW, 4, 11, 4),
        t1_i(T1_LW, 5, 8, 0), t1_i(T1_LW, 5, 9, 0), t1_i(T1_LW, 6, 12, 8),
        t1_i(T1_LW, 6, 13, 8), t1_addu(2, 2, 8), t1_addu(2, 2, 12), t1_addu(2, 2, 10),
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 5 - 16), 0, 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 3;
    rv32rec_t1_watch = 0x80010014;
    t1_run(src, sizeof(src) / 4, 600);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_fails >= 2 && rv32rec_t1_watch_covered >= 1);
    rv32rec_t1_watch = 0;
    t1_table_n = 0;
}

/* Facts go on after branches that fall through (F1a), with the guards of
   the plan without it: words 8 and 9 (in word 4's interval) and the lone
   word 16 are covered; word 12 reaches past it and stays a guard. */
static void check_t1_branch(void)
{
    static const u32 table[] = { 0x80031000, 0, 0 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 17, 8), 0,
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, 8), t1_i(0x05, 17, 0, 21 - 7), 0,
        t1_i(T1_LW, 4, 10, 4), t1_i(T1_LW, 4, 11, 0), t1_i(0x05, 17, 0, 21 - 11), 0,
        t1_i(T1_LW, 4, 12, 16), t1_i(T1_LW, 4, 13, 0), t1_i(0x05, 17, 0, 21 - 15), 0,
        t1_i(T1_LW, 4, 14, 8), t1_addu(2, 8, 9), t1_addu(2, 2, 10), t1_addu(2, 2, 12),
        t1_addu(2, 2, 14), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 3;
    rv32rec_t1_watch = 0x80010000;
    t1_run(src, sizeof(src) / 4, 200);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_watch_covered == 5);
    rv32rec_t1_watch = 0;
    t1_table_n = 0;
}

/* An I/O base read once before a branch and once after it: neither
   access becomes a guard (the plan without F1a has none), so no guard
   fails. The RAM base a1 keeps a guard. */
static void check_t1_branch_io(void)
{
    static const u32 table[] = { IO_TIMER, 0x80031000, 0 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LW, 16, 17, 8), t1_i(T1_LW, 5, 10, 0), t1_i(T1_LW, 5, 11, 4),
        t1_i(T1_LW, 4, 8, 0), t1_i(0x05, 17, 0, 12 - 8), 0, t1_i(T1_LW, 4, 9, 0),
        t1_addu(2, 8, 9), t1_addu(2, 2, 10), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 3;
    t1_run(src, sizeof(src) / 4, 200);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_fails == 0);
    t1_table_n = 0;
}

static int t1_marked(u32 p, u32 q)
{
    const struct rv32rec_t1_no *e = &rec_t1_no[RV32REC_T1_SLOT(p, q)];

    return e->block == p && e->at == q;
}

/* Failure memory: empty table (block 0 too), the 4th failure, a replaced
   whole-block mark, a shared count entry, the limit since the flush,
   flush and region drop */
static void check_t1_tables(void)
{
    u32 p = 0x80010000, p2, word;
    unsigned guards;

    program_pc = 0x80014000;
    setup_program();
    jit_setup();
    rv32rec_t1_on = 1;
    assert(!t1_marked(0, 0) && !t1_marked(0, RV32REC_T1_ALL) && !rec_t1_off);
    for (u32 k = 1; k <= 3; k++) {
        t1_fail(p, p + 4 * k);
        assert(t1_marked(p, p + 4 * k) && !t1_marked(p, RV32REC_T1_ALL));
    }
    t1_fail(p, p + 16);
    assert(t1_marked(p, RV32REC_T1_ALL) && !t1_marked(p, p + 16));
    for (p2 = p + 4; RV32REC_T1_SLOT(p2, p2 + 4) != RV32REC_T1_SLOT(p, RV32REC_T1_ALL)
            || T1_COUNT_SLOT(p2) == T1_COUNT_SLOT(p); p2 += 4)
        ;
    t1_fail(p2, p2 + 4);
    assert(!t1_marked(p, RV32REC_T1_ALL) && t1_marked(p2, p2 + 4));

    flush_all();
    for (p2 = p + 4; T1_COUNT_SLOT(p2) != T1_COUNT_SLOT(p); p2 += 4)
        ;
    for (unsigned k = 0; k < 6; k++) {
        t1_fail(p, p + 4);
        t1_fail(p2, p2 + 4);
    }
    assert(!t1_marked(p, RV32REC_T1_ALL) && !t1_marked(p2, RV32REC_T1_ALL));
    while (rec_t1_flush_fails <= T1_FLUSH_FAILS) {
        assert(!rec_t1_off);
        t1_fail(p, p + 4);
    }
    assert(rec_t1_off);
    /* New blocks have no guards, even for loads that would have them. */
    t1_data();
    {
        const u32 src[] = { t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
            t1_i(T1_LW, 4, 8, 4), t1_i(T1_LW, 4, 9, 8), 0x1000ffff, 0 };

        load_words(0x80014000, src, 7);
        guards = rv32rec_t1_guards;
        assert(ram_word(0x80014000, &word) && compile(0x80014000, word));
        assert(!rec.env.t1 && rv32rec_t1_guards == guards);
    }
    /* A block marked for every guard gets none, also after another block
       planned guards at the same word offsets. */
    flush_all();
    {
        const u32 src[] = { t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
            t1_i(T1_LW, 4, 8, 4), t1_i(T1_LW, 4, 9, 8), 0x1000ffff, 0 };

        load_words(0x80015000, src, 7);
        load_words(0x80016000, src, 7);
        assert(ram_word(0x80015000, &word) && compile(0x80015000, word));
        for (u32 k = 1; k <= 4; k++)
            t1_fail(0x80016000, 0x80016000 + 4 * k);
        assert(t1_marked(0x80016000, RV32REC_T1_ALL));
        guards = rv32rec_t1_guards;
        assert(ram_word(0x80016000, &word) && compile(0x80016000, word));
        assert(rv32rec_t1_guards == guards);
    }
    flush_all();
    assert(!rec_t1_off && !rec_t1_flush_fails && !t1_marked(p, p + 4));
    t1_fail(p, p + 8);
    region_retire(0);
    assert(t1_marked(p, p + 8));
    rv32rec_t1_on = 0;
}

/* A loop at pc 0 whose first load (I/O base) fails its guard: block 0 is
   dropped and rebuilt with its RAM fact; it fails once. */
static void t1_prepare_pc0(void)
{
    t1_prepare();
    psxRegs.GPR.r[4] = 0x80031000;
    psxRegs.GPR.r[5] = IO_TIMER;
    psxRegs.GPR.r[17] = 6;
}

static void check_t1_pc0(void)
{
    const u32 src[] = {
        t1_i(T1_LW, 5, 8, 0), t1_i(T1_LW, 5, 9, 0), t1_i(T1_LW, 4, 10, 0),
        t1_i(T1_LW, 4, 11, 4), t1_addu(2, 2, 8), t1_addu(2, 2, 10),
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 0 - 8), 0, 0x1000ffff, 0,
    };

    rv32rec_t1_on = 1;
    t1_data();
    stop_cycle = 400;
    rv32rec_t1_fails = 0;
    rv32rec_t1_watch = 0;
    rv32rec_t1_watch_covered = 0;
    prepare = t1_prepare_pc0;
    load_words(0, src, sizeof(src) / 4);
    run_check(0, 0, NULL);
    prepare = NULL;
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_fails >= 1 && rv32rec_t1_fails <= 3 && rv32rec_t1_watch_covered >= 1);
    assert(psxRegs.GPR.r[17] == 0);
}

/* 48 LB words of a T3 block: guards re-take slots that get() just
   used, and base registers change through load delays (lb at, -1(zero)
   before a guard of at). */
static void t1_prepare_lb(void)
{
    static const u8 regs[] = { 1, 2, 3, 6, 7, 12, 13 };

    t1_prepare();
    for (unsigned k = 0; k < sizeof(regs); k++)
        psxRegs.GPR.r[regs[k]] = 0x80031000 + 0x100 * k;
}

static void check_t1_retag(void)
{
    const u32 src[] = {
        0x8020ffff, 0x8027ffff, 0x8026ffff, 0x8024ffff, 0x8025ffff, 0x800bffff,
        0x800affff, 0x8008ffff, 0x8009ffff, 0x8016ffff, 0x8015ffff, 0x81adffff,
        0x81aeffff, 0x81afffff, 0x81b0ffff, 0x8000ffff, 0x818dffff, 0x80daffff,
        0x80f1ffff, 0x80f2ffff, 0x80f3ffff, 0x80f4ffff, 0x80f5ffff, 0x80daffff,
        0x80f1ffff, 0x80f2ffff, 0x80f3ffff, 0x80f4ffff, 0x8058ffff, 0x8032ffff,
        0x8001ffff, 0x8030ffff, 0x802affff, 0x8072ffff, 0x8071ffff, 0x8070ffff,
        0x806effff, 0x806fffff, 0x806dffff, 0x806cffff, 0x806bffff, 0x806affff,
        0x8069ffff, 0x8068ffff, 0x8046ffff, 0x8067ffff, 0x8007ffff, 0x802affff,
        0x1000ffff, 0,
    };
    unsigned guards = rv32rec_t1_guards;

    rv32rec_t1_on = 1;
    t1_data();
    stop_cycle = 300;
    prepare = t1_prepare_lb;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    assert(rv32rec_t1_guards > guards);
}

/* A block marked for every guard runs after another block planned an
   8-byte guard at the same word offsets: its second load (0x400 past a
   base 8 bytes before the RAM end) must read the mirror as the
   interpreter does. */
static void t1_stale_before(void)
{
    u32 word;

    assert(ram_word(0x80015000, &word) && compile(0x80015000, word));
    for (u32 k = 1; k <= 4; k++)
        t1_fail(0x80016000, 0x80016000 + 4 * k);
}

static void check_t1_stale(void)
{
    static const u32 table[] = { 0x801ffff8 };
    const u32 seed[] = { t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, 4), 0x1000ffff, 0 };
    const u32 src[] = { t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, 0x400), 0x1000ffff, 0 };

    rv32rec_t1_on = 1;
    t1_table = table;
    t1_table_n = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 200;
    load_words(0x80015000, seed, 7);
    load_words(0x80016000, src, 7);
    run_check(0x80016000, 0, t1_stale_before);
    prepare = NULL;
    t1_table_n = 0;
}

enum { T1_SB = 0x28, T1_SH = 0x29 };

/* One loop body stores and loads through a0 in KSEG0 RAM, KUSEG RAM, the
   three scratchpad segments and region ends, then bases that fail: KSEG1
   RAM, past the RAM end, misaligned, I/O (a cycle bump). */
static void check_t1_stores(void)
{
    u32 save_hw = hw_addr;

    static const u32 bases[] = { 0x80031000, 0x00031100, 0x1f800100, 0x9f800200,
        0xbf800300, 0x1f7ffffc, 0x801ffff0, 0x1f8003f0, 0x80031000, 0xa0031200,
        0x801ffff8, 0x80031002, IO_BUMP - 4, 0x00031100, 0x9f800000 };
    const u32 n = sizeof(bases) / sizeof(bases[0]);
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4),
        t1_i(T1_LW, 4, 8, 4), t1_i(T1_ADDIU, 8, 8, 3), t1_i(T1_SW, 4, 8, 8),
        t1_i(T1_SB, 4, 8, 5), t1_i(T1_SH, 4, 8, 10), t1_i(T1_LW, 4, 9, 8),
        t1_i(T1_LBU, 4, 10, 5), t1_addu(2, 2, 9), t1_addu(2, 2, 10),
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 15), 0, 0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_table = bases;
    t1_table_n = n;
    hw_addr = 0x62000e00;
    t1_run(src, sizeof(src) / 4, 3000);
    assert(rv32rec_t1_covered > 0 && psxRegs.GPR.r[17] == 0);
    t1_table_n = 0;
    ram_addr = save;
    hw_addr = save_hw;
}

/* Low address bits known from definitions in the block: values from a
   pointer table with each low bit pattern, then AND with -4 (aligned),
   ADDIU by 1 or 2, SLL by 1, OR, ANDI; the mask -4 is set in the loop. Loads and stores whose address is
   known aligned run without the mask or test; the others keep them. A
   base aligned before the loop and changed inside it is unknown at the
   loop head. Plain paths, then T1 guards. */
static void check_mem_align(void)
{
    static const u32 table[] = { 0x80031000, 0x80031001, 0x80031002, 0x80031003,
        0x80031006, 0x80031105, 0x8003100c, 0x80031ffd };
    const u32 n = sizeof(table) / sizeof(table[0]);
#define MA_R(rs, rt, rd, f) ((rs) << 21 | (rt) << 16 | (rd) << 11 | (f))
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LUI, 0, 15, 0xffff),
        t1_i(T1_LW, 16, 27, 0), t1_i(T1_ORI, 15, 15, 0xfffc),
        t1_i(T1_ADDIU, 0, 17, n), MA_R(27, 15, 26, 0x24),
        /* loop: */
        t1_i(T1_LH, 26, 28, 0), t1_i(T1_ADDIU, 26, 26, 1),
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4),
        t1_i(T1_LUI, 0, 15, 0xffff), t1_i(T1_ORI, 15, 15, 0xfffc),
        MA_R(4, 15, 14, 0x24),			/* and: aligned */
        t1_i(T1_LW, 14, 8, 0), t1_i(T1_LH, 14, 9, 2),
        t1_i(T1_ADDIU, 14, 18, 1), t1_i(T1_LH, 18, 10, 0),
        t1_i(T1_ADDIU, 14, 19, 2), t1_i(T1_LW, 19, 11, 0), t1_i(T1_LHU, 19, 12, 0),
        MA_R(0, 4, 20, 1 << 6),			/* sll 1 */
        t1_i(T1_LW, 20, 21, 0),
        MA_R(14, 19, 22, 0x25), t1_i(T1_LW, 22, 23, 0),	/* or */
        t1_i(0x0c, 4, 24, 0xfffe), t1_i(T1_LW, 24, 25, 0),	/* andi */
        t1_i(T1_SW, 14, 4, 0x200), t1_i(T1_SH, 19, 4, 0x202), t1_i(T1_SW, 19, 4, 0x300),
        t1_addu(2, 2, 8), t1_addu(2, 2, 9), t1_addu(2, 2, 10), t1_addu(2, 2, 11),
        t1_addu(2, 2, 12), t1_addu(2, 2, 21), t1_addu(2, 2, 23), t1_addu(2, 2, 25),
        t1_addu(2, 2, 28),
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, -34), 0,
        0x1000ffff, 0,
    };
#undef MA_R
    int on = rv32rec_t1_on;

    t1_table = table;
    t1_table_n = n;
    rv32rec_t1_on = 0;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 3000;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    t1_run(src, sizeof(src) / 4, 3000);
    rv32rec_t1_on = on;
    t1_table_n = 0;
}

/* LWL and LWR pairs loaded as one word: both orders, every a % 4, the
   last fused address 0x801ffffb and the first that fails, scratchpad and
   KUSEG bases (failures, then unfused), rt read in the load delay, a load
   pending to rt or to another register, a load pending to the base (not
   fused), and a join at the second word (not fused). */
static void check_pairs(void)
{
    static const u32 table[] = { 0x80031000, 0x80031001, 0x80031002, 0x80031003,
        0x801fffe9, 0x801ffff3, 0x801ffff4, 0x1f800101, 0x00031002, 0x80031000 };
    /* The last entry is only read as the next one */
    const u32 n = sizeof(table) / sizeof(table[0]) - 1;
    enum { LWL = 0x22, LWR = 0x26 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4),
        t1_i(T1_ADDIU, 0, 6, 0x1234), t1_i(LWL, 4, 6, 3), t1_i(LWR, 4, 6, 0),
        t1_addu(2, 2, 6), t1_addu(2, 2, 6),
        t1_i(T1_LW, 16, 9, 4), t1_i(LWR, 4, 7, 4), t1_i(LWL, 4, 7, 7), 0, t1_addu(2, 2, 7),
        t1_addu(2, 2, 9),
        /* A load to the base pending: the second word sees it */
        t1_addu(10, 4, 0), t1_i(T1_LW, 16, 10, 0), t1_i(LWL, 10, 11, 3), t1_i(LWR, 10, 11, 0), 0,
        t1_addu(2, 2, 11),
        t1_i(T1_LW, 16, 8, 0), t1_i(LWL, 4, 8, 11), t1_i(LWR, 4, 8, 8), 0,
        t1_addu(2, 2, 8),
        t1_i(0x0c, 17, 19, 1), t1_i(T1_ADDIU, 0, 6, 0x55),
        t1_i(0x04, 19, 0, 2), 0, t1_i(LWL, 4, 6, 3), t1_i(LWR, 4, 6, 0), 0,
        t1_addu(2, 2, 6),
        /* The pair's load pending at a branch that reads rt */
        t1_i(LWL, 4, 12, 3), t1_i(LWR, 4, 12, 0), t1_i(0x04, 12, 12, 1), 0,
        t1_addu(2, 2, 12),
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, -39), 0,
        0x1000ffff, 0,
    };
    unsigned pairs = rv32rec_pairs;
    int on = rv32rec_t1_on;

    t1_table = table;
    t1_table_n = n;
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 5000;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    assert(rv32rec_pairs > pairs && rv32rec_t1_fails > 0);
    rv32rec_t1_on = on;
    t1_table_n = 0;
}

/* The RAM end: a pair at 0x801ffffb runs fused (both words inside the
   2 MiB), one at 0x801ffffc fails its guard once and runs unfused. */
static void pair_end(u32 a, unsigned fails)
{
    enum { LWL = 0x22, LWR = 0x26 };
    const u32 table[] = { a };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
        t1_i(LWL, 4, 6, 3), t1_i(LWR, 4, 6, 0), 0, t1_addu(2, 2, 6),
        0x1000ffff, 0,
    };
    unsigned pairs = rv32rec_pairs;
    int on = rv32rec_t1_on;

    t1_table = table;
    t1_table_n = 1;
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    assert(rv32rec_pairs > pairs && rv32rec_t1_fails == fails);
    rv32rec_t1_on = on;
    t1_table_n = 0;
}

/* A pair whose base is not in the pool, after enough dirty registers to
   fill it: reading the base takes a pool slot; its guard fails (the
   scratchpad) and the exit must store the dirty registers as they were. */
static void check_pair_dirty(void)
{
    enum { LWL = 0x22, LWR = 0x26 };
    /* Not fixed: base 20, rt 21, dirty 6, 7, 9-14 */
    const u32 src[] = {
        t1_i(T1_LUI, 0, 20, 0x1f80), t1_i(T1_ORI, 20, 20, 0x0101),
        0x08004005, 0,			/* j 0x80010014 */
        0, t1_i(T1_ADDIU, 0, 6, 6), t1_i(T1_ADDIU, 0, 7, 7), t1_i(T1_ADDIU, 0, 9, 9),
        t1_i(T1_ADDIU, 0, 10, 10), t1_i(T1_ADDIU, 0, 11, 11), t1_i(T1_ADDIU, 0, 12, 12),
        t1_i(T1_ADDIU, 0, 13, 13), t1_i(T1_ADDIU, 0, 14, 14),
        t1_i(LWL, 20, 21, 3), t1_i(LWR, 20, 21, 0), 0, t1_addu(2, 2, 21),
        t1_addu(2, 2, 6), t1_addu(2, 2, 14), 0x1000ffff, 0,
    };
    unsigned pairs = rv32rec_pairs;
    int on = rv32rec_t1_on;

    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    assert(rv32rec_pairs > pairs && rv32rec_t1_fails > 0);
    rv32rec_t1_on = on;
}

static void check_pair_end(void)
{
    pair_end(0x801ffffb, 0);
    pair_end(0x801ffffc, 1);
}

/* A store into code of the same block (a later ADDIU): the code page fails
   the guard's page tag test, and the block rebuilt without the guard stores
   through the helper and runs the new word. */
static void check_t1_smc(void)
{
    static const u32 table[] = { 0x80010000, 0x24630007 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_SW, 4, 5, 0x24), t1_i(T1_SW, 4, 0, 0x60),
        0, 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    t1_run(src, sizeof(src) / 4, 300);
    assert(psxRegs.GPR.r[3] == 7 && rv32rec_t1_fails);
    t1_table_n = 0;
    ram_addr = save;
}

/* A guard's interval spans two pages and only the second holds code (B,
   translated by the first call): the covered store into B must invalidate
   it, so the second call runs the new word. KSEG0 and KUSEG bases. */
static void t1_smc_span(u32 base)
{
    const u32 table[] = { base, 0x24630007 };
    const u32 b[] = { 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 0x03e00008, 0 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), 0x0c008400, 0,
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4), t1_i(T1_LW, 4, 8, 0),
        t1_i(T1_SW, 4, 5, 0x10), 0x0c008400, 0, 0x1000ffff, 0,
    };
    u32 save = ram_addr;
    unsigned guards = rv32rec_t1_guards;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    load_words(0x80021000, b, 5);
    load_words(0x80010000, src, sizeof(src) / 4);
    run_check(0x80010000, 0, NULL);
    prepare = NULL;
    assert(psxRegs.GPR.r[3] == 8 && rv32rec_t1_guards > guards);
    t1_table_n = 0;
    ram_addr = save;
}

static void check_t1_smc_span(void)
{
    t1_smc_span(0x80020ff8);
    t1_smc_span(0x00020ff8);
}

/* A guard load at lo and a covered store (op) at st through one base: the
   fact's last page holds B's code (0x80021008) and its first page none, so
   the store must invalidate B. A base away from B checks the RAM ends. The
   guard load waits on a pending load (a1). */
static void t1_smc_wide(u32 base, s32 lo, u32 op, s32 st, u32 v1)
{
    const u32 table[] = { base, 0x24630007 };
    const u32 b[] = { 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 0x03e00008, 0 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), 0x0c008400, 0,
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4), t1_i(T1_LW, 4, 8, lo),
        t1_i(op, 4, 5, st), 0x0c008400, 0, 0x1000ffff, 0,
    };
    u32 save = ram_addr;
    unsigned guards = rv32rec_t1_guards;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    load_words(0x80021000, b, 5);
    load_words(0x80010000, src, sizeof(src) / 4);
    run_check(0x80010000, 0, NULL);
    prepare = NULL;
    assert(psxRegs.GPR.r[3] == v1 && rv32rec_t1_guards > guards);
    t1_table_n = 0;
    ram_addr = save;
}

static void check_t1_smc_wide(void)
{
    /* Span 4084: the last page is 12-bit math from hp, not lo + span */
    t1_smc_wide(0x80020818, -0x800, T1_SW, 0x7f0, 8);
    t1_smc_wide(0x00020818, -0x800, T1_SW, 0x7f0, 8);
    /* Spans 2048 (word) and 2049 (byte: the low byte of B's word) */
    t1_smc_wide(0x80020c0c, -0x400, T1_SW, 0x3fc, 8);
    t1_smc_wide(0x80020c08, -0x400, T1_SB, 0x400, 8);
    /* RAM start and end: no code, both tags inside the table */
    t1_smc_wide(0x80000800, -0x800, T1_SW, 0x7f0, 2);
    assert(rv32rec_t1_force || !rv32rec_t1_fails);
    t1_smc_wide(0x801ff800, -0x800, T1_SW, 0x7f0, 2);
    assert(rv32rec_t1_force || !rv32rec_t1_fails);
}

/* A store fact on one page whose next page holds code (B at 0x80021008):
   the pair tag fails the guard, counted as a pair failure; the rebuilt
   block stores through the helper and B is untouched. A fact with code
   on its first page only fails as well. */
static void check_t1_pair_neighbor(void)
{
    unsigned pairs = rv32rec_t1_pair_fails;

    t1_smc_wide(0x80020400, 0, T1_SW, 0x10, 2);
    assert(rv32rec_t1_force || (rv32rec_t1_fails >= 1 && rv32rec_t1_pair_fails > pairs));
    pairs = rv32rec_t1_pair_fails;
    /* The same fact one page lower: no tag on either page, no failure */
    t1_smc_wide(0x8001f400, 0, T1_SW, 0x10, 2);
    assert(rv32rec_t1_force || (!rv32rec_t1_fails && rv32rec_t1_pair_fails == pairs));
    /* A fact from B's page into the next one (0x80021c00-0x800223f3):
       the first page's code fails the guard; not a pair failure */
    t1_smc_wide(0x80021c00, 0, T1_SW, 0x7f0, 2);
    assert(rv32rec_t1_force || (rv32rec_t1_fails >= 1 && rv32rec_t1_pair_fails == pairs));
}

/* The 1 KiB scratchpad in KUSEG: a fact ending at 0x1f800400 stays
   covered; one ending 4 bytes later fails the guard. */
static void t1_spad_end(u32 base, int fail)
{
    const u32 table[] = { base };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), 0,
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, 0xc), t1_addu(2, 8, 9), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 1;
    t1_run(src, sizeof(src) / 4, 200);
    if (!rv32rec_t1_force)
        assert(fail ? rv32rec_t1_fails >= 1 : !rv32rec_t1_fails);
    t1_table_n = 0;
}

static void check_t1_spad_end(void)
{
    t1_spad_end(0x1f8003f0, 0);
    t1_spad_end(0x1f8003f4, 1);
}

/* Isolated cache: the NOWRITE page tag fails the RAM guard's tag test and
   the rebuilt block's stores take the helper (the write is dropped);
   scratchpad stores go through. */
static void t1_prepare_iso(void)
{
    t1_prepare();
    psxRegs.CP0.n.SR |= 1u << 16;
    map_test_ram(1);
}

static void check_t1_nowrite(void)
{
    static const u32 table[] = { 0x80031000, 0x1f800100 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_ADDIU, 0, 8, 0x55), t1_i(T1_SW, 4, 8, 0), t1_i(T1_SW, 4, 8, 4),
        t1_i(T1_SW, 5, 8, 0), t1_i(T1_SW, 5, 8, 4), t1_i(T1_LW, 4, 9, 0),
        t1_i(T1_LW, 5, 10, 4), 0x1000ffff, 0,
    };
    u32 save = ram_addr;
    unsigned guards = rv32rec_t1_guards;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare_iso;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    assert(rv32rec_t1_guards > guards && rv32rec_t1_fails);
    t1_table_n = 0;
    ram_addr = save;
}

/* Two store facts (hp and pt each) and guest registers in the other pool
   slots across an I/O load's helper, RVC on and off */
static void check_t1_store_slots(void)
{
    static const u32 table[] = { 0x80031000, 0x1f800040 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 31, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LUI, 0, 20, IO_TIMER >> 16), t1_i(T1_ORI, 20, 20, IO_TIMER & 0xffff),
        t1_addu(2, 3, 6), t1_addu(7, 14, 15),
        t1_i(T1_SW, 31, 2, 0), t1_i(T1_SW, 5, 7, 0),
        t1_addu(24, 25, 22), t1_addu(23, 1, 30),
        t1_i(T1_LW, 20, 10, 0), t1_i(T1_SW, 31, 10, 4), t1_i(T1_SW, 5, 10, 4),
        t1_i(T1_LW, 31, 11, 4), t1_i(T1_LW, 5, 12, 4), t1_addu(2, 11, 12),
        0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--)
        t1_run(src, sizeof(src) / 4, 300);
    rvc_on = 1;
    t1_table_n = 0;
    ram_addr = save;
}

/* Delay slot accesses covered by a fact before the branch: a load (taken
   or not), a store, and a store in a JR slot. Good bases: three covered
   words in the loop block; then bases whose guards fail. */
static void t1_slot_cover(const u32 *bases, u32 n, int good)
{
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4),
        t1_i(T1_LW, 4, 8, 4), t1_i(0x04, 8, 0, 2), t1_i(T1_LW, 4, 9, 8),
        t1_addu(2, 2, 9),
        t1_addu(2, 2, 8), t1_i(T1_LW, 4, 10, 12), t1_i(0x05, 10, 0, 2),
        t1_i(T1_SW, 4, 2, 16), t1_addu(2, 2, 10),
        t1_i(T1_LUI, 0, 25, 0x8001), t1_i(T1_ORI, 25, 25, 18 * 4),
        t1_i(T1_LW, 4, 11, 4), 25 << 21 | 0x08, t1_i(T1_SW, 4, 11, 20),
        t1_addu(2, 2, 11), t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 21), 0,
        0x1000ffff, 0,
    };
    u32 c0 = rv32rec_t1_covered;

    t1_table = bases;
    t1_table_n = n;
    rv32rec_t1_watch = 0x80010008;
    t1_run(src, sizeof(src) / 4, 200 + 60 * n);
    assert(psxRegs.GPR.r[17] == 0);
    if (good && !rv32rec_t1_force)
        assert(rv32rec_t1_watch_covered == 3 && rv32rec_t1_covered - c0 >= 6);
    rv32rec_t1_watch = 0;
    t1_table_n = 0;
}

/* F3: a loop whose bgez skips put the first a0 access in a delay slot;
   prog picks the loop body. The JIT runs against the interpreter, and the
   block's plan has want covered words (-1: not checked). */
enum { F3_JOIN, F3_PENDING, F3_RESET, F3_MULTI };

static void t1_f3_run(int prog, const u32 *bases, u32 n, int want)
{
    /* t2 = count << 31 alternates the sign, so both ways reach each join */
    const u32 join[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, 0),
        /* loop: a guard at the bgez for the slot store, facts on at both joins */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), 17 << 16 | 10 << 11 | 31 << 6,
        t1_i(0x01, 10, 1, 2), t1_i(T1_SW, 4, 2, 0), t1_addu(2, 2, 17),
        t1_i(0x01, 10, 1, 2), t1_i(T1_SH, 4, 2, 4), t1_addu(2, 2, 4),
        t1_i(T1_LW, 4, 9, 8), t1_addu(2, 2, 9), t1_i(T1_ADDIU, 17, 17, -1),
        t1_i(0x05, 17, 0, 2 - 15), 0, 0x1000ffff, 0,
    };
    const u32 pending[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, 0),
        /* loop: a0 is loaded just before the bgez, so no guard goes there;
           s0 keeps a guard */
        17 << 16 | 10 << 11 | 31 << 6, t1_i(T1_ADDIU, 16, 16, 4), t1_i(T1_LW, 16, 12, 0),
        t1_i(T1_LW, 16, 4, -4), t1_i(0x01, 10, 1, 2), t1_i(T1_SW, 4, 2, 0),
        t1_i(T1_LW, 4, 11, 4), t1_i(T1_LW, 4, 9, 8), t1_addu(2, 2, 9), t1_addu(2, 2, 11),
        t1_addu(2, 2, 12), t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 15), 0,
        0x1000ffff, 0,
    };
    const u32 reset[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, 0),
        /* loop: the way on writes a0, so the fact ends at the join */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), 17 << 16 | 10 << 11 | 31 << 6,
        t1_i(0x01, 10, 1, 3), t1_i(T1_SW, 4, 2, 0), t1_i(T1_LW, 4, 11, 12),
        t1_i(T1_ADDIU, 4, 4, 16), t1_i(T1_LW, 4, 9, 4), t1_addu(2, 2, 9),
        t1_addu(2, 2, 11), t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 14), 0,
        0x1000ffff, 0,
    };
    const u32 multi[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, 0),
        /* loop: two branches reach the join; the second after a0 changed */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), 17 << 16 | 10 << 11 | 31 << 6,
        t1_i(0x01, 10, 1, 5), t1_i(T1_SW, 4, 2, 0), t1_i(T1_LW, 4, 11, 12),
        t1_i(T1_ADDIU, 4, 4, 16), t1_i(0x05, 11, 0, 1), 0, t1_i(T1_LW, 4, 9, 4),
        t1_addu(2, 2, 9), t1_addu(2, 2, 11), t1_i(T1_ADDIU, 17, 17, -1),
        t1_i(0x05, 17, 0, 2 - 15), 0, 0x1000ffff, 0,
    };
    const u32 *p = prog == F3_JOIN ? join : prog == F3_PENDING ? pending
        : prog == F3_RESET ? reset : multi;
    unsigned words = prog == F3_JOIN ? sizeof(join) / 4 : prog == F3_PENDING ? sizeof(pending) / 4
        : prog == F3_RESET ? sizeof(reset) / 4 : sizeof(multi) / 4;
    u32 src[24];

    memcpy(src, p, 4 * words);
    src[1] = t1_i(T1_ADDIU, 0, 17, n);
    t1_table = bases;
    t1_table_n = n;
    rv32rec_t1_watch = 0x80010000;
    t1_run(src, words, 200 + 80 * n);
    assert(psxRegs.GPR.r[17] == 0);
    if (want >= 0 && !rv32rec_t1_force)
        assert(rv32rec_t1_watch_covered == (unsigned)want);
    rv32rec_t1_watch = 0;
    t1_table_n = 0;
}

static void check_t1_f3(void)
{
    static const u32 good[] = { 0x80031000, 0x80031100, 0x80031200, 0x80031300 };
    /* The branch-word guard fails: KSEG1, past the RAM and scratchpad ends */
    static const u32 bad[] = { 0x80031000, 0xa0031200, 0x801ffff0, 0x1f8003f0, 0x80031100 };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        u32 c0 = rv32rec_t1_covered;

        /* The slot store, the slot store after the first join, the
           load after the second; each emitted covered */
        t1_f3_run(F3_JOIN, good, 4, 3);
        if (!rv32rec_t1_force)
            assert(rv32rec_t1_covered - c0 >= 3);
        t1_f3_run(F3_JOIN, bad, 5, -1);
        assert(rv32rec_t1_force || rv32rec_t1_fails >= 1);
        /* Only the s0 load before it */
        t1_f3_run(F3_PENDING, good, 4, 1);
        /* The slot store and the load on the way on; not the load
           after the join */
        t1_f3_run(F3_RESET, good, 4, 2);
        /* Two arrivals at the join, one without the fact: only the
           slot store and the load before the second branch */
        t1_f3_run(F3_MULTI, good, 4, 2);
    }
    rvc_on = 1;
    ram_addr = save;
}

/* F3 alignment: t1 = t2 << 2 has two known zero bits, the slot base a3
   none. The guard at the bgez must test a3's alignment itself (an
   unaligned scratchpad a3 would else store at psxH + 1). op is the two
   accesses' opcode; t2 < 0 does not take the branch. */
static void t1_f3_align(u32 op, u32 a3, s32 t2)
{
    const u32 table[] = { a3, (u32)t2 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 7, 0), t1_i(T1_LW, 16, 10, 4),
        t1_i(T1_LUI, 0, 8, 0x1122), t1_i(T1_ORI, 8, 8, 0x3344), 10 << 16 | 9 << 11 | 2 << 6,
        t1_i(0x01, 9, 1, 3), t1_i(op, 7, 8, 0), t1_i(op, 7, 11, 4), 0,
        0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 2;
    t1_run(src, sizeof(src) / 4, 200);
    t1_table_n = 0;
}

static void check_t1_f3_align(void)
{
    static const u32 bases[] = { 0x1f800001, 0x1f800002, 0x1f800003, 0x1f800100, 0x80031001,
        0x80031002, 0x80031000, 0x9f800201 };
    static const u32 ops[] = { T1_SW, T1_SH, T1_LW, T1_LH };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    for (unsigned k = 0; k < sizeof(ops) / sizeof(ops[0]); k++)
        for (unsigned j = 0; j < sizeof(bases) / sizeof(bases[0]); j++) {
            if (ops[k] == T1_SH || ops[k] == T1_LH ? bases[j] & 1 : bases[j] & 3)
                if ((bases[j] >> 16) != 0x1f80 && (bases[j] >> 16) != 0x9f80)
                    continue;	/* an address error in RAM */
            t1_f3_align(ops[k], bases[j], 5);
            t1_f3_align(ops[k], bases[j], -5);
        }
    ram_addr = save;
}

/* F3 and pending loads: the load just before the branch is pending at the
   branch word. dep: it is the branch operand t0 (the branch reads the old
   0, its slot the new value); else it loads an unrelated t5. a3 is RAM
   (the guard passes) or KSEG1 RAM (it fails). a0's two loads keep a
   guard in the block. */
static void t1_f3_pending(int dep, u32 a3)
{
    const u32 table[] = { 0x80031000, a3 };
    u32 rt = dep ? 8 : 13;
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 7, 4),
        t1_i(T1_LW, 4, 12, 4), t1_i(T1_LW, 4, 14, 8),
        t1_addu(8, 0, 0), t1_addu(13, 0, 0), t1_i(T1_LW, 4, rt, 0),
        t1_i(0x05, 8, 0, 3), t1_i(T1_SW, 7, 8, 0), t1_i(T1_SW, 7, 8, 4), 0,
        t1_addu(2, 13, 8), t1_addu(3, 12, 14), 0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 2;
    t1_run(src, sizeof(src) / 4, 200);
    t1_table_n = 0;
}

static void check_t1_f3_pending(void)
{
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--)
        for (int dep = 0; dep < 2; dep++) {
            t1_f3_pending(dep, 0x80031200);
            t1_f3_pending(dep, 0xa0031200);
        }
    rvc_on = 1;
    ram_addr = save;
}

/* F3 and a link: bgezal writes ra before its slot reads through ra, so
   no guard of the old ra goes at the branch word. The old ra points to
   RAM data, the new one to the code after the slot. t2 < 0 does not
   take the branch (the link is written either way). */
static void t1_f3_link(s32 t2)
{
    const u32 table[] = { 0x80031000, (u32)t2 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 31, 0), t1_i(T1_LW, 16, 10, 4),
        t1_i(T1_LW, 31, 12, 8), t1_i(T1_LW, 31, 13, 12),
        10 << 16 | 9 << 11 | 2 << 6, t1_i(0x01, 9, 0x11, 3), t1_i(T1_LW, 31, 11, 0),
        t1_i(T1_LW, 31, 14, 4), 0, t1_addu(2, 11, 14), t1_addu(3, 12, 13),
        0x1000ffff, 0,
    };

    t1_table = table;
    t1_table_n = 2;
    t1_run(src, sizeof(src) / 4, 200);
    t1_table_n = 0;
}

static void check_t1_f3_link(void)
{
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_f3_link(5);
    t1_f3_link(-5);
    ram_addr = save;
}

/* F3 boundaries. The join loop of t1_f3_run(): a guard at the first
   bgez for its slot store, a0's pointer kept at both joins (J1, J2).
   evict: on the way on from the first branch, ten other registers pass
   through the pool; the pointer is evicted last, so it stays. load: the
   first branch goes to J2 (a recorded arrival with the pointer); the
   second branch's slot is a load, its arrival at J2 is not recorded, and
   J2 reads the loaded register in its load delay. Gives the pointers
   kept at joins and the joins that wanted one and kept none. */
enum { F3B_PLAIN, F3B_EVICT, F3B_LOAD };

static void t1_prepare_cop2(void);

static void t1_f3_bound(int form, const u32 *bases, u32 n, unsigned *kept, unsigned *lost)
{
    u32 src[32], k = 0, loop, b1, j1, b2, j2;
    unsigned kept0 = rv32rec_t1_join_kept, lost0 = rv32rec_t1_join_lost;

    src[k++] = t1_i(T1_LUI, 0, 16, 0x8003);
    src[k++] = t1_i(T1_ADDIU, 0, 17, n);
    loop = k;
    src[k++] = t1_i(T1_LW, 16, 4, 0);
    src[k++] = t1_i(T1_ADDIU, 16, 16, 4);
    src[k++] = 17 << 16 | 10 << 11 | 31 << 6;      /* sll t2, s1, 31 */
    b1 = k++;
    src[k++] = t1_i(T1_SW, 4, 2, 0);
    src[k++] = t1_addu(2, 2, 17);
    if (form == F3B_EVICT)
    {
        static const u8 regs[] = { 11, 12, 13, 14, 15, 18, 19, 20, 21, 22 };
        for (unsigned r = 0; r < sizeof(regs); r += 2)
            src[k++] = t1_addu(regs[r], regs[r], regs[r + 1]);
    }
    j1 = b2 = k++;
    src[k++] = form == F3B_LOAD ? t1_i(T1_LW, 4, 13, 4) : t1_i(T1_SH, 4, 2, 4);
    src[k++] = t1_addu(2, 2, 4);
    j2 = k;
    src[k++] = t1_addu(2, 2, 13);                  /* t5: in the load delay */
    src[k++] = t1_i(T1_LW, 4, 9, 8);
    src[k++] = t1_addu(2, 2, 9);
    src[k++] = t1_i(T1_ADDIU, 17, 17, -1);
    src[k] = t1_i(0x05, 17, 0, loop - (k + 1));
    k++;
    src[k++] = 0;
    src[k++] = 0x1000ffff;
    src[k++] = 0;
    src[b1] = t1_i(0x01, 10, 1, (form == F3B_LOAD ? j2 : j1) - (b1 + 1));
    src[b2] = t1_i(0x01, 10, 1, j2 - (b2 + 1));    /* bgez t2, J2 */
    t1_table = bases;
    t1_table_n = n;
    t1_run(src, k, 300 + 100 * n);
    assert(psxRegs.GPR.r[17] == 0);
    t1_table_n = 0;
    *kept = rv32rec_t1_join_kept - kept0;
    *lost = rv32rec_t1_join_lost - lost0;
}

/* Scratchpad first: a called block is translated while its a0 is in the
   scratchpad, so its guard (a0), plain load (a1) and plain store (a2)
   test the scratchpad first; later calls pass KSEG0 RAM, KUSEG RAM, the
   KSEG0 scratchpad and a span past the scratchpad's end through the same
   code. check_spad() runs with the hint as well. */
static void check_t1_spad_first(void)
{
    static const u32 bases[] = { 0x1f800100, 0x80031000, 0x00031100, 0x9f800200,
        0x1f8003a0, 0x80031040, 0x1f8003f8, 0x1f800200, 0x80031080 };
    const u32 n = sizeof(bases) / sizeof(bases[0]);
    const u32 sub = 0x80010000 + 4 * 11;
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), 3u << 26 | (sub >> 2 & 0x3ffffff), 0,
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 8), 0,
        0x1000ffff, 0,
        /* sub: */
        t1_i(T1_LW, 4, 8, 4), t1_i(T1_LW, 4, 9, 8), t1_i(T1_SW, 4, 9, 12), t1_i(T1_LBU, 4, 10, 6),
        t1_i(T1_ADDIU, 4, 5, 0x20), t1_i(T1_LW, 5, 11, 0), t1_i(T1_ADDIU, 4, 6, 0x40),
        t1_i(T1_SW, 6, 8, 0), t1_addu(2, 2, 8), t1_addu(2, 2, 10), t1_addu(2, 2, 11),
        31 << 21 | 8, 0,
    };
    unsigned first = rv32rec_spad_first;

    spad_first_on = 1;
    t1_table = bases;
    t1_table_n = n;
    t1_run(src, sizeof(src) / 4, 3000);
    assert(psxRegs.GPR.r[17] == 0);
    assert(rv32rec_t1_force || rv32rec_spad_first - first >= 3);
    t1_table_n = 0;
    check_spad();
    spad_first_on = 0;
}

/* JR/JALR block lookup in the shared routine: a loop calls a routine
   through a table of its addresses in KSEG0, KUSEG, KSEG1 and RAM
   mirrors (2 and 6 MiB). JALR without code cache ways goes to the lookup at every call:
   KSEG0 finds the block once it exists, the others leave to the
   dispatcher (their blocks' pc differs) and the result matches the
   interpreter. Also JR ra back, which with ways uses the lookup at a way
   miss. */
static void check_jlook(void)
{
    static const u32 targets[] = { 0x80012000, 0x80012000, 0x00012000, 0x80012000,
        0xa0012000, 0x80212000, 0x80012000, 0x80012000, 0x00012000, 0x80012000,
        0x00612000, 0x00612000, 0x80612000, 0xa0012000, 0xa0012000, 0x00012000 };
    const u32 n = sizeof(targets) / sizeof(targets[0]);
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: lw t0, 0(s0); addiu s0, 4; jalr t0; nop */
        t1_i(T1_LW, 16, 8, 0), t1_i(T1_ADDIU, 16, 16, 4), 8u << 21 | 31u << 11 | 9, 0,
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 8), 0,
        0x1000ffff, 0,
    };
    /* addiu v0, v0, 1; jr ra; nop */
    const u32 sub[] = { t1_i(T1_ADDIU, 2, 2, 1), 0x03e00008, 0 };
    unsigned calls = contract_calls[RV32_CALL_JLOOK];

    jlook_hits = jlook_misses = 0;
    load_words(0x80012000, sub, 3);
    t1_table = targets;
    t1_table_n = n;
    t1_data();
    stop_cycle = 4000;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    t1_table_n = 0;
    assert(psxRegs.GPR.r[2] == n && psxRegs.GPR.r[17] == 0);
    assert(rec.env.jlook && rec.env.jlook - rec.env.shared < rec.env.shared_size);
    assert(contract_calls[RV32_CALL_JLOOK] > calls && jlook_hits && jlook_misses);
}

/* MFC2 and CFC2 extend a block across its page edge. After the
   first store, the next block applies the landing load. */
static u32 sr_steps, sr_entries, sr_check;

static void prepare_step_ready(void)
{
    psxRegs.GPR.r[4] = 0x80020000;              /* a0: the stores */
    psxRegs.GPR.r[17] = 6;                      /* s1: passes */
    psxRegs.GPR.r[15] = 0xa48c0002;             /* t7: sh t4, 2(a0) */
    psxRegs.GPR.r[24] = 0x8001100c;             /* t8: the extended word */
    for (unsigned r = 9; r < 12; r++)
        psxRegs.CP2D.r[r] = 0x1230 + 0x1111 * r;
    if (sr_check)
        psxRegs.biosBranchCheck = sr_check;
    psxInt.ApplyConfig();
}

static void step_ready_count(void)
{
    rec.stats.steps = rec.stats.step_int = rec.stats.ready_entries = 0;
}

static void step_ready_run(int mfc2s, int smc, u32 stop)
{
    u32 src[24], k = 0;

    src[k++] = t1_i(T1_ADDIU, 17, 17, -1);     /* 80010ff0 */
    src[k++] = t1_i(T1_ADDIU, 2, 2, 1);
    src[k++] = 0;
    src[k++] = 0;
    if (mfc2s < 0)                             /* cfc2 t4, flag; mfc2 t5, ir2; cfc2 t6, r29 */
        for (int m = 0; m < 3; m++)
            src[k++] = m == 0 ? 0x484cf800 : m == 1 ? 0x480d5000 : 0x484ee800;
    for (int m = 0; m < mfc2s; m++)            /* 80011000: mfc2 t4.. */
        src[k++] = 0x48000000 | (12 + m % 3) << 16 | (9 + m % 3) << 11;
    src[k++] = t1_i(0x29, 4, 12, 0);           /* sh t4, 0(a0) */
    src[k++] = t1_i(0x29, 4, 13, 6);           /* sh t5, 6(a0) */
    src[k++] = t1_i(0x29, 4, 14, 12);          /* sh t6, 12(a0) */
    src[k++] = smc ? t1_i(T1_SW, 24, 15, 0) : 0;   /* sw t7, 0(t8) */
    src[k++] = t1_addu(3, 3, 14);              /* addu v1, t6 */
    src[k] = t1_i(0x05, 17, 0, 0 - (int)(k + 1));  /* bne s1, zero, 80010ff0 */
    k++;
    src[k++] = 0;
    src[k++] = 0x1000ffff;
    src[k++] = 0;
    load_words(0x80010ff0, src, k);
    initial_sr = 0x40000000;
    prepare = prepare_step_ready;
    stop_cycle = stop;
    run_check(0x80010ff0, ~0u, step_ready_count);
    prepare = NULL;
    initial_sr = 0;
    sr_steps = rec.stats.steps + rec.stats.step_int;
    sr_entries = rec.stats.ready_entries;
}

static u32 ready_rom_fetch(psxRegisters *regs, const uintptr_t *luts, u32 pc)
{
    assert(pc == 0xbfc00000);
    return SW(8, 0, 4);
}

/* The landing slot changes once at entry, including when the first
   instruction runs in the interpreter or as an HLE request. */
static void check_step_ready_selectors(void)
{
    static const u32 pcs[] = {0xbfc00000, 0x80010000, 0x80010008, 0x80010000, 0x80010000};

    load_words(0x80010000, (const u32[]){SW(8, 0, 4), 0, 0xec000001, 0, 0}, 5);
    for (unsigned k = 0; k < sizeof(pcs) / sizeof(pcs[0]); k++) {
        psxRegisters ref;

        if (k == 4 && !lazy_on)
            continue;
        program_pc = pcs[k];
        dma_irq_test = stop_after_dma_write = 1;
        stop_cycle = 100;
        test_hle = k == 2 ? hd_hle_op : NULL;
        hd_stop = 1;
        for (int gen = 0; gen < 2; gen++) {
            setup_program();
            if (!k)
                psxRegs.ptrs.intFetch = ready_rom_fetch;
            Config.HLE = k == 2;
            psxRegs.GPR.r[8] = 0x11;
            psxRegs.dloadSel = 0;
            psxRegs.dloadReg[0] = 8;
            psxRegs.dloadVal[0] = 0x1234;
            if (!gen) {
                psxInt.Execute(&psxRegs);
                ref = psxRegs;
            } else {
                jit_setup();
                rec.stats.ready_entries = 0;
                if (k == 4) {
                    u8 *body = block_at(&psxRegs);

                    assert(body && !block_first(body));
                }
                publish_left = k >= 3;
                psxRec.Execute(&psxRegs);
                assert(psxRegs.stop && psxRegs.pc == ref.pc && psxRegs.cycle == ref.cycle);
                assert(psxRegs.subCycle == ref.subCycle);
                assert(!memcmp(&psxRegs.GPR, &ref.GPR, sizeof(ref.GPR)));
                assert(psxRegs.dloadSel == ref.dloadSel);
                assert(!memcmp(psxRegs.dloadReg, ref.dloadReg, sizeof(ref.dloadReg)));
                assert(!memcmp(psxRegs.dloadVal, ref.dloadVal, sizeof(ref.dloadVal)));
                assert(rec.stats.ready_entries == (k == 1 || k == 4));
                assert(!!rec.stats.bare == (k == 4));
                assert(publish_failed == (k >= 3));
                publish_left = publish_failed = 0;
                jit_free();
            }
            psxInt.Shutdown();
        }
    }
    dma_irq_test = stop_after_dma_write = hd_stop = 0;
    test_hle = NULL;
}

static void check_step_ready(void)
{
    check_step_ready_selectors();
    /* Three MFC2: a ready entry in each pass, with no step. */
    step_ready_run(3, 0, 4000);
    assert(psxRegs.GPR.r[17] == 0 && !sr_steps && sr_entries == 6);
    /* The extended word rewritten each pass: still no step, and the
       stores follow the new word (the run matches the interpreter) */
    step_ready_run(3, 1, 4000);
    assert(psxRegs.GPR.r[17] == 0 && !sr_steps && sr_entries == 6);
    /* CFC2 extends the input as MFC2 does */
    step_ready_run(-1, 0, 4000);
    assert(psxRegs.GPR.r[17] == 0 && !sr_steps && sr_entries == 6);
    /* The HLE vsync check at the landing pc: steps there */
    sr_check = 0x80011010;
    step_ready_run(3, 0, 4000);
    sr_check = 0;
    assert(sr_steps && !sr_entries);
    /* Eight MFC2: the input stops at SPILL_MAX inside the run, which the
       next block starts (the result matches the interpreter) */
    step_ready_run(8, 0, 4000);
    assert(psxRegs.GPR.r[17] == 0);
    /* Frame ends over the loop */
    for (u32 stop = 8; stop < 160; stop += 3)
        step_ready_run(3, stop % 2, stop);
    /* The same loop in an HLE callback (run_units()) */
    {
        static u32 code[0x1000 / 4 + 16];
        u32 k = 0x1000 / 4 - 6;

        memset(code, 0, sizeof(code));
        code[k++] = t1_i(T1_LUI, 0, 4, 0x8002);        /* 80030fe8: a0 */
        code[k++] = t1_i(T1_ADDIU, 0, 17, 4);          /* s1 */
        code[k++] = t1_i(T1_ADDIU, 17, 17, -1);        /* 80030ff0: loop */
        code[k++] = t1_i(T1_ADDIU, 2, 2, 1);
        code[k++] = 0;
        code[k++] = 0;
        for (int m = 0; m < 3; m++)
            code[k++] = 0x48000000 | (12 + m) << 16 | (9 + m) << 11;
        code[k++] = t1_i(0x29, 4, 12, 0);
        code[k++] = t1_i(0x29, 4, 13, 6);
        code[k++] = t1_i(0x29, 4, 14, 12);
        code[k++] = t1_addu(3, 3, 14);
        code[k] = t1_i(0x05, 17, 0, (int)(0x1000 / 4 - 4) - (int)(k + 1));
        k++;
        code[k++] = 0;
        code[k++] = 0x03e00008;                        /* jr ra */
        code[k++] = 0;
        initial_sr = 0x40000000;
        prepare = prepare_cb;
        test_hle = cb_hle_op;
        cb_check((const u32[]){0x80030fe8}, 1, code, k);
        prepare = NULL;
        test_hle = NULL;
        initial_sr = 0;
        assert(rec.stats.ready_entries && !(rec.stats.steps + rec.stats.step_int));
    }
}

/* Load values in the address prediction (sp_predict(), env.peek_ram and
   peek_spad). A called block is translated while a0 points to a record
   holding a scratchpad pointer (word 1), a word whose ANDI is an index
   (word 2; its high bits leave the scratchpad) and a RAM pointer (word
   3, KSEG1 in the first record): its loads through the loaded pointer
   (t1) and through scratchpad + ANDI'd index (t4, the store, t6 after
   XORI) test the scratchpad first. Not from a load's value: the load in
   its delay slot (t7, old t0), a load after a delay slot that wrote the
   loaded register (t9), and RAM images through the loaded RAM pointer
   and values from it by ADDIU, ANDI and ADDU (s3 and fp, which T1 may
   guard, s5, s7, s4). Later records hold RAM pointers (KSEG0, KUSEG,
   the RAM end, mirrors) and other scratchpad segments and offsets,
   which the block's prediction (from the first record) gets wrong: the
   result still matches the interpreter. T1 off and on, peek on and off. */
extern unsigned rv32rec_sp_peeks;
extern int rv32rec_sp_peek(const struct rv32rec_env *env, u32 op, u32 a, u32 *v);
#define PEEK_REC	0x32000

static void peek_data(void)
{
    static const u32 ptrs[] = { 0x1f800100, 0x80031000, 0x1f8003f8, 0x00031100,
        0x9f800200, 0x801ffff8, 0xbf800300, 0x1f800100, 0x80031040 };
    static const u32 rams[] = { 0xa0031000, 0x80031000, 0x00031100, 0x80231000,
        0xa0031000, 0x00631000, 0x80031000, 0xa0031000, 0x80031000 };
    static const u8 idx[] = { 0x40, 0x80, 0xfc, 0x00, 0x13, 0xff, 0x7c, 0x40, 0x20 };

    for (unsigned k = 0; k < sizeof(ptrs) / sizeof(ptrs[0]); k++) {
        *(u32 *)(ram + PEEK_REC + 16 * k) = 0;
        *(u32 *)(ram + PEEK_REC + 16 * k + 4) = ptrs[k];
        *(u32 *)(ram + PEEK_REC + 16 * k + 8) = 0x7fff0000 | idx[k];
        *(u32 *)(ram + PEEK_REC + 16 * k + 12) = rams[k];
        *(u32 *)(ram + 0x30000 + 4 * k) = 0x80000000 + PEEK_REC + 16 * k;
    }
}

/* Scratchpad first sites and RAM image sites of one run */
static void peek_run(int t1, int peek, unsigned *spad, unsigned *img)
{
    const u32 sub = 0x80010000 + 4 * 11;
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, 9),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), 3u << 26 | (sub >> 2 & 0x3ffffff), 0,
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 8), 0,
        0x1000ffff, 0,
        /* sub: lw t0, 4(a0); lw t7, 0(t0) (old t0); lw t2, 8(a0);
           lw t1, 4(t0); andi t2, 0xfc; lui t3, 0x1f80; addu t3, t2;
           lw t4, 0x100(t3); sw t1, 0(t3); xori t5, t2, 0x100;
           addu t5, t3; lhu t6, -0x80(t5) */
        t1_i(T1_LW, 4, 8, 4), t1_i(T1_LW, 8, 15, 0), t1_i(T1_LW, 4, 10, 8),
        t1_i(T1_LW, 8, 9, 4), t1_i(0x0c, 10, 10, 0xfc), t1_i(T1_LUI, 0, 11, 0x1f80),
        t1_addu(11, 11, 10), t1_i(T1_LW, 11, 12, 0x100), t1_i(T1_SW, 11, 9, 0),
        t1_i(0x0e, 10, 13, 0x100), t1_addu(13, 13, 11), t1_i(T1_LHU, 13, 14, -0x80),
        /* lw t8, 4(a0); addiu t8, a0, 0x40 (its delay slot); lw t9, 0x100(t8);
           lw s2, 12(a0); nop; lw s3, 0(s2); lw fp, 8(s2); addiu s4, s2, 0x10;
           lw s5, 0(s4); andi s6, s2, 0x1ff0; lw s7, 0(s6); addu s4, zero, s2;
           lw s4, 4(s4) */
        t1_i(T1_LW, 4, 24, 4), t1_i(T1_ADDIU, 4, 24, 0x40), t1_i(T1_LW, 24, 25, 0x100),
        t1_i(T1_LW, 4, 18, 12), 0, t1_i(T1_LW, 18, 19, 0), t1_i(T1_LW, 18, 30, 8),
        t1_i(T1_ADDIU, 18, 20, 0x10), t1_i(T1_LW, 20, 21, 0), t1_i(0x0c, 18, 22, 0x1ff0),
        t1_i(T1_LW, 22, 23, 0), t1_addu(20, 0, 18), t1_i(T1_LW, 20, 20, 4),
        t1_addu(2, 2, 9), t1_addu(2, 2, 12), t1_addu(2, 2, 14), t1_addu(2, 2, 15),
        t1_addu(2, 2, 25), t1_addu(2, 2, 19), t1_addu(2, 2, 21), t1_addu(2, 2, 23),
        t1_addu(2, 2, 20), t1_addu(2, 2, 30),
        31 << 21 | 8, 0,
    };
    unsigned first = rv32rec_spad_first, peeks = rv32rec_sp_peeks;
    unsigned imgs = rv32rec_img_guards + rv32rec_img_loads + rv32rec_img_stores;
    int saved = peek_on;

    spad_first_on = 1;
    peek_on = peek;
    rv32rec_t1_on = t1;
    t1_table_n = 0;
    t1_data();
    peek_data();
    prepare = t1_prepare;
    stop_cycle = 3000;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    assert(psxRegs.GPR.r[17] == 0);
    assert(peek ? rv32rec_sp_peeks - peeks >= 4 : rv32rec_sp_peeks == peeks);
    spad_first_on = 0;
    peek_on = saved;
    *spad = rv32rec_spad_first - first;
    *img = rv32rec_img_guards + rv32rec_img_loads + rv32rec_img_stores - imgs;
}

static void check_sp_peek(void)
{
    struct rv32rec_env env = { 0 };
    u32 v;

    for (int t1 = 0; t1 < 2; t1++) {
        unsigned off, on, img_off, img_on;

        peek_run(t1, 0, &off, &img_off);
        peek_run(t1, 1, &on, &img_on);
        /* t1, t4, the store and t6: four sites without T1; with T1 its
           guards take some of them. No RAM image from loaded values. */
        assert(rv32rec_t1_force || (!off && (t1 ? on >= 3 : on == 4)));
        assert(img_on == img_off);
    }
    /* Bounds: RAM and its mirrors, the scratchpad in three segments, never
       I/O, KSEG2 or unaligned; sign and zero extension */
    env.peek_ram = (uintptr_t)ram;
    env.peek_spad = (uintptr_t)hw_regs;
    memcpy(ram + 0x1ffffc, "\x81\x82\x83\x84", 4);
    memcpy(hw_regs + 0x3fc, "\xf1\xf2\xf3\xf4", 4);
    assert(rv32rec_sp_peek(&env, T1_LW, 0x801ffffc, &v) && v == 0x84838281);
    assert(rv32rec_sp_peek(&env, T1_LW, 0x007ffffc, &v) && v == 0x84838281);
    assert(rv32rec_sp_peek(&env, T1_LH, 0xa01ffffe, &v) && v == 0xffff8483);
    assert(rv32rec_sp_peek(&env, T1_LHU, 0x801ffffe, &v) && v == 0x8483);
    assert(rv32rec_sp_peek(&env, T1_LB, 0x801fffff, &v) && v == 0xffffff84);
    assert(rv32rec_sp_peek(&env, T1_LBU, 0x801fffff, &v) && v == 0x84);
    assert(rv32rec_sp_peek(&env, T1_LW, 0x1f8003fc, &v) && v == 0xf4f3f2f1);
    assert(rv32rec_sp_peek(&env, T1_LW, 0x9f8003fc, &v) && v == 0xf4f3f2f1);
    assert(rv32rec_sp_peek(&env, T1_LBU, 0xbf8003ff, &v) && v == 0xf4);
    v = 0x5a5a5a5a;
    assert(!rv32rec_sp_peek(&env, T1_LW, 0x80800000, &v));
    assert(!rv32rec_sp_peek(&env, T1_LW, 0x1f800400, &v));
    assert(!rv32rec_sp_peek(&env, T1_LW, IO_TIMER, &v));
    assert(!rv32rec_sp_peek(&env, T1_LW, 0xc0000000, &v));
    assert(!rv32rec_sp_peek(&env, T1_LW, 0x60000000, &v));
    assert(!rv32rec_sp_peek(&env, T1_LW, 0x801ffffe, &v));
    assert(!rv32rec_sp_peek(&env, T1_LH, 0x1f8003ff, &v));
    assert(v == 0x5a5a5a5a);
    env.peek_spad = 0;
    assert(!rv32rec_sp_peek(&env, T1_LW, 0x1f800000, &v));
    env.peek_ram = 0;
    assert(!rv32rec_sp_peek(&env, T1_LW, 0x80000000, &v));
}

/* RAM images other than the first 2 MiB of KSEG0. A routine at
   RAM_IMG_SUB runs once per table entry with a0 = the entry; its block is
   built at the first entry, whose a0 gives the prediction (env->gpr). */
#define RAM_IMG_SUB	0x80010100
#define RAM_IMG_SEED	0x22040
enum { T1_LWC2 = 0x32, T1_SWC2 = 0x3a, T1_SWL = 0x2a, T1_SWR = 0x2e };
/* LUT reads and predicted guard misses (tail entries) of the last run */
static unsigned ram_img_luts, ram_img_tails;
static unsigned ram_img_guards, ram_img_loads, ram_img_stores;
static void (*ram_img_before)(void);

static void ram_img_count(void)
{
    if (ram_img_before)
        ram_img_before();
    lut_reads = wlut_reads = 0;
    gpr_reg_loads[0] = 0;
    ram_img_guards = rv32rec_img_guards;
    ram_img_loads = rv32rec_img_loads;
    ram_img_stores = rv32rec_img_stores;
}

/* Predicted image sites emitted in the last run */
static unsigned ram_img_sites(void)
{
    return rv32rec_img_guards - ram_img_guards + rv32rec_img_loads - ram_img_loads
        + rv32rec_img_stores - ram_img_stores;
}

static void ram_img_seed(void)
{
    *(u32 *)(ram + RAM_IMG_SEED - 4) = 0x0badf00d;
    *(u32 *)(ram + RAM_IMG_SEED) = 0x11223344;
    *(u32 *)(ram + RAM_IMG_SEED + 4) = 0xa5a5a5a5;
    *(u32 *)(ram + RAM_IMG_SEED + 8) = 0x5a5a5a5a;
    *(u32 *)(ram) = 0x7e57a000;
    *(u32 *)(ram + 0x1ffffc) = 0x7e57affc;
}

/* Runs body (n words, ending in jr ra; nop) once per entry of bases.
   T1 on and off. Returns the LUT reads of the translated run. */
static unsigned ram_img_run(const u32 *bases, unsigned n, const u32 *body, unsigned words,
    int t1, u32 stop)
{
    u32 src[64 + 32] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), 3u << 26 | (RAM_IMG_SUB >> 2 & 0x3ffffff), 0,
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 2 - 8), 0,
        0x1000ffff, 0,
    };
    u32 save = ram_addr;

    assert(words <= 32);
    memcpy(src + 64, body, 4 * words);
    ram_addr = 0x60000000;
    spad_first_on = 1;
    t1_table = bases;
    t1_table_n = n;
    rv32rec_t1_on = t1;
    t1_data();
    ram_img_seed();
    stop_cycle = stop;
    rv32rec_t1_fails = 0;
    load_words(0x80010000, src, 64 + words);
    if (!prepare)
        prepare = t1_prepare;
    run_check(0x80010000, ~0u, ram_img_count);
    if (prepare == t1_prepare)
        prepare = NULL;
    assert(exception_calls || psxRegs.GPR.r[17] == 0);
    ram_img_luts = lut_reads + wlut_reads;
    ram_img_tails = gpr_reg_loads[0];
    t1_table_n = 0;
    spad_first_on = 0;
    ram_addr = save;
    return ram_img_luts;
}

/* A predicted image runs inline: sites emitted and no LUT reads */
static void ram_img_hit(void)
{
    if (rv32rec_t1_force)
        return;
    assert(ram_img_sites() > 0);
    assert(ram_img_luts == 0);
}

/* Two accesses of one fact (a load at +0, a store at +4) and a lone load
   through a1 (no fact), at image + RAM_IMG_SEED; then other addresses */
static void check_ram_images(void)
{
    static const u32 segs[] = { 0, 0x80000000, 0xa0000000 };
    static const u32 other[] = { 0x40000000 + RAM_IMG_SEED, 0x80800000 + RAM_IMG_SEED, 0x1f801074 };
    const u32 ram_img_pair_body[] = {
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_LUI, 0, 9, 0x89ab), t1_i(T1_ORI, 9, 9, 0xcdef),
        t1_i(T1_SW, 4, 9, 4), t1_i(T1_ADDIU, 4, 5, 8), t1_i(T1_LW, 5, 10, 0),
        t1_addu(2, 2, 8), t1_addu(2, 2, 10), 31 << 21 | 8, 0,
    };
    const unsigned w = sizeof(ram_img_pair_body) / 4;

    for (int t1 = 0; t1 < 2; t1++) {
        for (unsigned s = 0; s < 3; s++)
            for (u32 m = 0; m < 0x800000; m += 0x200000) {
                u32 base = segs[s] + m + RAM_IMG_SEED;

                ram_img_run(&base, 1, ram_img_pair_body, w, t1, 200);
                assert(*(u32 *)(ram + RAM_IMG_SEED + 4) == 0x89abcdef);
                assert(*(u32 *)(ram + RAM_IMG_SEED + 8) == 0x5a5a5a5a);
                assert(*(u32 *)(ram + RAM_IMG_SEED - 4) == 0x0badf00d);
                assert(psxRegs.GPR.r[8] == 0x11223344 && psxRegs.GPR.r[10] == 0x5a5a5a5a);
                if (base >> 21 != 0x400)
                    ram_img_hit();
            }
        for (unsigned k = 0; k < 3; k++) {
            if (other[k] == 0x1f801074)
                psxHu16ref(0x1074) = SWAP16(0x55);
            ram_img_run(&other[k], 1, ram_img_pair_body, w, t1, 200);
            assert(ram_img_sites() == 0);
        }
        /* Built for a mirror, then run with the other addresses */
        for (unsigned k = 0; k < 3; k++) {
            const u32 seq[] = { 0x80600000 + RAM_IMG_SEED, other[k], 0x80600000 + RAM_IMG_SEED };

            if (other[k] == 0x1f801074)
                psxHu16ref(0x1074) = SWAP16(0x55);
            ram_img_run(seq, 3, ram_img_pair_body, w, t1, 400);
            assert(rv32rec_t1_force || ram_img_sites() > 0);
        }
    }
}

/* Spans at the image ends, across the seam of two images, and an EA that
   wraps to 0 */
static void ram_img_bound_op(u32 v, s16 lo, s16 hi, int fit, int store, u32 ld, u32 st)
{
    const u32 body[] = {
        t1_i(ld, 4, 8, lo), store ? t1_i(st, 4, 8, hi) : t1_i(ld, 4, 9, hi),
        t1_addu(2, 8, 9), 31 << 21 | 8, 0,
    };

    for (int t1 = 0; t1 < 2; t1++) {
        ram_img_run(&v, 1, body, sizeof(body) / 4, t1, 200);
        if (fit && t1) {
            ram_img_hit();
            assert(rv32rec_t1_force || (!rv32rec_t1_fails && !ram_img_tails));
        }
    }
}

static void ram_img_bound(u32 v, s16 lo, s16 hi, int fit, int store)
{
    ram_img_bound_op(v, lo, hi, fit, store, T1_LW, T1_SW);
}

static void check_ram_img_image_boundary(void)
{
    static const u32 seam[] = { 0x80600000, 0x805ffffc };

    for (int st = 0; st < 2; st++) {
        ram_img_bound(0x807ffff8, 0, 4, 1, st);
        ram_img_bound(0x80600008, -8, -4, 1, st);
        ram_img_bound(0x805ffffc, 0, 4, 0, st);
        ram_img_bound(0x807ffffc, 0, 4, 0, st);
        ram_img_bound(0x80600004, -8, -4, 0, st);
        ram_img_bound(0x00600004, -8, -4, 0, st);
        ram_img_bound(0xfffffffc, 0, 4, 0, st);
        /* The widest displacements, clean pages */
        ram_img_bound(0x80622800, -2048, -2044, 1, st);
        /* Bytes: the end exactly, then one past it (no alignment test) */
        ram_img_bound_op(0x807ffffe, 0, 1, 1, st, T1_LB, T1_SB);
        ram_img_bound_op(0x807fffff, 0, 1, 0, st, T1_LB, T1_SB);
        ram_img_bound_op(0x00600000, -1, 0, 0, st, T1_LB, T1_SB);
    }
    /* Predicted 0x80600000, then a first EA of 0x805ffffc */
    for (int t1 = 0; t1 < 2; t1++) {
        const u32 body[] = {
            t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 4, 9, 4), t1_addu(2, 2, 8), t1_addu(2, 2, 9),
            31 << 21 | 8, 0,
        };

        /* The span crosses the seam: the guard refuses it as before */
        ram_img_run(seam, 2, body, sizeof(body) / 4, t1, 300);
    }
    /* Predicted by v + lo = 0x80600000, then v = 0x80600004 (v + lo in
       the image before) and v = 0x807ffff8 + 8 (v + hi past the end) */
    for (int t1 = 0; t1 < 2; t1++) {
        static const u32 lo_seq[] = { 0x80600008, 0x80600004, 0x80800000, 0x80600008 };
        const u32 body[] = {
            t1_i(T1_LW, 4, 8, -8), t1_i(T1_LW, 4, 9, -4), t1_addu(2, 2, 8), t1_addu(2, 2, 9),
            31 << 21 | 8, 0,
        };

        ram_img_run(lo_seq, 4, body, sizeof(body) / 4, t1, 400);
        assert(rv32rec_t1_force || ram_img_sites() > 0);
    }
}

/* Stores through a mirror into translated code (page 0x21) and next to
   tagged pages */
static void ram_img_code(u32 v, s16 ld, s16 st, int lone)
{
    /* jal code; nop; the accesses; jal code; nop; jr */
    const u32 code = 0x80021000;
    const u32 body[] = {
        t1_i(T1_ADDIU, 31, 20, 0), 3u << 26 | (code >> 2 & 0x3ffffff), 0,
        t1_i(T1_LUI, 0, 9, 0x2463), t1_i(T1_ORI, 9, 9, 7),
        lone ? 0 : t1_i(T1_LW, 4, 8, ld), t1_i(T1_SW, 4, 9, st),
        3u << 26 | (code >> 2 & 0x3ffffff), 0, 20 << 21 | 8, 0,
    };
    const u32 callee[] = { 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 31 << 21 | 8, 0 };

    for (int t1 = 0; t1 < 2; t1++) {
        load_words(code, callee, 5);
        ram_img_run(&v, 1, body, sizeof(body) / 4, t1, 400);
        assert(psxRegs.GPR.r[3] == 8);
    }
}

static void check_ram_img_page_code_alias(void)
{
    ram_img_code(0x80620ff8, 0, 0x10, 0);
    ram_img_code(0x80620ff8, 0, 0x10, 1);
    ram_img_code(0x80621808, 0x7f8, -0x800, 0);
    ram_img_code(0x00621008, 0, 0, 1);
    /* Page 0 tagged (a block at 0x80000100), page 511 clear */
    {
        const u32 page0[] = { t1_i(T1_ADDIU, 3, 3, 2), 31 << 21 | 8, 0 };
        const u32 body[] = {
            t1_i(T1_ADDIU, 31, 20, 0), 3u << 26 | (0x80000100 >> 2 & 0x3ffffff), 0,
            t1_i(T1_LW, 4, 8, 0), 0, t1_i(T1_SW, 4, 8, 4), t1_i(T1_LW, 4, 9, 4),
            20 << 21 | 8, 0,
        };
        u32 v = 0x807ffff8;

        for (int t1 = 0; t1 < 2; t1++) {
            load_words(0x80000100, page0, 3);
            ram_img_run(&v, 1, body, sizeof(body) / 4, t1, 300);
            if (*(u32 *)(ram + 0x1ffffc) != *(u32 *)(ram + 0x1ffff8))
                fprintf(stderr, "RAM image end %08x %08x r3 %x r8 %08x r9 %08x\n", *(u32 *)(ram + 0x1ffffc),
                    *(u32 *)(ram + 0x1ffff8), psxRegs.GPR.r[3], psxRegs.GPR.r[8], psxRegs.GPR.r[9]);
            assert(psxRegs.GPR.r[3] == 2);
            assert(*(u32 *)(ram + 0x1ffffc) == *(u32 *)(ram + 0x1ffff8));
            if (t1 && !rv32rec_t1_force) {
                ram_img_hit();
                /* A guard of its own and no failure: page 0's tag is not
                   the neighbor of page 511 */
                assert(rv32rec_img_guards > ram_img_guards && !rv32rec_t1_fails);
            }
        }
    }
}

/* Stores of each width through one alias while the cache is isolated in
   the middle phase (SR bit 16 by MTC0), and an aligned SWC2 */
static void check_ram_img_nowrite_alias(void)
{
    static const u32 aliases[] = { 0x00000000 + RAM_IMG_SEED, 0x80000000 + RAM_IMG_SEED,
        0x80600000 + RAM_IMG_SEED, 0xa0000000 + RAM_IMG_SEED };

    for (unsigned k = 0; k < 4; k++)
        for (int t1 = 0; t1 < 2; t1++) {
            /* a0 per call: the same alias three times */
            const u32 bases[] = { aliases[k], aliases[k], aliases[k] };
            const u32 body[] = {
                /* SR = 0x40000000 | (call == 2) << 16, through 0 so that
                   the interpreter sets up COP2 again */
                0x40800000 | 0 << 16 | 12 << 11,
                t1_i(T1_ADDIU, 17, 10, -2), t1_i(T1_LUI, 0, 11, 0x4000),
                t1_i(0x05, 10, 0, 2), 0, t1_i(T1_LUI, 0, 11, 0x4001),
                0x40800000 | 11 << 16 | 12 << 11, 0,
                t1_i(T1_SB, 4, 17, 0), t1_i(T1_SH, 4, 17, 2), t1_i(T1_SW, 4, 17, 4),
                0x48800000 | 17 << 16 | 9 << 11, 0, t1_i(T1_SWC2, 4, 9, 8),
                /* This phase's bytes of each width, through the same alias */
                t1_i(T1_LW, 4, 8, 4), t1_i(T1_LBU, 4, 12, 0), t1_i(T1_LHU, 4, 13, 2),
                t1_i(T1_LW, 4, 14, 8), t1_addu(2, 2, 8), t1_addu(2, 2, 12),
                t1_addu(2, 2, 13), t1_addu(2, 2, 14),
                /* sll v0, v0, 1: each phase's sum moves */
                2 << 16 | 2 << 11 | 1 << 6,
                t1_i(T1_LUI, 0, 11, 0x4000), 0x40800000 | 11 << 16 | 12 << 11,
                31 << 21 | 8, 0,
            };

            initial_sr = 0x40000000;	/* COP2 usable */
            ram_img_run(bases, 3, body, sizeof(body) / 4, t1, 600);
            initial_sr = 0;
            if (!rv32rec_t1_force && aliases[k] >> 21 != 0x400)
                assert(ram_img_sites() > 0);
        }
}

static void ram_img_miss_prepare(void)
{
    t1_prepare();
    *(u32 *)(ram + 0x22040) = 0x1111;
    *(u32 *)(ram + 0x22340) = 0x2222;
    *(u32 *)(ram + 0x22440) = 0x4444;
}

/* A block built for 0x80622040 entered with other bases: misses take the
   usual paths without guard failures; a delay slot access and a load
   pending to the base */
static void check_ram_img_prediction_miss(void)
{
    static const u32 bases[] = { 0x80600000 + RAM_IMG_SEED, 0x80000000 + RAM_IMG_SEED + 0x100 - 0x40,
        0x00000000 + RAM_IMG_SEED + 0x200 - 0x40, 0x80600000 + RAM_IMG_SEED,
        0x80000000 + RAM_IMG_SEED + 0x100 - 0x40, 0x00000000 + RAM_IMG_SEED + 0x200 - 0x40,
        0x80600000 + RAM_IMG_SEED, 0x1f800100, 0x80600000 + RAM_IMG_SEED };
    const u32 body[] = {
        t1_i(T1_LW, 4, 8, 0), t1_i(T1_SW, 4, 17, 4), t1_i(0x04, 8, 0, 2), t1_i(T1_LW, 4, 9, 8),
        t1_addu(2, 2, 9), t1_i(0x05, 8, 0, 2), t1_i(T1_SW, 4, 9, 12), t1_addu(2, 2, 8),
        t1_i(T1_LW, 4, 4, 16), t1_i(T1_SW, 4, 17, 20), t1_addu(2, 2, 4), 31 << 21 | 8, 0,
    };

    /* Built for 0x80622040, then other images of other data (KSEG0
       0x80422340, KSEG1 0xa0622440), in turn: no guard failure, and the
       last mirror entry hits */
    {
        static const u32 turn[] = { 0x80622040, 0x80422340, 0xa0622440, 0x80622040,
            0x80422340, 0xa0622440, 0x80622040 };
        const u32 b2[] = {
            t1_i(T1_LW, 4, 8, 0), t1_i(T1_SW, 4, 17, 4), t1_i(T1_LW, 4, 9, 4),
            t1_addu(2, 2, 8), t1_addu(2, 2, 9), 31 << 21 | 8, 0,
        };

        for (int t1 = 0; t1 < 2; t1++) {
            prepare = ram_img_miss_prepare;
            ram_img_run(turn, 7, b2, sizeof(b2) / 4, t1, 2000);
            prepare = NULL;
            assert(*(u32 *)(ram + 0x22344) == 3 && *(u32 *)(ram + 0x22444) == 2);
            /* Entries 2, 3, 5 and 6 miss the one guard and enter its
               tail; no guard failure */
            if (t1 && !rv32rec_t1_force)
                assert(rv32rec_img_guards > ram_img_guards && !rv32rec_t1_fails && ram_img_tails == 4);
        }
    }
    /* The same with the fact's lowest displacement 0x40 */
    const u32 body40[] = {
        t1_i(T1_LW, 4, 8, 0x40), t1_i(T1_SW, 4, 17, 0x44), t1_i(T1_LW, 4, 9, 0x48),
        t1_addu(2, 2, 8), t1_addu(2, 2, 9), 31 << 21 | 8, 0,
    };

    for (int t1 = 0; t1 < 2; t1++)
        for (int b = 0; b < 2; b++) {
            ram_img_run(bases, sizeof(bases) / 4, b ? body40 : body,
                b ? sizeof(body40) / 4 : sizeof(body) / 4, t1, 2000);
            if (rv32rec_t1_force)
                continue;
            assert(ram_img_sites() > 0);
            assert(!rv32rec_t1_fails);
        }
}

static void ram_img_precise(void)
{
    rec.env.precise = 1;
}

/* Bases computed by R-type ALU operations from the block's entry values:
   predicted (alu_fold()) and tested inline in their image. Each case's
   wrong operation would predict another image or no RAM. */
static void ram_img_alu_prepare(void)
{
    t1_prepare();
    psxRegs.GPR.r[5] = 0xffe00000;		/* -0x200000 */
    psxRegs.GPR.r[6] = 0x00200000;
    psxRegs.GPR.r[9] = 0x00ffffff;
    psxRegs.GPR.r[10] = 0x80600000;
    psxRegs.GPR.r[11] = RAM_IMG_SEED;
    psxRegs.GPR.r[12] = 0x80000000;
    psxRegs.GPR.r[13] = ~(0x80600000u + RAM_IMG_SEED);
    psxRegs.GPR.r[14] = (0x80600000u + RAM_IMG_SEED) >> 2;
    psxRegs.GPR.r[15] = (0x00600000u + RAM_IMG_SEED) << 1;
    psxRegs.GPR.r[24] = 0x80c44080;
    psxRegs.GPR.r[25] = 0x40000000;
}

static void check_ram_img_alu(void)
{
#define RAM_IMG_R(rs, rt, rd, sa, f)	((rs) << 21 | (rt) << 16 | (rd) << 11 | (sa) << 6 | (f))
    /* r8 from a0 = 0x80622040 and the registers above */
    static const struct { const char *name; u32 op, op2; } ops[] = {
        { "addu", RAM_IMG_R(4, 5, 8, 0, 0x21), 0 },	/* 0x80422040 (subu: no RAM) */
        { "add", RAM_IMG_R(4, 5, 8, 0, 0x20), 0 },
        { "subu", RAM_IMG_R(4, 6, 8, 0, 0x23), 0 },	/* 0x80422040 (addu: no RAM) */
        { "sub", RAM_IMG_R(4, 6, 8, 0, 0x22), 0 },
        { "and", RAM_IMG_R(4, 9, 8, 0, 0x24), 0 },	/* 0x00622040 (or: no RAM) */
        { "or", RAM_IMG_R(10, 11, 8, 0, 0x25), 0 },	/* 0x80622040 (and: KUSEG 0) */
        { "xor", RAM_IMG_R(4, 12, 8, 0, 0x26), 0 },	/* 0x00622040 (or: 0x806) */
        { "nor", RAM_IMG_R(13, 0, 8, 0, 0x27), 0 },	/* 0x80622040 (or: no RAM) */
        { "sll", RAM_IMG_R(0, 14, 8, 2, 0x00), 0 },	/* 0x80622040 (<< 3: no RAM) */
        { "srl", RAM_IMG_R(0, 15, 8, 1, 0x02), 0 },	/* 0x00622040 */
        { "sra", RAM_IMG_R(0, 15, 8, 1, 0x03), 0 },
        { "move", RAM_IMG_R(4, 0, 8, 0, 0x21), 0 },	/* addu r8, a0, zero */
        /* 0xc0622040 ^ 0x40000000 = 0x80622040 (srl: 0x00622040) */
        { "sra+xor", RAM_IMG_R(0, 24, 8, 1, 0x03), RAM_IMG_R(8, 25, 8, 0, 0x26) },
    };
    static const u32 base = 0x80600000 + RAM_IMG_SEED;

    for (unsigned k = 0; k < sizeof(ops) / sizeof(*ops); k++)
        for (int t1 = 0; t1 < 2; t1++) {
            const u32 body[] = {
                ops[k].op, ops[k].op2, t1_i(T1_LW, 8, 18, 0), t1_i(T1_LUI, 0, 9, 0x89ab),
                t1_i(T1_SW, 8, 9, 4), t1_i(T1_LW, 8, 19, 8), t1_addu(2, 18, 19),
                31 << 21 | 8, 0,
            };

            prepare = ram_img_alu_prepare;
            ram_img_run(&base, 1, body, sizeof(body) / 4, t1, 300);
            prepare = NULL;
            assert(*(u32 *)(ram + RAM_IMG_SEED + 4) == 0x89ab0000);
            if (rv32rec_t1_force)
                continue;
            if (ram_img_sites() == 0 || ram_img_luts || ram_img_tails)
                fprintf(stderr, "ram_img_alu %s t1 %d: sites %u luts %u tails %u\n", ops[k].name, t1,
                    ram_img_sites(), ram_img_luts, ram_img_tails);
            /* Predicted and hit inline: no LUT read, no guard tail */
            assert(ram_img_sites() > 0 && !ram_img_luts && !ram_img_tails);
        }
    /* Without RAM image prediction nothing is folded: a scratchpad base
       moved by ADDU gets no scratchpad-first test */
    for (int t1 = 0; t1 < 2; t1++) {
        static const u32 spad = 0x1f800100;
        const u32 body[] = {
            RAM_IMG_R(4, 0, 8, 0, 0x21), t1_i(T1_LW, 8, 18, 0), t1_i(T1_LW, 8, 19, 4),
            t1_addu(2, 18, 19), 31 << 21 | 8, 0,
        };
        unsigned first = rv32rec_spad_first;
        int img = rv32rec_img_on;

        rv32rec_img_on = 0;
        ram_img_run(&spad, 1, body, sizeof(body) / 4, t1, 300);
        rv32rec_img_on = img;
        /* (A failed guard's rebuilt block starts at the access) */
        assert(rv32rec_t1_force || rv32rec_spad_first == first);
    }
    /* An operation not folded (MULT's MFLO): no prediction, the usual path */
    for (int t1 = 0; t1 < 2; t1++) {
        const u32 body[] = {
            RAM_IMG_R(4, 0, 0, 0, 0x19), RAM_IMG_R(0, 0, 8, 0, 0x12), t1_i(T1_LW, 8, 18, 0),
            t1_i(T1_LW, 8, 19, 8), t1_addu(2, 18, 19), 31 << 21 | 8, 0,
        };

        prepare = ram_img_alu_prepare;
        ram_img_run(&base, 1, body, sizeof(body) / 4, t1, 300);
        prepare = NULL;
        /* (A failed guard's rebuilt block starts at the access, where the
           base is an entry value) */
        assert(rv32rec_t1_force || ram_img_sites() == 0);
    }
#undef RAM_IMG_R
}

/* A-STORE: stores to a page with code. The routine calls a callee at
   code (built by the first call), runs the stores with a0 = alias, then
   calls the callee again (r3 counts its ADDIU). Counts the store helper
   calls and whether the callee's page was invalidated. */
static unsigned ast_helpers;
static int ast_inv;
static u32 ast_alias, ast_page;
static void (*ast_before)(void);
static void (*ast_prep)(void);

static void ast_prepare(void)
{
    t1_prepare();
    psxRegs.GPR.r[4] = ast_alias;
    if (ast_prep)
        ast_prep();
}

static unsigned ast_shared;

static void ast_count(void)
{
    if (ast_before)
        ast_before();
    helper_calls = 0;
    memset(contract_calls, 0, sizeof(contract_calls));
    rec.inv_seen[ast_page] = 0;
}

static void ast_run(u32 code, u32 alias, const u32 *stores, unsigned n, int on)
{
    u32 src[64] = {
        t1_i(T1_ADDIU, 31, 20, 0), 3u << 26 | (code >> 2 & 0x3ffffff), 0,
        t1_i(T1_LUI, 0, 9, 0x2463), t1_i(T1_ORI, 9, 9, 7),
    };
    const u32 callee[] = { 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 31 << 21 | 8, 0 };
    unsigned k = 5;
    u32 save = ram_addr;

    for (unsigned i = 0; i < n; i++)
        src[k++] = stores[i];
    src[k++] = 3u << 26 | (code >> 2 & 0x3ffffff);
    src[k++] = 0;
    src[k++] = 0x1000ffff;
    src[k++] = 0;
    assert(k <= 64);
    ram_addr = 0x60000000;
    rv32rec_store_bits_on = on;
    load_words(code, callee, 5);
    load_words(0x80010000, src, k);
    stop_cycle = 400;
    ast_alias = alias;
    ast_page = (code & 0x1fffff) >> 12;
    prepare = ast_prepare;
    run_check(0x80010000, 0, ast_count);
    prepare = NULL;
    ast_helpers = helper_calls;
    ast_shared = contract_calls[RV32_CALL_SPAD_STORE];
    ast_inv = rec.inv_seen[ast_page];
    rv32rec_store_bits_on = 0;
    ram_addr = save;
}

/* Words of the code page that no block reads, through each alias and
   width: written without the helper (on) or by it (off); the callee's
   block stays. Then the code word itself, a same-value store to it and
   a byte of it: the helper, with the old behavior. */
static void check_astore_words(void)
{
    static const u32 aliases[] = { 0x80021000, 0x00021000, 0xa0021000, 0x80621000 };
    const u32 code = 0x80021080;
    /* bit 31 of a code_bits word next to the callee (word bit 0) */
    const u32 plain[] = {
        t1_i(T1_SW, 4, 9, 0x7c), t1_i(T1_SH, 4, 9, 0x802), t1_i(T1_SB, 4, 9, 0x803),
        t1_i(T1_SW, 4, 9, 0xffc), t1_i(T1_SW, 4, 9, 0x94),
    };
    const u32 hit_code[] = { t1_i(T1_SW, 4, 9, 0x88) };
    const u32 same[] = { t1_i(T1_LUI, 0, 9, 0x2463), t1_i(T1_ORI, 9, 9, 1),
        t1_i(T1_SW, 4, 9, 0x88) };
    const u32 byte[] = { t1_i(T1_SB, 4, 9, 0x89) };

    for (unsigned a = 0; a < 4; a++)
        for (int on = 0; on < 2; on++) {
            ast_run(code, aliases[a], plain, 5, on);
            assert(psxRegs.GPR.r[3] == 2 && !ast_inv);
            /* Without T1 the stores reach the shared routine (with T1,
               their guard fails on the tagged page: astore_t1) */
            if (!rv32rec_t1_on) {
                assert(ast_shared == 5);
                assert(on ? ast_helpers == 0 : ast_helpers == 5);
            }
            ast_run(code, aliases[a], hit_code, 1, on);
            assert(psxRegs.GPR.r[3] == 8 && ast_inv && ast_helpers == 1);
            ast_run(code, aliases[a], same, 3, on);
            assert(psxRegs.GPR.r[3] == 2 && !ast_inv && ast_helpers == 1);
            ast_run(code, aliases[a], byte, 1, on);
            assert(ast_inv && ast_helpers == 1);
        }
    /* The last RAM page: its last word, no wrap to page 0 */
    {
        const u32 last[] = { t1_i(T1_SW, 4, 9, 0xffc), t1_i(T1_SW, 4, 9, 0) };

        for (int on = 0; on < 2; on++) {
            ast_run(0x801ff100, 0x801ff000, last, 2, on);
            assert(psxRegs.GPR.r[3] == 2 && !ast_inv);
            assert(on ? ast_helpers == 0 : ast_helpers == 2);
        }
    }
}

/* A block of the page before whose words spill into this page (f20) and
   a block of this page (f21): a plain word is written directly; a store
   to f21's word invalidates this page, which marks the spilled words
   again; then a store to a spilled word takes the helper and invalidates
   the page before. Both callees run their new words. */
static void check_astore_spill(void)
{
    const u32 callee[] = { 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 31 << 21 | 8, 0 };
    const u32 f20 = 0x80020ff8, f21 = 0x80021100;
    const u32 src[] = {
        t1_i(T1_ADDIU, 31, 20, 0), 3u << 26 | (f20 >> 2 & 0x3ffffff), 0,
        3u << 26 | (f21 >> 2 & 0x3ffffff), 0,
        t1_i(T1_LUI, 0, 9, 0x2463), t1_i(T1_ORI, 9, 9, 7),
        t1_i(T1_SW, 4, 9, 0x40),		/* a plain word */
        t1_i(T1_SW, 4, 9, 0x108),		/* f21's ADDIU */
        t1_i(T1_SW, 4, 9, 0),		/* f20's spilled ADDIU */
        3u << 26 | (f20 >> 2 & 0x3ffffff), 0, 3u << 26 | (f21 >> 2 & 0x3ffffff), 0,
        0x1000ffff, 0,
    };

    for (int on = 0; on < 2; on++) {
        u32 save = ram_addr;

        ram_addr = 0x60000000;
        rv32rec_store_bits_on = on;
        load_words(f20, callee, 5);
        load_words(f21, callee, 5);
        load_words(0x80010000, src, sizeof(src) / 4);
        stop_cycle = 600;
        ast_alias = 0x80021000;
        ast_page = 0x20;
        prepare = ast_prepare;
        run_check(0x80010000, 0, ast_count);
        prepare = NULL;
        assert(psxRegs.GPR.r[3] == 16 && rec.inv_seen[0x20]);
        if (!rv32rec_t1_on)
            assert(on ? helper_calls == 2 : helper_calls == 3);
        rv32rec_store_bits_on = 0;
        ram_addr = save;
    }
}

/* An isolated cache: the code page has CODE and NOWRITE; every store
   takes the helper (KSEG0 is blocked, the mirror still writes) */
static void ast_iso(void)
{
    psxRegs.CP0.n.SR |= 1u << 16;
    map_test_ram(1);
}

static void check_astore_nowrite(void)
{
    const u32 plain[] = { t1_i(T1_SW, 4, 9, 0x7c), t1_i(T1_SB, 4, 9, 0x803) };

    for (int m = 0; m < 2; m++)
        for (int on = 0; on < 2; on++) {
            ast_prep = ast_iso;
            ast_run(0x80021080, m ? 0x80621000 : 0x80021000, plain, 2, on);
            ast_prep = NULL;
            assert(ast_helpers == 2);
        }
}

/* stop already set when a translated block runs (rec_execute_block for
   an HLE caller, as callbacks do): after a run, the block of the stores runs again with
   stop set; the first code page store takes the helper and leaves there,
   with and without the shared routine branch */
static void check_astore_stop(void)
{
    const u32 plain[] = { t1_i(T1_SW, 4, 9, 0x7c), t1_i(T1_SW, 4, 9, 0x78) };
    psxRegisters end[2];
    unsigned calls[2], shared[2], dirty[2];

    for (int on = 0; on < 2; on++) {
        u32 save = ram_addr;

        ast_run(0x80021080, 0x80021000, plain, 2, on);
        ram_addr = 0x60000000;
        rv32rec_store_bits_on = on;
        assert(rec.page_code[0x21] == RV32REC_PAGE_CODE);
        psxRegs.pc = 0x8001000c;
        psxRegs.stop = 1;
        helper_calls = 0;
        memset(contract_calls, 0, sizeof(contract_calls));
        memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
        /* HLE callers run translated units */
        rec_execute_block(&psxRegs, EXEC_CALLER_HLE);
        end[on] = psxRegs;
        calls[on] = helper_calls;
        shared[on] = contract_calls[RV32_CALL_SPAD_STORE];
        dirty[on] = rec.stats.reason[RV32REC_X_DIRTY];
        rv32rec_store_bits_on = 0;
        ram_addr = save;
    }
    /* Translated code ran the stores: the shared routine was entered,
       took the helper (stop set) each time, and each helper return left
       with RV32REC_X_DIRTY, as without the branch */
    assert(shared[0] == shared[1] && shared[1] >= 1);
    assert(calls[0] == calls[1] && calls[1] == shared[1]);
    assert(dirty[0] == dirty[1] && dirty[1] == calls[1]);
    assert(end[0].pc == end[1].pc && end[0].cycle == end[1].cycle);
    assert(!memcmp(&end[0].GPR, &end[1].GPR, sizeof(end[0].GPR)));
}

/* T1 on: a loop stores twice through a0 to plain words of a code page.
   The guard fails on the tagged page and the rebuilt block's stores go
   to the shared routine, which writes them (on) or calls the helper. */
static void check_astore_t1(void)
{
    const u32 callee[] = { 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 31 << 21 | 8, 0 };
    const u32 src[] = {
        t1_i(T1_ADDIU, 31, 20, 0), 3u << 26 | (0x80021080u >> 2 & 0x3ffffff), 0,
        t1_i(T1_ADDIU, 0, 17, 6),
        /* loop: */
        t1_i(T1_SW, 4, 17, 0x7c), t1_i(T1_SW, 4, 17, 0x78), t1_i(T1_ADDIU, 17, 17, -1),
        t1_i(0x05, 17, 0, -4), 0,
        3u << 26 | (0x80021080u >> 2 & 0x3ffffff), 0, 0x1000ffff, 0,
    };
    unsigned helpers[2], shared[2];

    for (int on = 0; on < 2; on++) {
        u32 save = ram_addr;

        ram_addr = 0x60000000;
        rv32rec_store_bits_on = on;
        rv32rec_t1_on = 1;
        load_words(0x80021080, callee, 5);
        load_words(0x80010000, src, sizeof(src) / 4);
        stop_cycle = 800;
        ast_alias = 0x80021000;
        ast_page = 0x21;
        prepare = ast_prepare;
        run_check(0x80010000, 0, ast_count);
        prepare = NULL;
        assert(psxRegs.GPR.r[3] == 2 && !rec.inv_seen[0x21]);
        helpers[on] = helper_calls;
        shared[on] = contract_calls[RV32_CALL_SPAD_STORE];
        rv32rec_store_bits_on = 0;
        ram_addr = save;
    }
    if (!rv32rec_t1_force)
        assert(shared[0] == shared[1] && shared[1] >= 2);
    assert(helpers[0] == shared[0] && helpers[1] == 0);
}

/* rec_dirty already set when translated code is entered (injected after
   run_code() clears it): the first code page store takes the helper and
   the unit leaves with RV32REC_X_DIRTY at the next instruction; the
   second store, entered again with rec_dirty clear, is written by the
   shared routine */
static unsigned ast_enters;
static u32 ast_enter_pc[4];

static void ast_dirty_hook(void)
{
    if (ast_enters < 4)
        ast_enter_pc[ast_enters] = psxRegs.pc;
    if (!ast_enters++)
        rec_dirty = 1;
}

static void check_astore_dirty(void)
{
    const u32 plain[] = { t1_i(T1_SW, 4, 9, 0x7c), t1_i(T1_SW, 4, 9, 0x78) };

    for (int on = 0; on < 2; on++) {
        u32 save = ram_addr;

        ast_run(0x80021080, 0x80021000, plain, 2, on);
        ram_addr = 0x60000000;
        rv32rec_store_bits_on = on;
        assert(rec.page_code[0x21] == RV32REC_PAGE_CODE);
        psxRegs.pc = 0x8001000c;
        /* The run ended with stop set at stop_cycle */
        psxRegs.stop = 0;
        stop_cycle = psxRegs.cycle + 100000;
        helper_calls = 0;
        ast_enters = 0;
        memset(contract_calls, 0, sizeof(contract_calls));
        memset(rec.stats.reason, 0, sizeof(rec.stats.reason));
        enter_hook = ast_dirty_hook;
        rec_execute_block(&psxRegs, EXEC_CALLER_HLE);
        enter_hook = NULL;
        /* Both stores reached the shared routine; the first one took the
           helper, which left at the second store */
        assert(contract_calls[RV32_CALL_SPAD_STORE] == 2);
        assert(rec.stats.reason[RV32REC_X_DIRTY] >= 1);
        assert(ast_enters >= 2 && ast_enter_pc[1] == 0x80010018);
        assert(helper_calls == (on ? 1u : 2u));
        rv32rec_store_bits_on = 0;
        ram_addr = save;
    }
}

/* GTE busy cycles across mirror LWC2 and SWC2: a command's busy cycle
   pending at the transfer and one expired; then the next command runs
   from the interpreter's and the translated run's end busy cycle, set
   relative to the cycle as a loaded state would hold it (no state is
   saved or loaded here), with the same results. */
static u32 ram_img_busy_delta;

static void ram_img_busy_prepare(void)
{
    t1_prepare();
    psxRegs.gteBusyCycle = psxRegs.cycle + ram_img_busy_delta;
    psxRegs.CP2D.r[12] = 0x00100010;
    psxRegs.CP2D.r[13] = 0x00200050;
    psxRegs.CP2D.r[14] = 0x00800020;
}

static void check_ram_img_busy(void)
{
    static const u32 base = 0x80600000 + RAM_IMG_SEED;

    for (int t1 = 0; t1 < 2; t1++)
        for (int gap = 0; gap < 2; gap++) {
            /* SR through 0: the interpreter sets up COP2 again */
            u32 body[32] = { 0x40800000 | 12 << 11, t1_i(T1_LUI, 0, 11, 0x4000),
                0x40800000 | 11 << 16 | 12 << 11, 0, RTPS }, n = 5, end[2];
            psxRegisters after[2];

            for (unsigned k = 0; gap && k < 20; k++)
                body[n++] = ADDIU(10, 10, 1);
            body[n++] = SWC2(24, 0, 4);
            body[n++] = LWC2(9, 4, 4);
            body[n++] = MFC2(8, 9);
            body[n++] = 31 << 21 | 8;
            body[n++] = 0;
            initial_sr = 0x40000000;	/* COP2 usable */
            ram_img_busy_delta = 0;
            prepare = ram_img_busy_prepare;
            ram_img_run(&base, 1, body, n, t1, 400);
            if (!rv32rec_t1_force)
                assert(ram_img_sites() > 0);
            end[0] = run_expected.gteBusyCycle - run_expected.cycle;
            end[1] = psxRegs.gteBusyCycle - psxRegs.cycle;
            /* The next command from each end busy cycle */
            for (int e = 0; e < 2; e++) {
                const u32 next[] = { 0x40800000 | 12 << 11, t1_i(T1_LUI, 0, 11, 0x4000),
                    0x40800000 | 11 << 16 | 12 << 11, 0, NCLIP, MFC2(11, 24), ADDIU(12, 0, 1),
                    RTPS, MFC2(13, 14), 31 << 21 | 8, 0 };

                ram_img_busy_delta = end[e];
                ram_img_run(&base, 1, next, sizeof(next) / 4, t1, 400);
                after[e] = psxRegs;
            }
            prepare = NULL;
            initial_sr = 0;
            assert(after[0].cycle == after[1].cycle);
            assert(!memcmp(&after[0].GPR, &after[1].GPR, sizeof(after[0].GPR)));
            assert(!memcmp(&after[0].CP2, &after[1].CP2, sizeof(after[0].CP2)));
        }
}

/* Unaligned loads and stores through a predicted image (the test
   exception handler takes only Ov and CpU, so no precise mode); SWC2 of
   special registers (C path) and of rd 9 */
static void ram_img_align_prepare(void)
{
    t1_prepare();
    for (unsigned r = 0; r < 32; r++)
        psxRegs.CP2D.r[r] = 0x8001fff0u + r * 0x01010101u;
    psxRegs.CP2D.r[9] = 0xffff8123;
    psxRegs.gteBusyCycle = 50;
}

static void check_ram_img_alignment_and_cop2(void)
{
    static const u32 base = 0x80600000 + RAM_IMG_SEED;
    const u32 body[] = {
        t1_i(T1_LH, 4, 8, 0), t1_i(T1_LHU, 4, 9, 2), t1_i(T1_LW, 4, 10, 4),
        t1_i(T1_SWC2, 4, 15, 12), t1_i(T1_SWC2, 4, 28, 16), t1_i(T1_SWC2, 4, 29, 20),
        t1_i(T1_SWC2, 4, 9, 24), t1_i(T1_LWC2, 4, 9, 4),
        t1_i(T1_ADDIU, 4, 5, 1), t1_i(T1_LH, 5, 11, 0),
        t1_i(T1_SH, 5, 10, 2), t1_i(T1_SW, 5, 10, 4),
        t1_addu(2, 8, 9), 31 << 21 | 8, 0,
    };

    const u32 part[] = {
        t1_i(T1_LUI, 0, 9, 0x8899), t1_i(T1_ORI, 9, 9, 0xaabb),
        t1_i(T1_SWL, 4, 9, 0), t1_i(T1_SWR, 4, 9, 8), t1_i(T1_LW, 5, 10, 0),
        t1_addu(2, 2, 10), 31 << 21 | 8, 0,
    };
    /* An unaligned LW, then an unaligned SW, each after a guarded
       aligned load */
    const u32 bad[2][6] = {
        { t1_i(T1_ADDIU, 4, 5, 2), t1_i(T1_LW, 4, 8, 0), t1_i(T1_LW, 5, 9, 0),
          t1_addu(2, 8, 9), 31 << 21 | 8, 0 },
        { t1_i(T1_ADDIU, 4, 5, 2), t1_i(T1_LW, 4, 8, 0), t1_i(T1_SW, 5, 8, 4),
          t1_addu(2, 8, 9), 31 << 21 | 8, 0 },
    };

    for (int t1 = 0; t1 < 2; t1++) {
        initial_sr = 0x40000000;	/* COP2 usable */
        prepare = ram_img_align_prepare;
        ram_img_run(&base, 1, body, sizeof(body) / 4, t1, 300);
        prepare = NULL;
        initial_sr = 0;
        if (!rv32rec_t1_force)
            assert(ram_img_sites() > 0);
        /* SWL and SWR at each a % 4 (a1 = the aligned word) */
        for (u32 k = 0; k < 4; k++) {
            u32 b = base + k;

            psxRegs.GPR.r[5] = 0;
            ram_img_run(&b, 1, part, sizeof(part) / 4, t1, 300);
            if (!rv32rec_t1_force)
                assert(ram_img_sites() > 0);
        }
        /* Precise exceptions: the unaligned LW and SW raise AdEL and AdES
           as in the interpreter */
        any_exc_test = 1;
        precise_config = 1;
        ram_img_before = ram_img_precise;
        load_words(0x80000080, (const u32[]){0x1000ffff, 0}, 2);
        for (int st = 0; st < 2; st++) {
            ram_img_run(&base, 1, bad[st], 6, t1, 300);
            /* AdEL or AdES at word 2 of the routine, for a + 2 or a + 6 */
            assert(exception_calls == 1);
            assert((psxRegs.CP0.n.Cause >> 2 & 31) == (st ? R3000E_AdES : R3000E_AdEL));
            assert(psxRegs.CP0.n.BadVAddr == base + (st ? 6 : 2));
            assert(psxRegs.CP0.n.EPC == RAM_IMG_SUB + 8);
        }
        ram_img_before = NULL;
        precise_config = 0;
        any_exc_test = 0;
    }
}

/* Pool pressure before a forward join keeps the pointer; a load-slot
   arrival keeps none; both ways run against the interpreter. */
static void check_t1_f3_join(void)
{
    static const u32 good[] = { 0x80031000, 0x80031100, 0x80031200, 0x80031300 };
    static const u32 bad[] = { 0x80031000, 0xa0031200, 0x801ffff0, 0x1f8003f0, 0x80031100 };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        unsigned kept[3], lost[3];

        for (int form = F3B_PLAIN; form <= F3B_LOAD; form++)
            t1_f3_bound(form, good, 4, &kept[form], &lost[form]);
        /* Plain and under pool pressure: both joins keep a0's pointer;
           load slot: not J2 */
        if (!rv32rec_t1_force) {
            assert(kept[F3B_PLAIN] && !lost[F3B_PLAIN]);
            assert(kept[F3B_EVICT] == kept[F3B_PLAIN] && !lost[F3B_EVICT]);
            assert(!kept[F3B_LOAD] && lost[F3B_LOAD]);
        }
        t1_f3_bound(F3B_EVICT, bad, 5, &kept[0], &lost[0]);
        t1_f3_bound(F3B_LOAD, bad, 5, &kept[0], &lost[0]);
    }
    rvc_on = 1;
    ram_addr = save;
}

/* Code-size cuts: the join loop with the room of each translation capped
   at every 8 bytes from one instruction room up, so the loop block ends
   before, at and after the guard and the joins and goes on in new
   blocks; each run against the interpreter. */
static void check_t1_f3_cut(void)
{
    static const u32 bases[] = { 0x80031000, 0xa0031200, 0x80031100, 0x80031200 };
    unsigned least = ~0u, most = 0, cuts = 0, last = 0;
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    for (size_t cap = RV32REC_BODY + RV32REC_INSN_ROOM + 8; cap < 3072; cap += 8) {
        unsigned kept, lost, blocks;

        rv32rec_room_cap = cap;
        /* Blocks made in the plain run (each run starts the counts) */
        t1_f3_bound(F3B_PLAIN, bases, 4, &kept, &lost);
        blocks = rec.stats.publishes;
        t1_f3_bound(F3B_LOAD, bases, 4, &kept, &lost);
        cuts += blocks != last;
        last = blocks;
        least = blocks < least ? blocks : least;
        most = blocks > most ? blocks : most;
    }
    rv32rec_room_cap = 0;
    /* The cut moved through the block: many block counts */
    assert(most > least && cuts >= 4);
    ram_addr = save;
}

/* A GTE command right before a branch-word guard: the guard's slow path
   and its failure keep the command's busy cycle, the cycle count and the
   branch and slot effects. Bases pass and fail; stalls on and off. */
static void check_t1_f3_gte(void)
{
    static const u32 bases[] = { 0x80031000, 0xa0031200, 0x801ffff0, 0x80031100,
        0x1f8003f0, 0x80031200 };
    const u32 n = sizeof(bases) / sizeof(bases[0]);
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_ADDIU, 0, 17, n),
        /* loop: */
        t1_i(T1_LW, 16, 4, 0), t1_i(T1_ADDIU, 16, 16, 4), RTPS,
        17 << 16 | 10 << 11 | 31 << 6, t1_i(0x01, 10, 1, 2), t1_i(T1_SW, 4, 2, 0),
        t1_addu(2, 2, 17), t1_i(T1_LW, 4, 9, 4),
        0x48000000 | 3 << 16 | 14 << 11,         /* mfc2 v1, sxy2: waits for RTPS */
        t1_addu(2, 2, 9), t1_addu(2, 2, 3), t1_i(T1_ADDIU, 17, 17, -1),
        t1_i(0x05, 17, 0, 2 - 15), 0, 0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    initial_sr = 0x40000000;	/* COP2 usable */
    t1_table = bases;
    t1_table_n = n;
    for (int stalls = 0; stalls < 2; stalls++) {
        unsigned pre = rv32rec_t1_pre, guards = rv32rec_t1_guards;

        disable_stalls = stalls;
        rv32rec_t1_on = 1;
        t1_data();
        prepare = t1_prepare_cop2;
        stop_cycle = 4000;
        rv32rec_t1_fails = 0;
        check_program(src, sizeof(src) / 4, 0x80010000, 0);
        prepare = NULL;
        assert(psxRegs.GPR.r[17] == 0 && rv32rec_t1_guards > guards);
        assert(rv32rec_t1_fails > 0);
        if (!rv32rec_t1_force)
            assert(rv32rec_t1_pre > pre);
    }
    disable_stalls = 0;
    initial_sr = 0;
    t1_table_n = 0;
    ram_addr = save;
}

static void check_t1_slot_cover(void)
{
    static const u32 good[] = { 0x80031000, 0x00031100, 0x1f800100, 0x9f800200 };
    static const u32 bad[] = { 0x80031000, 0xa0031200, 0x801ffff0, 0x1f8003f0, 0x80031100 };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        t1_slot_cover(good, 4, 1);
        t1_slot_cover(bad, 5, 0);
    }
    rvc_on = 1;
    ram_addr = save;
}

static void t1_build_off(void);
extern unsigned rv32rec_slows_cap;

/* LWC2 and SWC2 through one base: guard and covered accesses mixed with
   LW and SW, a GTE command before (a stall check), SWC2 to a code page
   (the helper), bases in KSEG0 and KUSEG RAM, the scratchpad, KSEG1 and
   I/O (the guard fails). */
static void t1_prepare_cop2(void)
{
    t1_prepare();
    psxInt.ApplyConfig();
}

/* F2: a fact goes on over a GTE command's handler and MFC2/MTC2 helpers
   (the stack keeps its pointer). One base: a guard, then a covered load
   after each call; then MFC2 writes the base, a new pointer. Two
   bases, then five: their guards, RTPS, then covered loads. Bases in
   RAM, the scratchpad, KSEG1 and I/O (guards fail). */
static void check_t1_f2(void)
{
    static const u32 bases[] = { 0x80031000, 0x00031100, 0x1f800100, 0xa0031200,
        IO_TIMER, 0x80031400, 0x9f800200, 0x80031800, 0x00031c00, 0x1f800300 };
    const u32 n = sizeof(bases) / sizeof(bases[0]);
    static const u8 b5[5] = { 4, 6, 7, 9, 10 };
    u32 one[32], five[40], k = 0, loop, c0;

    one[k++] = t1_i(T1_LUI, 0, 16, 0x8003);
    one[k++] = t1_i(T1_ADDIU, 0, 17, n);
    loop = k;
    one[k++] = t1_i(T1_LW, 16, 4, 0);
    one[k++] = t1_i(T1_ADDIU, 16, 16, 4);
    one[k++] = t1_i(T1_LW, 4, 8, 4);
    one[k++] = RTPS;
    one[k++] = t1_i(T1_LW, 4, 9, 8);
    one[k++] = 0x480a7800;                  /* mfc2 t2, sxyp: the helper */
    one[k++] = t1_i(T1_LW, 4, 11, 12);
    one[k++] = 0x488be000;                  /* mtc2 t3, irgb: the helper */
    one[k++] = t1_i(T1_LW, 4, 12, 0);
    one[k++] = t1_addu(2, 2, 8);
    one[k++] = t1_addu(2, 2, 9);
    one[k++] = t1_addu(2, 2, 10);
    one[k++] = t1_addu(2, 2, 11);
    one[k++] = t1_addu(2, 2, 12);
    /* MFC2 writes the base: its fact ends */
    one[k++] = t1_i(T1_LUI, 0, 13, 0x8003);
    one[k++] = t1_i(0x0d, 13, 13, 0x1040);
    one[k++] = 0x488d7800;                  /* mtc2 t5, sxyp: pushes, inline */
    one[k++] = 0x48047800;                  /* mfc2 a0, sxyp */
    one[k++] = 0;
    one[k++] = t1_i(T1_LW, 4, 14, 4);
    one[k++] = t1_addu(2, 2, 14);
    one[k++] = t1_i(T1_ADDIU, 17, 17, -1);
    one[k] = t1_i(0x05, 17, 0, loop - (k + 1));
    k++;
    one[k++] = 0;
    one[k++] = 0x1000ffff;
    one[k++] = 0;
    t1_table = bases;
    t1_table_n = n;
    initial_sr = 0x40000000;	/* COP2 usable */
    rv32rec_t1_on = 1;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        t1_data();
        prepare = t1_prepare_cop2;
        stop_cycle = 4000;
        rv32rec_t1_watch = 0x80010000;
        c0 = rv32rec_t1_covered;
        check_program(one, k, 0x80010000, 0);
        assert(psxRegs.GPR.r[17] == 0);
        /* Each translation emits them: the restored slots hold the facts */
        if (!rv32rec_t1_force)
            assert(rv32rec_t1_watch_covered == 3 && rv32rec_t1_covered - c0 >= 3);
    }

    /* Two bases kept over RTPS; the loads after it go to fixed
       registers, so the restored slots stay */
    k = 0;
    five[k++] = t1_i(T1_LUI, 0, 16, 0x8003);
    five[k++] = t1_i(T1_ADDIU, 0, 17, n - 1);
    loop = k;
    five[k++] = t1_i(T1_LW, 16, 6, 0);
    five[k++] = t1_i(T1_LW, 16, 7, 4);
    five[k++] = t1_i(T1_ADDIU, 16, 16, 4);
    five[k++] = t1_i(T1_LW, 6, 3, 4);
    five[k++] = t1_addu(2, 2, 3);
    five[k++] = t1_i(T1_LW, 7, 8, 4);
    five[k++] = t1_addu(2, 2, 8);
    five[k++] = RTPS;
    five[k++] = t1_i(T1_LW, 6, 3, 8);
    five[k++] = t1_addu(2, 2, 3);
    five[k++] = t1_i(T1_LW, 7, 8, 12);
    five[k++] = t1_addu(2, 2, 8);
    five[k++] = t1_i(T1_ADDIU, 17, 17, -1);
    five[k] = t1_i(0x05, 17, 0, loop - (k + 1));
    k++;
    five[k++] = 0;
    five[k++] = 0x1000ffff;
    five[k++] = 0;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        t1_data();
        prepare = t1_prepare_cop2;
        stop_cycle = 4000;
        rv32rec_t1_watch = 0x80010000;
        c0 = rv32rec_t1_covered;
        check_program(five, k, 0x80010000, 0);
        assert(psxRegs.GPR.r[17] == 0);
        /* One through s0, two after RTPS */
        if (!rv32rec_t1_force)
            assert(rv32rec_t1_watch_covered == 3 && rv32rec_t1_covered - c0 >= 3);
    }

    k = 0;
    five[k++] = t1_i(T1_LUI, 0, 16, 0x8003);
    five[k++] = t1_i(T1_ADDIU, 0, 17, n - 4);
    loop = k;
    for (unsigned j = 0; j < 5; j++)
        five[k++] = t1_i(T1_LW, 16, b5[j], 4 * j);
    five[k++] = t1_i(T1_ADDIU, 16, 16, 4);
    for (unsigned j = 0; j < 5; j++)
        five[k++] = t1_i(T1_LW, b5[j], 11 + j, 4);
    five[k++] = RTPS;
    for (unsigned j = 0; j < 5; j++)
        five[k++] = t1_i(T1_LW, b5[j], 11 + j, 8 + 4 * j);
    for (unsigned j = 0; j < 5; j++)
        five[k++] = t1_addu(2, 2, 11 + j);
    five[k++] = t1_i(T1_ADDIU, 17, 17, -1);
    five[k] = t1_i(0x05, 17, 0, loop - (k + 1));
    k++;
    five[k++] = 0;
    five[k++] = 0x1000ffff;
    five[k++] = 0;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        t1_data();
        prepare = t1_prepare_cop2;
        stop_cycle = 4000;
        rv32rec_t1_watch = 0x80010000;
        c0 = rv32rec_t1_covered;
        check_program(five, k, 0x80010000, 0);
        assert(psxRegs.GPR.r[17] == 0);
        /* Four through s0, five after RTPS */
        if (!rv32rec_t1_force)
            assert(rv32rec_t1_watch_covered == 9 && rv32rec_t1_covered - c0 >= 9);
    }
    rv32rec_t1_watch = 0;
    prepare = NULL;
    initial_sr = 0;
    rvc_on = 1;
    t1_table_n = 0;
}

/* Timer reads at constant addresses: counts of timers 1 and 2 and the
   modes in generated code, timer 0's count through the helper. LH, LHU
   and LW, the KUSEG, KSEG0 and KSEG1 windows, rates 0, 1, 8 and a line
   rate, counts past 0xffff, modes with bits 11 and 12 set (a read
   clears them). Compared with the interpreter, with the timers' state
   after the run. */
static Rcnt rc_init[4], rc_expected[4];
static int rc_runs;
static u32 rc_page = 0x1f80;

static void rc_prepare(void)
{
    if (rc_runs++ & 1)
        memcpy(rc_expected, rcnts, sizeof(rcnts[0]) * 4);
    memcpy(rcnts, rc_init, sizeof(rcnts[0]) * 4);
    psxRegs.GPR.r[8] = rc_page << 16;
    psxRegs.GPR.r[9] = 0x9f800000;
    psxRegs.GPR.r[10] = 0xbf800000;
    psxHu32ref(0x1070) = SWAP32(0x87654321);
    psxHu32ref(0x1074) = SWAP32(0x12345678);
}

static void check_timer_reads(void)
{
    static const u32 rates[][3] = { {1, 1, 1}, {1, 2172, 8}, {0, 0, 0}, {5, 3413, 8} };
    /* lui t0/t1/t2 = 1f80, 9f80, bf80 (r8-r10) in the loop: constants end
       at its label */
    const u32 src[] = {
        t1_i(T1_ADDIU, 0, 17, 30),
        /* loop: */
        t1_i(T1_LUI, 0, 8, 0x1f80), t1_i(T1_LUI, 0, 9, 0x9f80), t1_i(T1_LUI, 0, 10, 0xbf80),
        t1_i(T1_LHU, 8, 11, 0x1120), t1_i(T1_LHU, 9, 12, 0x1124), t1_i(T1_LW, 10, 13, 0x1110),
        t1_addu(4, 4, 11), t1_addu(4, 4, 12), t1_addu(4, 4, 13),
        t1_i(T1_LH, 8, 14, 0x1120), t1_i(T1_LH, 8, 15, 0x1114), t1_i(T1_LW, 9, 24, 0x1124),
        t1_addu(4, 4, 14), t1_addu(4, 4, 15), t1_addu(4, 4, 24),
        t1_i(T1_LHU, 10, 25, 0x1104), t1_i(T1_LHU, 8, 3, 0x1100), t1_i(T1_LH, 8, 2, 0x1110),
        t1_addu(4, 4, 25), t1_addu(4, 4, 3), t1_addu(4, 4, 2),
        t1_i(T1_ADDIU, 17, 17, -1), t1_i(0x05, 17, 0, 1 - 24), 0,
        0x1000ffff, 0,
    };

    for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++)
        for (unsigned on = 0; on < 2; on++) {
            memset(rc_init, 0, sizeof(rc_init));
            for (unsigned i = 0; i < 3; i++) {
                rc_init[i].rate = rates[r][i];
                rc_init[i].mode = 0x1858 + i;
                /* counts start near 0xffff (rate 1) */
                rc_init[i].cycleStart = (u32)-(0xffe0 * (rates[r][i] > 1 ? rates[r][i] : 1)) + 7 * i;
            }
            rc_runs = 0;
            rcnt_on = on;
            prepare = rc_prepare;
            stop_cycle = 3000;
            helper_calls = 0;
            check_program(src, sizeof(src) / 4, 0x80010000, 0);
            prepare = NULL;
            assert(rc_runs == 2);
            assert(!memcmp(rcnts, rc_expected, sizeof(rcnts[0]) * 4));
            /* Mode bits 11 and 12 were cleared by the first reads */
            assert(!(rcnts[2].mode & 0x1800) && !(rcnts[1].mode & 0x1800));
            /* With env.rcnts, timer 0's count is the only helper read */
            assert(on ? helper_calls == 30 : helper_calls == 30 * 9);
        }
    rcnt_on = 1;
    for (unsigned r = 0; r < sizeof(rates) / sizeof(*rates); r++)
    for (unsigned page = 0; page < 3; page++) {
        static const u32 pages[] = {0x1f80, 0x9f80, 0xbf80};
        static const u32 ops[] = {0x24, 0x25, 0x23};
        static const u32 offs[] = {0x1070, 0x1071, 0x1072, 0x1074, 0x1075,
            0x1104, 0x1105, 0x1110, 0x1111, 0x1114, 0x1115, 0x1120, 0x1121,
            0x1124, 0x1125};
        u32 dynamic[192];
        unsigned n = 0;

        rc_page = pages[page];
        for (unsigned i = 0; i < 3; i++) {
            rc_init[i].rate = rates[r][i];
            rc_init[i].mode = 0x98d8 + i;
            rc_init[i].cycleStart = -(0xffe0 * (rates[r][i] > 1 ? rates[r][i] : 1));
        }
        for (unsigned k = 0; k < sizeof(ops) / sizeof(*ops); k++)
        for (unsigned a = 0; a < sizeof(offs) / sizeof(*offs); a++) {
            if (k >= 1 && (offs[a] & (k == 2 ? 3 : 1)))
                continue;
            dynamic[n++] = t1_i(ops[k], 8, 11, offs[a]);
            dynamic[n++] = 0;
            dynamic[n++] = t1_addu(4, 4, 11);
        }
        dynamic[n++] = 0x1000ffff;
        dynamic[n++] = 0;
        rc_runs = 0;
        prepare = rc_prepare;
        stop_cycle = 1000;
        helper_calls = 0;
        check_program(dynamic, n, 0x80010000, 0);
        prepare = NULL;
        assert(rc_runs == 2 && !memcmp(rcnts, rc_expected, sizeof(rcnts[0]) * 4));
        assert(helper_calls == 0);
    }
    rc_page = 0x1f80;
}

static void check_t1_cop2(void)
{
    static const u32 bases[] = { 0x80031000, 0x00031100, 0x1f800100, 0x80031200,
        0xa0031300, IO_TIMER, 0x9f800200, 0x80031400 };
    const u32 n = sizeof(bases) / sizeof(bases[0]);
    u32 src[56], k = 0, loop, covered = rv32rec_t1_covered;
    u32 save = ram_addr;

    src[k++] = t1_i(T1_LUI, 0, 16, 0x8003);
    src[k++] = t1_i(T1_ADDIU, 0, 17, n);
    src[k++] = t1_i(T1_LUI, 0, 5, 0x8001);
    loop = k;
    src[k++] = t1_i(T1_LW, 16, 4, 0);
    src[k++] = t1_i(T1_ADDIU, 16, 16, 4);
    src[k++] = t1_i(0x32, 4, 0, 0);         /* lwc2 vxy0, 0(a0) */
    src[k++] = t1_i(0x32, 4, 1, 4);         /* lwc2 vz0, 4(a0) */
    src[k++] = RTPS;
    src[k++] = t1_i(0x32, 4, 9, 8);         /* lwc2 ir1, 8(a0) */
    src[k++] = t1_i(0x32, 4, 10, 12);
    src[k++] = t1_i(0x3a, 4, 14, 16);       /* swc2 sxy2, 16(a0) */
    src[k++] = t1_i(0x3a, 4, 1, 20);        /* swc2 vz0, 20(a0): the loads reach memory */
    src[k++] = t1_i(0x3a, 4, 10, 32);
    src[k++] = t1_i(0x3a, 4, 7, 48);        /* otz: unsigned read */
    src[k++] = t1_i(0x32, 4, 30, 36);       /* lzcs: sets lzcr */
    src[k++] = t1_i(0x32, 4, 31, 40);       /* lzcr: the write is ignored */
    src[k++] = t1_i(0x3a, 4, 30, 44);
    src[k++] = t1_i(0x3a, 4, 31, 52);
    src[k++] = t1_i(0x3a, 4, 29, 56);       /* orgb from ir1-3: the helper */
    src[k++] = t1_i(T1_LW, 4, 8, 16);
    src[k++] = t1_addu(2, 2, 8);
    src[k++] = t1_i(T1_SW, 4, 8, 24);
    src[k++] = t1_i(0x3a, 4, 15, 28);       /* sxyp: the helper */
    src[k++] = t1_i(0x32, 4, 15, 4);        /* lwc2 sxyp pushes, inline */
    src[k++] = t1_i(T1_LW, 4, 9, 4);        /* the fact holds after helpers */
    src[k++] = t1_addu(2, 2, 9);
    src[k++] = t1_i(0x3a, 5, 9, 0x100);     /* code page: the helper */
    src[k++] = t1_i(0x3a, 5, 10, 0x104);
    src[k++] = t1_i(T1_ADDIU, 17, 17, -1);
    src[k] = t1_i(0x05, 17, 0, loop - (k + 1));
    k++;
    src[k++] = 0;
    src[k++] = 0x1000ffff;
    src[k++] = 0;
    t1_table = bases;
    t1_table_n = n;
    initial_sr = 0x40000000;	/* COP2 usable */
    rv32rec_t1_on = 1;
    /* RAM on a page (SWC2 covered) and not (LWC2 only); RVC on and off;
       a small slow cap; T1 off when slow paths are built */
    for (unsigned m = 0; m < 2 * 2 * 3; m++) {
        ram_addr = m & 1 ? 0x60000484 : 0x60000000;
        rvc_on = !(m & 2);
        rv32rec_slows_cap = m / 4 == 1 ? 6 : 2 * RV32REC_BLOCK_INSNS;
        build_hook = m / 4 == 2 ? t1_build_off : NULL;
        t1_data();
        prepare = t1_prepare_cop2;
        stop_cycle = 4000;
        check_program(src, k, 0x80010000, 0);
    }
    rv32rec_slows_cap = 2 * RV32REC_BLOCK_INSNS;
    build_hook = NULL;
    prepare = NULL;
    initial_sr = 0;
    rvc_on = 1;
    assert(psxRegs.GPR.r[17] == 0);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_covered - covered >= 2 * 4);
    t1_table_n = 0;
    ram_addr = save;
}

/* Isolated cache: the NOWRITE page tag fails the RAM guard's tag test and
   the rebuilt block's SWC2 takes the helper (the write is dropped);
   scratchpad stores go through. */
static void t1_prepare_cop2_iso(void)
{
    t1_prepare_iso();
    psxInt.ApplyConfig();
}

static void check_t1_cop2_iso(void)
{
    static const u32 table[] = { 0x80031000, 0x1f800100 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(0x32, 16, 0, 8), t1_i(0x3a, 4, 0, 0), t1_i(0x3a, 4, 0, 4),
        t1_i(0x3a, 5, 0, 0), t1_i(0x3a, 5, 0, 4), t1_i(T1_LW, 4, 9, 0),
        t1_i(T1_LW, 5, 10, 4), 0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    initial_sr = 0x40000000;	/* COP2 usable */
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare_cop2_iso;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    initial_sr = 0;
    assert(rv32rec_t1_fails);
    t1_table_n = 0;
    ram_addr = save;
}

/* An SWC2 into code of the same block (a later ADDIU): the code page fails
   the guard's page tag test, and the rebuilt block runs the new word. */
static void check_t1_cop2_smc(void)
{
    static const u32 table[] = { 0x80010000, 0x24630007 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 4, 0), t1_i(0x32, 16, 0, 4),
        t1_i(T1_LW, 4, 8, 0), t1_i(0x3a, 4, 0, 0x24), t1_i(0x3a, 4, 0, 0x60),
        0, 0, 0, t1_i(T1_ADDIU, 3, 3, 1), 0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    initial_sr = 0x40000000;	/* COP2 usable */
    rv32rec_t1_on = 1;
    t1_data();
    prepare = t1_prepare_cop2;
    stop_cycle = 300;
    rv32rec_t1_fails = 0;
    check_program(src, sizeof(src) / 4, 0x80010000, 0);
    prepare = NULL;
    initial_sr = 0;
    assert(psxRegs.GPR.r[3] == 7 && rv32rec_t1_fails);
    t1_table_n = 0;
    ram_addr = save;
}

/* With few slow entries left the block ends before the next step, and
   runs on in the next block. The stores' displacements are past the T1
   range, so each keeps its slow path; the loads are covered. */
extern unsigned rv32rec_slows_cap;

static void check_t1_slow_cap(void)
{
    static const u32 table[] = { 0x80031000, 0x1f800040 };
    u32 src[48], n = 0;
    u32 save = ram_addr;

    src[n++] = t1_i(T1_LUI, 0, 16, 0x8003);
    src[n++] = t1_i(T1_LW, 16, 4, 0);
    src[n++] = t1_i(T1_LW, 16, 5, 4);
    for (unsigned k = 0; k < 12; k++) {
        src[n++] = t1_i(T1_SW, 4, 8, 0x1000 + 4 * k);
        src[n++] = t1_i(T1_LW, 4 + k % 2, 9, 4 * (k / 2));
        src[n++] = t1_addu(2, 2, 9);
    }
    src[n++] = 0x1000ffff;
    src[n++] = 0;
    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    for (unsigned cap = 6; cap <= 12; cap += 3) {
        unsigned blocks = rec.block_count;

        rv32rec_slows_cap = cap;
        t1_run(src, n, 400);
        /* Forced guard failures leave fewer slow paths. */
        assert(rv32rec_t1_force || rec.block_count - blocks > 2);
    }
    rv32rec_slows_cap = 2 * RV32REC_BLOCK_INSNS;
    t1_table_n = 0;
    ram_addr = save;
}

/* T1 is off when a block's slow path is first built (the failure limit
   tripped after the block was translated): the path still saves the
   live T1 pointers across its helper. */
static unsigned t1_build_offs;

static void t1_build_off(void)
{
    rec.env.t1 = 0;
    t1_build_offs++;
}

static void check_t1_build_off(void)
{
    static const u32 table[] = { 0x80031000, 0x1f800040 };
    const u32 src[] = {
        t1_i(T1_LUI, 0, 16, 0x8003), t1_i(T1_LW, 16, 31, 0), t1_i(T1_LW, 16, 5, 4),
        t1_i(T1_LUI, 0, 20, IO_TIMER >> 16), t1_i(T1_ORI, 20, 20, IO_TIMER & 0xffff),
        t1_i(T1_SW, 31, 2, 0), t1_i(T1_SW, 5, 7, 0),
        t1_i(T1_LW, 20, 10, 0), t1_i(T1_SW, 31, 10, 4), t1_i(T1_SW, 5, 10, 8),
        t1_i(T1_LW, 31, 11, 4), t1_i(T1_LW, 5, 12, 8), t1_addu(2, 11, 12),
        0x1000ffff, 0,
    };
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    t1_table = table;
    t1_table_n = 2;
    for (rvc_on = 1; rvc_on >= 0; rvc_on--) {
        t1_build_offs = 0;
        build_hook = t1_build_off;
        t1_run(src, sizeof(src) / 4, 300);
        build_hook = NULL;
        assert(t1_build_offs > 0);
    }
    rvc_on = 1;
    t1_table_n = 0;
    ram_addr = save;
}

/* Blocks of the maximum length where every access starts or extends a
   fact (one to four bases): each word adds at most a guard and its
   access's slow path, so all words translate. */
static void check_t1_full_block(void)
{
    static u8 out[128 << 10];
    static const u32 forms[][4] = {
        { T1_SW, T1_SW, T1_SW, T1_SW }, { T1_SW, T1_LW, 0x29, T1_LH },
        { 0x28, T1_LBU, T1_SW, T1_LW },
    };
    u32 src[RV32REC_BLOCK_INSNS];
    struct rv32rec_exit exits[RV32REC_MAX_EXITS];
    unsigned words, covered, ne;
    int first;
    u32 save = ram_addr;

    ram_addr = 0x60000000;
    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    rec.env.t1 = 1;
    rec.env.lazy = lazy_on;
    for (unsigned f = 0; f < 12 * 2; f++) {
        unsigned rot = f % 4 + 1;

        rec.env.rvc = f >= 12;
        {
            for (unsigned i = 0; i < RV32REC_BLOCK_INSNS; i++)
                src[i] = t1_i(forms[f / 4 % 3][i & 3], 4 + i / 2 % rot, 8, (i & 1) * 4);
            assert(rv32rec_translate(out, sizeof(out), &rec.env, program_pc, src,
                RV32REC_BLOCK_INSNS, &words, &covered, exits, &ne, &first));
            /* A last load's delay slot is outside the block. */
            assert(words >= RV32REC_BLOCK_INSNS - 1);
        }
    }
    ram_addr = save;
}

/* Eight accesses through one I/O base fail one guard: the block after
   the failed access does not guard the base again. */
static void check_t1_io_run(void)
{
    static const u32 table[] = { IO_TIMER, IO_BUMP };
    u32 src[24], n = 0;

    src[n++] = t1_i(T1_LUI, 0, 16, 0x8003);
    src[n++] = t1_i(T1_LW, 16, 4, 0);
    src[n++] = t1_i(T1_LW, 16, 5, 4);
    for (unsigned k = 0; k < 8; k++)
        src[n++] = t1_i(T1_LW, 4, 8 + k % 4, 0);
    for (unsigned k = 0; k < 8; k++)
        src[n++] = t1_i(T1_SW, 5, 0, 0);
    src[n++] = 0x1000ffff;
    src[n++] = 0;
    t1_table = table;
    t1_table_n = 2;
    t1_run(src, n, 400);
    if (!rv32rec_t1_force)
        assert(rv32rec_t1_fails <= 4);
    t1_table_n = 0;
}

/* A failure as the dispatcher reports it: block p, access q */
static void t1_fail_at(u32 p, u32 q)
{
    rec_t1_fail[0] = p;
    rec_t1_fail[1] = q;
    t1_fail(p, q);
}

/* Whether a first failure at (p, q) uses only empty entries */
static int t1_fail_free(u32 p, u32 q)
{
    u32 word, r = 0;

    if (ram_word(q, &word))
        r = SWAPu32(((u32 *)psxRegs.ptrs.psxM)[word]) >> 21 & 31;
    return rec_t1_count[T1_COUNT_SLOT(p)].block == RV32REC_T1_EMPTY
        && rec_t1_no[RV32REC_T1_SLOT(p, q)].block == RV32REC_T1_EMPTY
        && rec_t1_no[RV32REC_T1_SLOT(q + 4, RV32REC_T1_BASE(r))].block == RV32REC_T1_EMPTY;
}

/* The failure limit counts repeated failures within T1_WINDOW compiles:
   first failures of blocks are free, a block failing again counts, and
   so do blocks that collide in the tables and fail in turn. */
static void check_t1_window(void)
{
    u32 p = 0x80020000, p2, n = 0;

    program_pc = 0x80014000;
    setup_program();
    jit_setup();
    for (u32 b = 0x80040000; n < 40; b += 0x100)
        if (t1_fail_free(b, b + 4)) {
            t1_fail_at(b, b + 4);
            n++;
        }
    assert(!rec_t1_off && !rec_t1_flush_fails);
    flush_all();
    t1_fail_at(p, p + 4);
    assert(!rec_t1_flush_fails);
    for (u32 k = 0; k < T1_FLUSH_FAILS; k++)
        t1_fail_at(p, p + 8 + 4 * k);
    assert(!rec_t1_off && rec_t1_flush_fails == T1_FLUSH_FAILS);
    rec_t1_window = T1_WINDOW - 1;
    {
        u32 word;
        const u32 src[] = { 0x1000ffff, 0 };

        load_words(0x80014000, src, 2);
        assert(ram_word(0x80014000, &word) && compile(0x80014000, word));
    }
    t1_fail_at(p, p + 4);
    assert(!rec_t1_off && rec_t1_flush_fails == 1);
    for (u32 k = 0; k < T1_FLUSH_FAILS; k++)
        t1_fail_at(p, p + 4);
    assert(rec_t1_off);

    /* Two blocks on one count slot failing in turn: each failure restarts
       the other's count. */
    flush_all();
    for (p2 = p + 4; T1_COUNT_SLOT(p2) != T1_COUNT_SLOT(p); p2 += 4)
        ;
    for (n = 0; n < 2 * (T1_FLUSH_FAILS + 2) && !rec_t1_off; n++)
        if (n & 1)
            t1_fail_at(p2, p2 + 4);
        else
            t1_fail_at(p, p + 4);
    assert(rec_t1_off && n == T1_FLUSH_FAILS + 2);

    /* A slot above 63 keeps its block's count: the second failure counts. */
    flush_all();
    for (p2 = p; T1_COUNT_SLOT(p2) < 64; p2 += 4)
        ;
    t1_fail_at(p2, p2 + 4);
    assert(!rec_t1_flush_fails);
    t1_fail_at(p2, p2 + 8);
    assert(rec_t1_flush_fails == 1 && rec_t1_count[T1_COUNT_SLOT(p2)].n == 2);
    flush_all();
    assert(!rec_t1_off && !rec_t1_flush_fails);
}

/* Page-end words with an IRQ raised at cycle spill_irq_when, its event
   due then: the load in a page's last word with its users in the next
   page (old and new values), the branch in a page's last word with its
   slot in the next page's word 0, and that branch while the loop rewrites
   the slot word. run_check() compares each exception (pc, cycle, EPC,
   Cause, SR, registers, load slots) and the end state with the
   interpreter's. */
static u32 spill_irq_at, spill_irq_when, spill_irq_old;

static void spill_irq_prepare(void)
{
    psxRegs.GPR.r[2] = spill_irq_old;
    psxRegs.GPR.r[3] = 0x80020000;
    ((u32 *)(ram + 0x20000))[0] = SWAPu32(!spill_irq_old);
    spill_irq_when = psxRegs.cycle + spill_irq_at;
    set_event(TEST_EVENT, spill_irq_at);
}

static void spill_irq_raise(psxRegisters *regs)
{
    if ((s32)(regs->cycle - spill_irq_when) >= 0)
        psxHu16ref(0x1070) = SWAP16(8);
}

static void spill_irq_due(void)
{
    psxRegs.next_interupt = spill_irq_when;
}

static void check_spill_irq(void)
{
    static const u32 pcs[] = { 0x00010ffc, 0x80010ffc, 0xa0210ffc };
    const u32 load[] = {
        0x8c620000,		/* lw v0, 0(v1): the page's last word */
        0x10400004,		/* beq v0, zero, taken: the old v0 */
        0x00402021,		/* addu a0, v0, zero: the new v0 */
        0x2405000b,		/* addiu a1, zero, 11 */
        0x10000002, 0,
        0x24050016,		/* taken: addiu a1, zero, 22 */
        0x1000ffff, 0,
    };
    const u32 branch[] = {
        0x24110003,		/* addiu s1, zero, 3 */
        0x2631ffff,		/* loop: addiu s1, s1, -1 */
        0x1620fffe,		/* bne s1, zero, loop: the page's last word */
        0x24840001,		/* addiu a0, a0, 1: the next page's word 0 */
        0x1000ffff, 0,
    };
    const u32 smc[] = {
        0x3c038001,		/* lui v1, 0x8001 */
        0x3c092631,		/* lui t1, 0x2631 */
        0x3529ffff,		/* ori t1, t1, 0xffff: addiu s1, s1, -1 */
        0x2411000c,		/* addiu s1, zero, 12 */
        0xac691000,		/* loop: sw t1, 0x1000(v1) */
        0x1620fffe,		/* bne s1, zero, loop: 80010ffc */
        0x2631fffe,		/* addiu s1, s1, -2: 80011000 */
        0,
        0x1000ffff, 0,
    };
    unsigned cases = 0;

    dma_irq_test = 1;
    initial_sr = 0x401;
    prepare = spill_irq_prepare;
    branch_hook = spill_irq_raise;
    stop_cycle = 600;
    for (unsigned p = 0; p < 3; p++)
    for (spill_irq_old = 0; spill_irq_old < 2; spill_irq_old++)
    for (spill_irq_at = 1; spill_irq_at <= 12; spill_irq_at++) {
        load_words(pcs[p], load, sizeof(load) / 4);
        run_check(pcs[p], ~0u, spill_irq_due);
        assert(exception_calls == 1);
        load_words(pcs[p] - 8, branch, sizeof(branch) / 4);
        run_check(pcs[p] - 8, ~0u, spill_irq_due);
        assert(exception_calls == 1);
        cases += 2;
    }
    spill_irq_old = 0;
    for (spill_irq_at = 1; spill_irq_at <= 40; spill_irq_at++) {
        load_words(0x80010fe8, smc, sizeof(smc) / 4);
        run_check(0x80010fe8, ~0u, spill_irq_due);
        assert(exception_calls == 1);
        cases++;
    }
    assert(cases == 3 * 2 * 12 * 2 + 40);
    dma_irq_test = 0;
    initial_sr = 0;
    prepare = NULL;
    branch_hook = NULL;
}

static void link_counts_check(void);

/* Link record shortage (RV32REC_LINKS small). The records come from
   real compiles: an old region (1) with no record or one, then jump
   blocks in region 2 until the table is full, then the cursor goes to
   region 0 (or all of it in the cursor region). */
static void link_seed(unsigned old_links, int cursor_only, int data)
{
    const u32 jump[] = {ADDIU(2, 2, 1), 0x08078000, 0};
    const u32 indirect[] = {JR(25), 0};

    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    if (data)
        data_on();
    rec.region_size = 768 << 10;
    flush_all();
    /* The data region, when on, is not a code region */
    assert(code_regions() >= 3);
    if (!cursor_only) {
        cursor_set(rec.region_first[1]);
        load_words(0x80010000, old_links ? jump : indirect, old_links ? 3 : 2);
        compile_at(0x80010000);
        assert(rec.link_n == old_links);
        cursor_set(rec.region_first[2]);
    }
    for (unsigned k = old_links; rec.link_n < LINKS; k++) {
        u32 pc = 0x80020000 + 32 * k, before = rec.link_n;

        load_words(pc, jump, 3);
        compile_at(pc);
        assert(rec.link_n == before + 1);
    }
    assert(rec.link_n == LINKS && !rec.link_short);
    if (!cursor_only)
        cursor_set(rec.region_first[0]);
    link_counts_check();
    regions_check();
}

/* The records of block id: every exit has one */
static unsigned link_outs(u32 id)
{
    unsigned n = 0;

    for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next)
        n++;
    return n;
}

/* rec.region_links matches the records of the owners in each region */
static void link_counts_check(void)
{
    u32 count[REGIONS_MAX] = {0}, total = 0;

    for (u32 id = 1; id < rec.span_count; id++)
        if (rec.spans[id].kind != SP_FREE)
            for (u32 i = rec.spans[id].out; i != NO_OUT; i = rec.links[i].out_next) {
                assert(rec.links[i].owner == id);
                count[rec.spans[id].region]++;
                total++;
            }
    assert(total == rec.link_n);
    for (u32 r = 0; r < REGIONS_MAX; r++)
        assert(count[r] == region_links()[r]);
}

static void link_case_end(void)
{
    link_counts_check();
    regions_check();
    jit_free();
    psxInt.Shutdown();
}

/* Built through block_at() or run_step() when the table is full: the
   recovery frees records first, so no exit is lost. */
static void check_link_recover(const char *name)
{
    const u32 branch[] = {BEQ(2, 3, 127), 0, ADDIU(2, 2, 1), 0x08078000, 0};
    const u32 pc = 0x80014000;
    int step = !strcmp(name, "step_only");
    u32 full;

    link_seed(!strcmp(name, "one_link"), !strcmp(name, "cursor_only"), 0);
    full = rec.link_full_n;
    load_words(pc, branch, 5);
    psxRegs.pc = pc;
    if (step) {
        psxRegs.dloadReg[0] = 8;
        psxRegs.dloadVal[0] = 1;
        run_step(&psxRegs);
        psxRegs.dloadReg[0] = psxRegs.dloadReg[1] = 0;
    } else
        assert(block_at(&psxRegs));
    assert(rec.link_full_n == full && rec.link_recovers == 1);
    assert(LINKS - rec.link_n >= RV32REC_MAX_EXITS);
    if (!strcmp(name, "cursor_only"))
        assert(!rec.link_retires);
    else if (!step)
        assert(rec.link_retires && link_outs(span_at(find_block(pc) - rec.code)) >= 2);
    link_case_end();
}

/* A block whose exits found no record is retired by the next recovery
   (also when it went dormant first); built again, it has its records.
   A flush forgets the lost owners. */
static void check_link_lost(void)
{
    const u32 branch[] = {BEQ(2, 3, 127), 0, ADDIU(2, 2, 1), 0x08078000, 0};
    const u32 pc = 0x80014000;
    u32 id;

    for (int mode = 0; mode < 3; mode++) {
        link_seed(0, 0, mode == 1);
        load_words(pc, branch, 5);
        compile_at(pc);
        id = span_at(find_block(pc) - rec.code);
        assert(rec.link_short && rec.link_lost_n == 1 && !link_outs(id));
        if (mode == 2) {
            flush_all();
            assert(!rec.link_short && !rec.link_lost_n && !rec.link_n);
            for (u32 r = 0; r < REGIONS_MAX; r++)
                assert(!region_links()[r]);
            link_case_end();
            continue;
        }
        if (mode == 1) {
            rec_clear(pc, 4);
            assert(rec.spans[id].kind == SP_DORMANT);
        }
        psxRegs.pc = 0x80010000;
        block_at(&psxRegs);
        assert(!rec.link_short && rec.link_retires && !find_block(pc));
        assert(rec.spans[id].kind != SP_DORMANT && rec.spans[id].kind != SP_BLOCK);
        if (mode == 1)
            load_words(pc, branch, 5);
        psxRegs.pc = pc;
        assert(block_at(&psxRegs));
        assert(link_outs(span_at(find_block(pc) - rec.code)) >= 2 && !rec.revivals);
        if (mode == 1)
            data_off();
        link_case_end();
    }
}

/* Records spread over regions of 40 each and the cursor's: one region's
   worth is not enough; the recovery goes on until RV32REC_MAX_EXITS are
   free (here through a flush, as the rest is the cursor's). */
static void check_link_dense(void)
{
    const u32 jump[] = {ADDIU(2, 2, 1), 0x08078000, 0};
    unsigned k = 0;

    program_pc = 0x80010000;
    setup_program();
    jit_setup();
    rec.region_size = 768 << 10;
    flush_all();
    assert(code_regions() == 4);
    for (u32 r = 1; r <= 4 && rec.link_n < LINKS; r++) {
        cursor_set(rec.region_first[r % 4]);
        for (unsigned n = 0; (r < 4 ? n < 40 : 1) && rec.link_n < LINKS; n++, k++) {
            load_words(0x80020000 + 32 * k, jump, 3);
            compile_at(0x80020000 + 32 * k);
        }
    }
    assert(rec.link_n == LINKS && rec.region == 0 && !rec.link_short);
    retire(span_at(find_block(0x80020000) - rec.code), 0);
    drain();
    assert(LINKS - rec.link_n < RV32REC_MAX_EXITS && LINKS / 8 < RV32REC_MAX_EXITS);
    psxRegs.pc = 0x80010000;
    block_at(&psxRegs);
    assert(rec.link_recovers == 1 && LINKS - rec.link_n >= RV32REC_MAX_EXITS);
    link_case_end();
}

static u8 *link_jrc_desc(u32 pc, struct rv32rec_jrc *d)
{
    u8 *body = find_block(pc), *desc = NULL;
    assert(body);
    u8 *start = body - RV32REC_BODY - BLOCK_FIRST - SIZE_WORD;
    for (u8 *p = body; p + sizeof(*d) <= start + *(u32 *)start; p += 2) {
        memcpy(d, p, sizeof(*d));
        if (d->pc == pc && d->ways == 1 && d->gate && d->gate <= p - start
            && d->way[0] && d->way[0] <= p - start) {
            assert(!desc);
            desc = p;
        }
    }
    assert(desc);
    memcpy(d, desc, sizeof(*d));
    return desc;
}

/* A JR ra way that gets no record stays unfilled and its gate shut;
   after the recovery the source is built again and the way fills and
   links. */
static void check_link_jrc(void)
{
    const u32 srcpc = 0x80010000, dstpc = 0x80012000;
    const u32 src[] = {ADDIU(2, 2, 1), JR(31), 0};
    const u32 dst[] = {ADDIU(3, 3, 1), JUMP(0x801e0000), 0};
    struct rv32rec_jrc d;
    program_pc = srcpc;
    jrc_ways = 1;
    setup_program();
    jit_setup();
    rec.region_size = 768 << 10;
    flush_all();
    load_words(srcpc, src, 3);
    load_words(dstpc, dst, 3);
    compile_at(srcpc);
    compile_at(dstpc);
    assert(rec.link_n == 1);
    cursor_set(rec.region_first[2]);
    for (unsigned k = 0; rec.link_n < LINKS; k++) {
        u32 pc = 0x80020000 + 32 * k;
        load_words(pc, dst, 3);
        compile_at(pc);
    }
    cursor_set(rec.region_first[0]);
    u8 *desc = link_jrc_desc(srcpc, &d);
    u32 gate = rd32(desc - d.gate), full = rec.link_full_n;
    assert(!d.filled && !rec.link_short);
    jrc_train(code_addr(desc), dstpc);
    memcpy(&d, desc, sizeof(d));
    assert(!d.filled && gate == rd32(desc - d.gate));
    assert(rec.link_full_n == full + 1 && rec.link_short && rec.link_lost_n == 1);
    psxRegs.pc = srcpc;
    assert(block_at(&psxRegs) && !rec.link_short);
    desc = link_jrc_desc(srcpc, &d);
    assert(!d.filled && find_block(dstpc));
    jrc_train(code_addr(desc), dstpc);
    memcpy(&d, desc, sizeof(d));
    assert(d.filled == 1 && rec.link_full_n == full + 1);
    u32 owner = span_at(find_block(srcpc) - rec.code);
    struct link *l = out_link(owner, dstpc);
    assert(l && l->linked);
    link_case_end();
}

/* A failed publication during a recovery stops it at once and keeps
   rec.failed; the flush then clears the lost owners. */
static void check_link_publish_fail(void)
{
    const u32 victim = 0x80020000, source = 0x80014000, lost = 0x80016000;
    const u32 src[] = {ADDIU(3, 3, 1), JUMP(victim), 0};
    const u32 bad[] = {BEQ(2, 3, 127), 0, JUMP(victim), 0};
    link_seed(0, 0, 0);
    retire(span_at(find_block(victim + 32) - rec.code), 0);
    drain();
    load_words(source, src, 3);
    compile_at(source);
    assert(rec.link_n == LINKS && links_to(victim) == 1);
    load_words(lost, bad, 4);
    compile_at(lost);
    assert(rec.link_short && rec.link_lost_n);
    psxRegs.pc = source;
    publish_left = 1;
    pub_calls = pub_after_fail = 0;
    assert(!block_at(&psxRegs));
    assert(rec.failed && publish_failed && pub_calls == 1 && !pub_after_fail);
    assert(rec.link_short && rec.link_lost_n);
    link_counts_check();
    pub_calls = 0;
    link_recover();
    assert(!pub_calls);
    publish_left = 0;
    flush_all();
    assert(rec.failed && !rec.link_short && !rec.link_lost_n && !rec.link_lost_over && !rec.link_n);
    link_counts_check();
    publish_failed = 0;
    link_case_end();
}

/* Two step blocks that run each other with no ordinary compile: the
   recovery comes from run_step(); the second pass builds nothing. */
static void check_link_step_loop(void)
{
    const u32 a = 0x80014000, b = 0x80015000;
    const u32 wa[] = {JUMP(b), LW(8, 0, 4)}, wb[] = {JUMP(a), LW(9, 4, 4)};
    int keep;
    link_seed(0, 0, 0);
    load_words(a, wa, 2);
    load_words(b, wb, 2);
    assert(compile_step(a, (a & 0x1fffff) / 4, &keep));
    assert(compile_step(b, (b & 0x1fffff) / 4, &keep));
    assert(rec.link_short && rec.link_lost_n == 2);
    u32 blocks = rec.block_count, full = rec.link_full_n;
    psxRegs.pc = a;
    psxRegs.dloadSel = 0;
    psxRegs.dloadReg[1] = 8;
    psxRegs.dloadVal[1] = 1;
    for (unsigned pass = 0; pass < 2; pass++) {
        u32 compiles = rec.compiles, steps = rec.stats.steps;
        psxRegs.stop = 0;
        stop_cycle = psxRegs.cycle + 20000;
        psxRegs.event_cycles[PSXINT_SIO] = stop_cycle;
        psxRegs.next_interupt = stop_cycle;
        rec_execute(&psxRegs);
        printf("step loop pass %u: compiles %u->%u steps_delta=%u blocks_delta=%u short=%u recoveries=%u\n",
               pass, compiles, rec.compiles, rec.stats.steps - steps,
               rec.block_count - blocks, rec.link_short, rec.link_recovers);
        assert(!rec.link_short && rec.link_full_n == full && rec.link_recovers == 1);
        assert(rec.block_count == blocks && rec.stats.steps - steps > 1000);
        if (pass)
            assert(rec.compiles == compiles);
    }
    link_case_end();
}

/* An island exit resumes its block only while that block stays the
   one dispatch finds; here the code's own entry invalidates its page and
   changes the next addiu (from the review's owner probe). */
static u32 resume_pc;
static u32 resume_span;

static void resume_invalidate(void)
{
    enter_hook = NULL;
    *(u32 *)(ram + (resume_pc & 0x1fffff) + 16) = 0x24840007;
    rec_clear(resume_pc, 1);
    assert(rec.spans[resume_span].kind == SP_DORMANT);
}

static u32 resume_trial(int inval, int try_resume)
{
    const u32 src[] = {0x24420001, 0x14400002, 0, 0x24630001,
        0x24840001, 0, 0x1000ffff, 0};
    unsigned long long n = rec_resumes;
    u8 *body;

    program_pc = resume_pc = 0x80010000;
    stop_cycle = 1000;
    load_words(program_pc, src, sizeof(src) / sizeof(src[0]));
    setup_program();
    jit_setup();
    data_on();
    psxRegs.GPR.r[2] = 0;
    body = block_at(&psxRegs);
    resume_span = span_at(body - rec.code);
    assert(rec.spans[resume_span].kind == SP_BLOCK);
    psxRegs.next_interupt = 1;
    enter_hook = inval ? resume_invalidate : NULL;
    run_code(&psxRegs, body, NULL);
    if (try_resume && resume_ok(&psxRegs)) {
        rec_resumes++;
        run_block(&psxRegs, rec.code + rv32rec_resume_body);
    } else {
        resume.valid = 0;
        run_block(&psxRegs, block_at(&psxRegs));
    }
    /* A resume happens exactly when nothing invalidated the block */
    assert((rec_resumes != n) == (try_resume && !inval));
    psxInt.Shutdown();
    return psxRegs.GPR.r[4];
}

/* Resume controls: an island exit that may resume, then one change that
   must make it fall back to dispatch */
static void resume_exit(int due_at_entry)
{
    const u32 src[] = {0x24420001, 0x14400002, 0, 0x24630001,
        0x24840001, 0, 0x1000ffff, 0};
    u8 *body;

    program_pc = resume_pc = 0x80010000;
    stop_cycle = 1000;
    load_words(program_pc, src, sizeof(src) / sizeof(src[0]));
    setup_program();
    jit_setup();
    data_on();
    psxRegs.GPR.r[2] = 0;
    body = block_at(&psxRegs);
    resume_span = span_at(body - rec.code);
    psxRegs.next_interupt = due_at_entry ? psxRegs.cycle : 1;
    enter_hook = NULL;
    /* due_at_entry: in at the head check, as a link after a branch */
    run_code(&psxRegs, due_at_entry ? body - RV32REC_BODY + RV32REC_CHECK : body, NULL);
}

static void resume_ctl_gpr(void) { psxRegs.GPR.r[3] ^= 1; }
static void resume_ctl_lo(void) { psxRegs.GPR.r[32]++; }
static void resume_ctl_hi(void) { psxRegs.GPR.r[33]++; }
static void resume_ctl_pc(void) { psxRegs.pc += 4; }
static void resume_ctl_load0(void) { psxRegs.dloadReg[0] = 3; }
static void resume_ctl_load1(void) { psxRegs.dloadReg[1] = 3; }
static void resume_ctl_cycle(void) { psxRegs.cycle++; }
static void resume_ctl_sub(void) { psxRegs.subCycle ^= 1; }
static void resume_ctl_step(void) { psxRegs.subCycleStep++; }
static void resume_ctl_gte(void) { psxRegs.gteBusyCycle++; }
static void resume_ctl_md(void) { psxRegs.muldivBusyCycle++; }
static void resume_ctl_stop(void) { psxRegs.stop = 1; }
static void resume_ctl_depth(void) { rec_depth = 1; }
static void resume_ctl_callback(void) { rec_callback = 1; }
static void resume_ctl_map(void)
{
    /* The write map of another page changes without a code flush */
    u32 p = 0x100000 / (PAGE_WORDS * 4);

    page_set(p, rec.page_code[p] ^ RV32REC_PAGE_NOWRITE);
}
static void resume_ctl_isolate(void) { rec_notify(R3000ACPU_NOTIFY_CACHE_ISOLATED, NULL); }
static void resume_ctl_rebuilt(void)
{
    /* The block's page is invalidated and dispatch builds a new block
       at the resume pc; the old span stays dormant (no reuse of its
       address or generation) */
    rec_clear(resume_pc, 1);
    drain();
    assert(rec.spans[resume_span].kind == SP_DORMANT);
    assert(block_at(&psxRegs));
}

/* Blocks leaving dispatch after the exit: the island's own (retire,
   dormant, retire and free) or another one's; each changes only the epoch */
static void resume_ctl_retire(void) { retire(resume_span, 0); }
static void resume_ctl_dormant(void)
{
    dormant(resume_span);
    assert(rec.spans[resume_span].kind == SP_DORMANT || rec.spans[resume_span].kind == SP_DEAD);
}
static void resume_ctl_free(void)
{
    retire(resume_span, 0);
    drain();
}
static void resume_ctl_other(void)
{
    /* A block elsewhere, built and retired after the exit */
    static const u32 o[] = {0x24a50001, 0x03e00008, 0};
    u32 pc = psxRegs.pc, word;

    load_words(0x80014000, o, 3);
    psxRegs.pc = 0x80014000;
    assert(block_at(&psxRegs));
    psxRegs.pc = pc;
    resume.epoch = rec_epoch;
    assert(ram_word(0x80014000, &word));
    retire(span_at(rec.blocks[word] - rec.code_addr), 0);
}
static void resume_ctl_flush(void) { flush_all(); }

static void check_resume_controls(void)
{
    static const struct { const char *name; void (*change)(void); } c[] = {
        {"pc", resume_ctl_pc},
        {"load0", resume_ctl_load0}, {"load1", resume_ctl_load1}, {"cycle", resume_ctl_cycle},
        {"subcycle", resume_ctl_sub}, {"step", resume_ctl_step}, {"gte busy", resume_ctl_gte},
        {"md busy", resume_ctl_md}, {"stop", resume_ctl_stop}, {"depth", resume_ctl_depth},
        {"callback", resume_ctl_callback}, {"write map", resume_ctl_map},
        {"isolate", resume_ctl_isolate}, {"rebuilt", resume_ctl_rebuilt},
    };

    for (unsigned k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
        resume_exit(0);
        if (!resume_ok(&psxRegs)) {
            fprintf(stderr, "resume %s: no resume before the change\n", c[k].name);
            abort();
        }
        c[k].change();
        if (resume_ok(&psxRegs)) {
            fprintf(stderr, "resume %s: resume after the change\n", c[k].name);
            abort();
        }
        rec_depth = 0;
        rec_callback = 0;
        resume.valid = 0;
        psxInt.Shutdown();
    }
    /* GPR, LO and HI are not resume conditions: no C on the way changes them
       (resume_ok() relies on it). A change it rules out is caught by the
       test builds' watch, not refused. */
    {
        static void (*const broken[])(void) = { resume_ctl_gpr, resume_ctl_lo, resume_ctl_hi };

        for (unsigned k = 0; k < 3; k++) {
            unsigned n = rv32rec_resume_watch_breaks;

            resume_exit(0);
            broken[k]();
            rv32rec_resume_watch_expect = 1;
            if (!resume_ok(&psxRegs) || rv32rec_resume_watch_breaks != n + 1) {
                fprintf(stderr, "resume contract watch %u: not caught\n", k);
                abort();
            }
            rv32rec_resume_watch_expect = 0;
            resume.valid = 0;
            psxInt.Shutdown();
        }
    }
    /* A due exit from a head check leaves no token */
    resume_exit(1);
    if (resume.valid || psxRegs.pc != resume_pc) {
        fprintf(stderr, "resume head exit: token\n");
        abort();
    }
    psxInt.Shutdown();
    printf("resume controls: %u changes refused, GPR/LO/HI contract watch, head exit without token\n",
        (unsigned)(sizeof(c) / sizeof(c[0])));
}

/* A block leaving dispatch after the exit refuses the resume: the
   island's own (retire, dormant, retire and free), another one, a flush,
   and across the epoch's wrap. Only the epoch changes: the state checks
   pass after each change. */
static void check_resume_removed(void)
{
    static const struct { const char *name; void (*change)(void); } c[] = {
        {"retire", resume_ctl_retire}, {"dormant", resume_ctl_dormant}, {"free", resume_ctl_free},
        {"other retire", resume_ctl_other}, {"flush", resume_ctl_flush},
    };
    __typeof__(resume) s0;

    for (unsigned k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
        resume_exit(0);
        if (!resume_ok(&psxRegs)) {
            fprintf(stderr, "resume %s: no resume before the change\n", c[k].name);
            abort();
        }
        s0 = resume;
        c[k].change();
        /* Nothing else that the resume compares changed */
        if (psxRegs.pc != s0.pc || psxRegs.cycle != s0.cycle
            || resume_slots()[RV32REC_RESUME_WORDS - 1] != s0.token) {
            fprintf(stderr, "resume %s: state changed\n", c[k].name);
            abort();
        }
        if (resume_ok(&psxRegs) || rec_epoch == s0.epoch) {
            fprintf(stderr, "resume %s: resume after the change (epoch %u/%u)\n", c[k].name, rec_epoch, s0.epoch);
            abort();
        }
        resume.valid = 0;
        psxInt.Shutdown();
    }
    /* The epoch across its wrap */
    for (int removed = 0; removed < 2; removed++) {
        resume_exit(0);
        rec_epoch = resume.epoch = 0xffffffffu;
        if (removed)
            retire(resume_span, 0);
        if (resume_ok(&psxRegs) != !removed || (removed && rec_epoch != 0)) {
            fprintf(stderr, "resume wrap %d: epoch %08x\n", removed, rec_epoch);
            abort();
        }
        resume.valid = 0;
        psxInt.Shutdown();
    }
    printf("resume removed: %u changes refused, epoch wrap\n", (unsigned)(sizeof(c) / sizeof(c[0])));
}

/* A new block in the owner's freed native bytes; the token then
   points into other code, which the epoch refuses */
static void check_resume_reuse(void)
{
    const u32 src[] = {0x24420001, 0x14400002, 0, 0x24630001,
        0x24840001, 0, 0x1000ffff, 0};
    u32 off, id, start, pc, e0;

    resume_exit(0);
    assert(resume_ok(&psxRegs));
    off = resume.token - rec.code_addr;
    start = rec.spans[resume_span].start;
    pc = psxRegs.pc;
    rec_clear(resume_pc, 1);
    retire(resume_span, 0);
    drain();
    e0 = rec_epoch;
    /* The same code elsewhere: a block of the same size */
    load_words(0x80012000, src, sizeof(src) / sizeof(src[0]));
    psxRegs.pc = 0x80012000;
    assert(block_at(&psxRegs));
    psxRegs.pc = pc;
    id = span_at(off);
    fprintf(stderr, "resume reuse: span %u start %u (old %u) pc %08x\n",
        id, id ? rec.spans[id].start : 0, start, id ? rec.spans[id].pc : 0);
    if (!id || rec.spans[id].start != start || rec.spans[id].pc == resume_pc) {
        fprintf(stderr, "resume reuse: the bytes were not reused\n");
        abort();
    }
    /* The token points into the new block; the new translation changes
       the epoch on its own */
    if (rec_epoch == e0 || rec_epoch == resume.epoch) {
        fprintf(stderr, "resume reuse: epoch %u/%u/%u\n", rec_epoch, e0, resume.epoch);
        abort();
    }
    if (resume_ok(&psxRegs)) {
        fprintf(stderr, "resume reuse: resume into the new block\n");
        abort();
    }
    resume.valid = 0;
    psxInt.Shutdown();
}

/* A due exit to the HLE vsync check leaves no token */
static void check_resume_bios(void)
{
    const u32 src[] = {0x24840001, 0x1000fffe, 0};
    u8 *body;
    int ret;

    program_pc = 0x80010000;
    stop_cycle = 1000;
    load_words(program_pc, src, sizeof(src) / sizeof(src[0]));
    setup_program();
    jit_setup();
    data_on();
    psxRegs.biosBranchCheck = program_pc;
    rec.env.bios_check = program_pc;
    body = block_at(&psxRegs);
    psxRegs.next_interupt = 1;
    ret = run_code(&psxRegs, body, NULL);
    if (ret >> 1 != RV32REC_X_DUE || resume.valid || psxRegs.pc != program_pc) {
        fprintf(stderr, "resume bios: ret %d valid %d pc %08x\n", ret >> 1, resume.valid, psxRegs.pc);
        abort();
    }
    psxInt.Shutdown();
    printf("resume bios: due exit to the vsync check, no token\n");
}

static void check_resume_owner(void)
{
    u32 a = resume_trial(1, 0), b = resume_trial(1, 1), c = resume_trial(0, 0), d = resume_trial(0, 1);

    printf("resume owner: invalidated %08x/%08x, kept %08x/%08x\n", a, b, c, d);
    assert(a == b && c == d);
}

extern int rv32rec_relax_long;

/* (gA-c) The destination of the 4-byte conditional branch at p */
static u32 near_dest(const u8 *p)
{
    u32 w = rd32(p);

    assert((w & 0x7f) == 0x63);
    return code_addr(p) + sext((w >> 31 << 12) | (w >> 25 & 0x3f) << 5
        | (w >> 8 & 15) << 1 | (w >> 7 & 1) << 11, 13);
}

/* A taken fused branch from a to t through the linked exit l: returns
   whether the slot ran; the target block b ran */
static int near_run(u32 a, u8 *ba, u8 *b, struct link *l)
{
    u64 ret;

    memset(&psxRegs.GPR, 0, sizeof(psxRegs.GPR));
    psxRegs.GPR.r[2] = 1;
    psxRegs.pc = 0xdeadbeec;
    fix_watch[0] = code_addr(l->slot);
    fix_watch[1] = code_addr(b);
    memset(fix_seen, 0, sizeof(fix_seen));
    ret = sim_run(&psxRegs, ba, 100);
    assert((u32)ret == 2 * RV32REC_X_BRANCH + 1 && psxRegs.pc == a + 0x800);
    assert(fix_seen[1] == 1 && psxRegs.GPR.r[6] == 1 && psxRegs.GPR.r[5] == 1);
    memset(fix_watch, 0, sizeof(fix_watch));
    return fix_seen[0];
}

/* (gA-c) A near target: the fused branch goes there itself while linked;
   an invalidated target, a dormant owner whose target moved out of reach,
   and the revive put it back on the slot. Exits stay as without it. */
static void check_near(void)
{
    /* t is in the input but after the J that ends a's block (a fix
       exit), in the same page */
    const u32 a = 0x80010f00, t = a + 64;
    u32 src[32] = {0x14430000 | 15, ADDIU(5, 5, 1),
        0x08000000 | ((a + 0x800) >> 2 & 0x3ffffff), 0};
    const u32 fin[] = {0x1000ffff, 0};
    int keep = rv32rec_near_on, force = rv32rec_t1_force;
    struct link *l;
    u8 *ba, *bt, *br;
    u32 tid;

    rv32rec_near_on = 1;
    rv32rec_t1_force = 0;
    /* rv32rec_branch_to(): +-4 KiB, the operands and condition kept */
    {
        static const s32 offs[] = {-4098, -4096, -2, 2, 4094, 4096, 4098};

        for (unsigned k = 0; k < sizeof(offs) / sizeof(*offs); k++) {
            u32 bne = 0x00f71463u, v, d;	/* bne a4, a5, +8 */
            u8 buf[4];
            int ok;

            memcpy(buf, &bne, 4);
            ok = rv32rec_branch_to(buf, 0x30001000, 0x30001000 + offs[k], NULL);
            v = rd32(buf);
            d = sext((v >> 31 << 12) | (v >> 25 & 0x3f) << 5 | (v >> 8 & 15) << 1
                | (v >> 7 & 1) << 11, 13);
            assert(ok == (offs[k] >= -4096 && offs[k] < 4096));
            assert((v & 0x01fff07f) == (bne & 0x01fff07f));
            assert(d == (u32)(ok ? offs[k] : 8));
        }
    }
    src[16] = ADDIU(6, 6, 1);
    src[17] = 0x08000000 | ((a + 0x800) >> 2 & 0x3ffffff);
    load_words(a, src, 32);
    load_words(a + 0x800, fin, 2);
    program_pc = a;
    stop_cycle = 10000;
    setup_program();
    jit_setup();
    data_on();
    compile_at(a);
    ba = find_block(a);
    l = find_link(t, 0);
    /* The long forms (RV32REC_TEST_FAR, and every branch long: the
       opposite branch goes over the jump to the slot): nothing is
       recorded and the exit works through the slot */
    if (rv32rec_tail_far || rv32rec_relax_long) {
        unsigned recorded;
        u64 ret;

        assert(ba && l && !l->linked);
        recorded = l->branch;
        compile_at(t);
        bt = find_block(t);
        /* Taken: through the slot to the target */
        assert(bt && l->linked && near_run(a, ba, bt, l));
        /* Not taken: the delay slot, then the J; the target does not run
           (the inverted branch over the jump keeps its +8) */
        memset(&psxRegs.GPR, 0, sizeof(psxRegs.GPR));
        psxRegs.pc = 0xdeadbeec;
        ret = sim_run(&psxRegs, ba, 100);
        assert(psxRegs.GPR.r[6] == 0 && psxRegs.GPR.r[5] == 1);
        assert((u32)ret == 2 * RV32REC_X_BRANCH + 1 && psxRegs.pc == a + 0x800);
        assert(!recorded);
        goto out;
    }
    assert(ba && l && !l->linked && l->branch);
    br = l->slot - l->branch;
    assert(near_dest(br) == code_addr(l->slot));
    /* Linked: the branch reaches the target's body */
    compile_at(t);
    bt = find_block(t);
    assert(bt && l->linked && near_dest(br) == code_addr(bt) && link_leads(l, bt));
    assert(!near_run(a, ba, bt, l));
    /* The target retires (its unlink): back on the slot, unlinked */
    retire(span_at(bt - rec.code), 0);
    drain();
    assert(!find_block(t) && !l->linked && near_dest(br) == code_addr(l->slot));
    compile_at(t);
    bt = find_block(t);
    assert(bt && l->linked && near_dest(br) == code_addr(bt));
    /* Self-modifying code in the page: both sleep and revive as they
       were, the branch still direct */
    rec_clear(t, 1);
    assert(!find_block(a) && !find_block(t) && l->linked);
    compile_at(t);
    compile_at(a);
    assert(find_block(a) == ba && find_block(t) == bt && l->linked && link_leads(l, bt));
    assert(near_dest(br) == code_addr(bt) && !near_run(a, ba, bt, l));
    regions_check();
    /* The owner sleeps; the target goes and comes back out of reach */
    tid = span_at(bt - rec.code);
    rec_clear(a, 1);
    assert(!find_block(a) && l->linked && rec.spans[tid].kind == SP_DORMANT);
    retire(tid, 1);
    drain();
    assert(l->prev == LINK_DETACHED && near_dest(br) == code_addr(bt));
    ((u32 *)ram)[(t & 0x1fffff) / 4] = ADDIU(6, 6, 1) | 0;	/* same word, new build */
    cursor_skip(3 << 19, 0);
    compile_at(t);
    bt = find_block(t);
    assert(bt && (s32)(code_addr(bt) - code_addr(br)) >= 4096);
    compile_at(a);
    assert(find_block(a) == ba && l->linked && link_leads(l, bt));
    assert(near_dest(br) == code_addr(l->slot));
    assert(near_run(a, ba, bt, l));
    /* A failed publication of the branch: the slot is linked and
       published first; the failure stops the code (rec.failed) */
    jit_free();
    setup_program();
    jit_setup();
    compile_at(a);
    l = find_link(t, 0);
    assert(l && l->branch);
    br = l->slot - l->branch;
    publish_failed = 0;
    publish_left = 3;	/* t's block, the slot, the branch */
    compile_at(t);
    assert(publish_failed && rec.failed && stale_code == br && stale_size == 4);
    assert(l->linked && pub_prev == l->slot);
    publish_left = 0;
    publish_failed = 0;
    rec.failed = 0;
out:
    data_off();
    jit_free();
    psxInt.Shutdown();
    rv32rec_near_on = keep;
    rv32rec_t1_force = force;
}

/* GPF through the routine (sf = 1, env.gte_gpf) or the handler, as the
   interpreter: MACs at 0, 4095 and 4096 and below 0 on each component,
   IR0 signs, lm 0 and 1, sf 0 (no routine), RGB FIFO and CODE, random
   cases. The routine writes only when all three MACs are in [0, 4095]. */
struct gpf_case {
    u32 rgbc;
    s16 ir0, ir[3];
    u8 lm, sf;
};

static void gpf_case_emit(const struct gpf_case *c, u32 seed, unsigned k)
{
    static const u8 out[] = { 8, 9, 10, 11, 20, 21, 22, 25, 26, 27 };
    u32 s = seed;

    emit_li(8, c->rgbc);
    emit_word(MTC2(8, 6));
    emit_li(8, (u32)(s32)c->ir0);
    emit_word(MTC2(8, 8));
    for (unsigned j = 0; j < 3; j++) {
        /* High halves of IR stay as they were (MTC2 writes 32 bits) */
        emit_li(8, (u32)(s32)c->ir[j] ^ (gte_rand(&s) & 0x7fff0000u));
        emit_word(MTC2(8, 9 + j));
    }
    for (unsigned r = 20; r <= 22; r++) {
        emit_li(8, gte_rand(&s));
        emit_word(MTC2(8, r));
    }
    emit_li(8, gte_rand(&s));
    emit_word(CTC2(8, 31));
    emit_word(GTE((u32)c->sf << 19 | (u32)c->lm << 10, 0x3d));
    for (unsigned j = 0; j < sizeof(out); j++) {
        /* The last case keeps IR unread: MFC2 writes IR back sign
           extended, so the end state shows the high halves GPF kept */
        if (k == 8 && out[j] >= 9 && out[j] <= 11)
            continue;
        emit_word(MFC2(2, out[j]));
        emit_word(SW(2, 64 * k + 4 * j, 4));
    }
    emit_word(CFC2(2, 31));
    emit_word(SW(2, 64 * k + 4 * sizeof(out), 4));
}

static int gpf_fast(const struct gpf_case *c)
{
    for (unsigned j = 0; j < 3; j++) {
        s32 m = ((s32)c->ir0 * c->ir[j]) >> 12;

        if (m < 0 || m > 4095)
            return 0;
    }
    return c->sf;
}

static void check_gte_gpf(void)
{
    static const struct gpf_case edge[] = {
        {0x20804020, 0x1000, {0, 1, 4095}, 0, 1},
        {0x20804020, 0x1000, {4095, 4095, 4095}, 1, 1},
        {0x00ffffff, 0x1000, {4096, 0, 0}, 0, 1},
        {0x00ffffff, 0x1000, {0, 4096, 0}, 1, 1},
        {0x00ffffff, 0x1000, {0, 0, 4096}, 0, 1},
        {0x11223344, 0x1000, {-1, 0, 0}, 0, 1},
        {0x11223344, 0x1000, {0, -1, 0}, 1, 1},
        {0x11223344, 0x1000, {0, 0, -1}, 1, 1},
        /* MAC 4095 and 4096 from other products */
        {0x00000000, 0x7fff, {0x2000, 0x2001, 0x1fff}, 0, 1},
        {0x00000000, 0x7fff, {0x2001, 0x2000, 0x2000}, 0, 1},
        {0x00000000, -0x8000, {-0x2000, -0x1fff, 0}, 0, 1},
        {0x00000000, -0x8000, {-0x2001, 0, 0}, 1, 1},
        /* negative IR0 and IR: positive products */
        {0xabcdef01, -1, {-1, -0x7fff, -0x8000}, 0, 1},
        {0xabcdef01, -0x1000, {-4095, -4096, 0}, 1, 1},
        /* small negative MAC: -1 >> 12 */
        {0x00808080, 1, {-1, 0, 0}, 0, 1},
        {0x00808080, 0, {0x7fff, -0x8000, 1}, 1, 1},
        /* sf = 0: not the routine */
        {0x00808080, 0x10, {0x10, 0x20, 0x30}, 0, 0},
        {0x00808080, 0x10, {0x10, 0x20, 0x30}, 1, 0},
    };
    enum { EDGES = sizeof(edge) / sizeof(*edge), CASES = 9 * 24 };
    u32 seed = 0x6a09e667;
    unsigned routine = 0, handler = 0, want_routine = 0, want_handler = 0;

    for (unsigned b = 0; b < CASES / 9; b++) {
        disable_stalls = b & 1;
        cop2_n = 0;
        emit_word(LUI(4, 0x8002));
        for (unsigned k = 0; k < 9; k++) {
            unsigned i = 9 * b + k;
            struct gpf_case c;

            if (i < EDGES)
                c = edge[i];
            else {
                c.rgbc = gte_rand(&seed);
                c.ir0 = gte_rand(&seed) % 2 ? (s16)gte_rand(&seed) : (s16)rtps_pick(&seed, 0, 0x1000);
                for (unsigned j = 0; j < 3; j++)
                    c.ir[j] = gte_rand(&seed) % 3 ? (s16)rtps_pick(&seed, 0, 0x1000)
                        : (s16)gte_rand(&seed);
                c.lm = gte_rand(&seed) % 2;
                c.sf = gte_rand(&seed) % 8 != 0;
            }
            gpf_case_emit(&c, gte_rand(&seed), k);
            if (c.sf && gpf_on) {
                want_routine++;
                want_handler += !gpf_fast(&c);
            }
        }
        stop_cycle = 60000;
        contract_calls[RV32_CALL_GPF] = 0;
        assert(run_gte(NULL, 0) == 9);
        routine += contract_calls[RV32_CALL_GPF];
        handler += gpf_handler_calls;
    }
    disable_stalls = 0;
    printf("gpf: %u commands, %u in the routine, %u of them through the handler\n", CASES,
        routine, handler);
    assert(routine == want_routine && handler == want_handler);
    assert(!gpf_on || (routine > 0 && handler > 0 && handler < routine));
}

/* N4a (struct rv32rec_tick), representation only: the counterexamples of
   the earlier clock reviews (jit-cycle-c1-aux, K5) as runs. Each program
   runs with ticks off and on; both match the interpreter (run_check(),
   also the cycle and subCycle of every I/O access), and the two JIT runs
   make the same dispatcher entries, exit reasons, helper and stall_add
   calls. */
static u32 tick_cycle0, tick_sub0, tick_md, tick_gte;
static struct io_access tick_io[64];
static unsigned tick_io_n;

static void prepare_tick(void)
{
    /* COP2 usable (initial_sr): as prepare_cop2() */
    if (initial_sr)
        psxInt.ApplyConfig();
    psxRegs.cycle = psxRegs.psxNextsCounter = tick_cycle0;
    psxRegs.subCycle = tick_sub0;
    psxRegs.muldivBusyCycle = tick_cycle0 + tick_md;
    psxRegs.gteBusyCycle = tick_cycle0 + tick_gte;
}

/* Before the JIT run: the interpreter's I/O log, then a fresh one */
static void tick_before(void)
{
    memcpy(tick_io, io_log, sizeof(tick_io));
    tick_io_n = io_n;
    io_n = 0;
    memset(&rec.stats, 0, sizeof(rec.stats));
    helper_calls = stall_add_calls = 0;
}

struct tick_obs {
    __typeof__(rec.stats.enters) enters;
    __typeof__(rec.stats.reason) reason;
    unsigned helpers, stalls;
};

/* Runs src at 0x80010000 from cycle tick_cycle0 + subCycle tick_sub0
   until stop; with ticks off, then on (tick: the run uses them) */
static void tick_pair(const u32 *src, unsigned count, u32 stop, int tick)
{
    struct tick_obs o[2];
    int keep = rv32rec_tick_on;

    for (int t = 0; t < 2; t++) {
        rv32rec_tick_on = t ? tick_mode : 0;
        load_words(0x80010000, src, count);
        prepare = prepare_tick;
        stop_cycle = tick_cycle0 + stop;
        io_logging = 1;
        io_n = 0;
        run_check(0x80010000, 0, tick_before);
        io_logging = 0;
        prepare = NULL;
        assert(rec.env.tick == (t && tick));
        assert(io_n == tick_io_n && !memcmp(io_log, tick_io, io_n * sizeof(*io_log)));
        o[t].enters = rec.stats.enters;
        memcpy(o[t].reason, rec.stats.reason, sizeof(o[t].reason));
        o[t].helpers = helper_calls;
        o[t].stalls = stall_add_calls;
    }
    /* With stalls added to s3, blocks add them in line */
    assert(o[0].enters == o[1].enters && o[0].helpers == o[1].helpers
           && (o[0].stalls == o[1].stalls || tick_mode > 1));
    assert(!memcmp(o[0].reason, o[1].reason, sizeof(o[0].reason)));
    rv32rec_tick_on = keep;
}

/* The arithmetic of struct rv32rec_tick against instruction counts: the
   clock after n instructions, the helpers' add and remove, the due test
   against budget() and the busy thresholds (enter()) */
static void tick_model(void)
{
    static const u32 steps[] = {0x8000, 0x10000, 0x14000, 0x1c000, 0x20000, 0x28000,
                                0x38000, 0x400000};
    static const u32 subs[] = {0, 1, 0x3fff, 0x4000, 0x7fff, 0x8000, 0xc000, 0xffff};
    static const s32 dists[] = {-3, 0, 1, 2, 3, 100, 0x7ffe, 0x7fff, 0x8000, 100000};
    static const s32 aheads[] = {-5, -1, 0, 1, 7, 37, 44, 45, 0x7ffe, 0x7fff};
    u32 seed = 0x4e344131;

    for (unsigned i = 0; i < sizeof(steps) / sizeof(*steps); i++)
    for (unsigned j = 0; j < sizeof(subs) / sizeof(*subs) + 4; j++) {
        u32 step = steps[i], sub, a, st, cyc;

        seed = seed * 1103515245u + 12345u;
        sub = j < sizeof(subs) / sizeof(*subs) ? subs[j] : seed >> 16;
        cyc = j & 1 ? 0xfffff000u + (seed & 0xfff) : seed;
        psxRegs.subCycleStep = step;
        env_step(step);
        assert(rec_tick.on && rec.env.tick && rec_tick.st << rec_tick.q == step);
        psxRegs.subCycle = sub;
        psxRegs.cycle = cyc;
        a = tick_s3(&psxRegs);
        st = rec_tick.st;
        for (u32 n = 0; n < 40000; n = n < 300 ? n + 1 : n * 3 / 2) {
            psxRegisters c = psxRegs, t = psxRegs;
            s32 d = s3_rel(&psxRegs, a + n * st);

            /* The clock after n instructions, and back */
            rec_tick.on = 0;
            add_insns(&c, n);
            rec_tick.on = 1;
            add_units(&t, d);
            assert(c.cycle == t.cycle && c.subCycle == t.subCycle);
            add_units(&t, -d);
            assert(t.cycle == psxRegs.cycle && t.subCycle == psxRegs.subCycle);
            /* An integer stall in between keeps the phase */
            add_units(&t, d);
            t.cycle += 10;
            add_units(&t, -d);
            assert(t.cycle == psxRegs.cycle + 10 && t.subCycle == psxRegs.subCycle);
            for (unsigned k = 0; k < sizeof(dists) / sizeof(*dists); k++) {
                s32 bc, bt;

                psxRegs.next_interupt = cyc + dists[k];
                rec_tick.on = 0;
                bc = budget_of(&psxRegs);
                rec_tick.on = 1;
                bt = budget_of(&psxRegs);
                assert(((s32)n >= bc) == ((s32)(a + n * st) >= bt));
            }
            for (unsigned k = 0; k < sizeof(aheads) / sizeof(*aheads); k++) {
                u32 bc, bt;

                rec_tick.on = 0;
                bc = busy_counts(&psxRegs, cyc + aheads[k]);
                rec_tick.on = 1;
                bt = busy_counts(&psxRegs, cyc + aheads[k]);
                assert((n >= bc) == (a + n * st >= bt));
            }
        }
    }
    /* Steps that count instructions: q below RV32REC_TICK_QMIN (133 and
       202 percent), the wide routines (6500 percent) */
    {
        static const u32 off[] = {0x15489, 0x2051e, 0x410000};

        for (unsigned i = 0; i < 3; i++) {
            env_step(off[i]);
            assert(!rec_tick.on && !rec.env.tick && rec.env.tick_st == 1);
        }
    }
    psxRegs = (psxRegisters){0};
}

static void check_tick(void)
{
    const u32 timer[] = {LUI(8, 0x1f80), LW(6, 0x1100, 8), 0x1000ffff, 0};
    u32 src[32];
    unsigned n;

    rv32rec_tick_on = tick_mode;
    jit_setup();
    tick_model();

    /* Rounding each instruction: 4 at 175 % add 7 cycles, 4 rounded ones
       4; from every phase */
    cycle_mult = 175;
    for (u32 sub = 0; sub < 0x10000; sub += 0x1fff) {
        n = 0;
        for (unsigned k = 0; k < 4; k++)
            src[n++] = ADDIU(2, 2, 1);
        memcpy(src + n, timer, sizeof(timer));
        tick_cycle0 = 1000;
        tick_sub0 = sub;
        tick_md = tick_gte = 0;
        tick_pair(src, n + 4, 300, 1);
    }
    /* A stall keeps the phase: cycle 10, phase 0xc000, busy 12 gives
       (12, 0xc000); n instructions before MFLO, then a helper sees the
       cycle (102, 0xc000 at cycle 100, n = 1, a stall of 1). The tick
       count of (1 instruction, stall 7) equals (5, no stall) at 175 %:
       stalls stay in the cycle. */
    for (u32 c0 = 10; c0 <= 100; c0 += 90)
    for (unsigned before = 0; before <= 5; before += 1 + (before == 1) * 3)
    for (u32 sub = 0; sub < 0x10000; sub += 0x4000)
    for (u32 md = 0; md <= 12; md++) {
        n = 0;
        for (unsigned k = 0; k < before; k++)
            src[n++] = 0;
        src[n++] = 0x00002812;	/* mflo a1 */
        memcpy(src + n, timer, sizeof(timer));
        tick_cycle0 = c0;
        tick_sub0 = sub;
        tick_md = md;
        tick_gte = 0;
        tick_pair(src, n + 4, 300, 1);
    }
    /* GTE transfers the same way, and old busy cycles: now 65536 with busy
       10 is past (unsigned busy - now > 44), not 10 cycles ahead */
    initial_sr = 0x40000000;
    for (int old = 0; old < 2; old++)
    for (u32 sub = 0; sub < 0x10000; sub += 0x8000)
    for (u32 b = 0; b <= 46; b += old ? 46 : 1) {
        src[0] = 0x48020000;	/* mfc2 v0, $0 */
        src[1] = 0x00002812;	/* mflo a1 */
        memcpy(src + 2, timer, sizeof(timer));
        tick_cycle0 = old ? 65536 : 2000;
        tick_sub0 = sub;
        tick_gte = old ? 10 - 65536 : b;
        tick_md = old ? 10 - 65536 : b / 3;
        tick_pair(src, 6, 300, 1);
    }
    initial_sr = 0;
    /* The capped lookahead after a stall: the event far past 0x7fff
       cycles, a MULT and MFLO stall when the count is about the capped
       budget, then a taken branch whose check would leave if the stall
       had moved the cap (100 %: budget 32767, 175 %: 18724) */
    for (unsigned m = 0; m < 2; m++) {
        unsigned k0 = m ? 6236 : 10917;

        cycle_mult = m ? 175 : 100;
        for (unsigned k = k0; k < k0 + 7; k++) {
            const u32 cap[] = {
                LUI(9, k >> 16), ORI(9, 9, k & 0xffff),
                ADDIU(9, 9, -1), BNE(9, 0, -2), 0,
                0x00430018,	/* mult v0, v1 */
                0x00002812,	/* mflo a1 */
                ADDIU(7, 0, 1), BNE(7, 0, 2), 0, ADDIU(6, 6, 1),
                LUI(8, 0x1f80), LW(6, 0x1100, 8), 0x1000ffff, 0,
            };

            tick_cycle0 = 0;
            tick_sub0 = 0;
            tick_md = tick_gte = 0;
            tick_pair(cap, 15, 100000, 1);
        }
    }
    cycle_mult = CYCLE_MULT_DEFAULT;
    /* Other steps: q 15 and 16 with st 2-7, and the ones counting
       instructions */
    {
        static const int mults[] = {100, 125, 133, 200, 202, 250, 350, 6400, 6500};
        static const int tick[] = {1, 1, 0, 1, 0, 1, 1, 1, 0};

        for (unsigned i = 0; i < sizeof(mults) / sizeof(*mults); i++) {
            cycle_mult = mults[i];
            for (u32 md = 0; md <= 9; md += 3) {
                src[0] = 0;
                src[1] = 0x00002812;	/* mflo a1 */
                memcpy(src + 2, timer, sizeof(timer));
                tick_cycle0 = 5000;
                tick_sub0 = 0xc000;
                tick_md = md;
                tick_gte = 0;
                tick_pair(src, 6, 400, tick[i]);
            }
        }
        cycle_mult = CYCLE_MULT_DEFAULT;
    }
    /* Callback entries with s3 = subCycle >> q: the first boundary is
       not counted twice (rv32rec_cb.last) */
    tick_cb_s3 = 0;
    for (u32 sub = 0x4000; sub < 0x10000; sub += 0x8000) {
        tick_cb_sub = sub;
        rv32rec_tick_on = tick_mode;
        check_callbacks();
    }
    tick_cb_sub = 0;
    assert(tick_cb_s3 > 0);
    rv32rec_tick_on = 0;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (getenv("RV32REC_TEST_LAZY"))
        lazy_on = atoi(getenv("RV32REC_TEST_LAZY"));
    if (getenv("RV32REC_TEST_CB_ADDR")) {
        cb_addr = (u32)strtoul(getenv("RV32REC_TEST_CB_ADDR"), NULL, 0);
        assert(cb_addr - CB_ADDR <= 0x1000 - sizeof(rec_cb) && !(cb_addr & 3));
    }
    if (getenv("RV32REC_TEST_NCLIP"))
        nclip_on = atoi(getenv("RV32REC_TEST_NCLIP"));
    if (getenv("RV32REC_TEST_RTPS"))
        rtps_on = atoi(getenv("RV32REC_TEST_RTPS"));
    if (getenv("RV32REC_TEST_NF"))
        nf_on = atoi(getenv("RV32REC_TEST_NF"));
    if (getenv("RV32REC_TEST_JRC"))
        jrc_ways = atoi(getenv("RV32REC_TEST_JRC"));
    if (getenv("RV32REC_TEST_JRC_ANY"))
        jrc_any = atoi(getenv("RV32REC_TEST_JRC_ANY"));
    if (getenv("RV32REC_TEST_REGION_KB"))
        test_region_kb = atoi(getenv("RV32REC_TEST_REGION_KB"));
    if (getenv("RV32REC_TEST_IMG"))
        rv32rec_img_on = atoi(getenv("RV32REC_TEST_IMG"));
    /* Long forms to the block tail */
    if (getenv("RV32REC_TEST_FAR"))
        rv32rec_tail_far = 1;
    if (getenv("RV32REC_TEST_STORE_BITS"))
        rv32rec_store_bits_on = atoi(getenv("RV32REC_TEST_STORE_BITS"));
    if (getenv("RV32REC_TEST_NEAR"))
        rv32rec_near_on = atoi(getenv("RV32REC_TEST_NEAR"));
    if (getenv("RV32REC_TEST_GPF"))
        gpf_on = atoi(getenv("RV32REC_TEST_GPF"));
    if (getenv("RV32REC_TEST_DCPL"))
        dcpl_on = atoi(getenv("RV32REC_TEST_DCPL"));
    if (getenv("RV32REC_TEST_PEEK"))
        peek_on = atoi(getenv("RV32REC_TEST_PEEK"));
    if (getenv("RV32REC_TEST_TICK")) {
        rv32rec_tick_on = atoi(getenv("RV32REC_TEST_TICK"));
        if (rv32rec_tick_on)
            tick_mode = rv32rec_tick_on;
    }
    /* T1 for every case: 1 on, 2 with every guard failing */
    if (getenv("RV32REC_TEST_T1")) {
        /* T1 covers stores when RAM starts on a page boundary. */
        ram_addr = 0x60000000;
        hw_addr = 0x62000e00;
        rv32rec_t1_on = 1;
        rv32rec_t1_force = atoi(getenv("RV32REC_TEST_T1")) == 2;
    }
    if (!strcmp(argv[1], "spill_irq")) {
        check_spill_irq();
    } else if (!strcmp(argv[1], "clear")) {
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
    } else if (!strcmp(argv[1], "cb_stop")) {
        check_cb_stop();
    } else if (!strcmp(argv[1], "ov_direct")) {
        check_ov_direct();
    } else if (!strcmp(argv[1], "dload")) {
        check_dload();
    } else if (!strcmp(argv[1], "entry")) {
        check_entry();
        check_mfc0_direct();
        check_step_request();
        check_fetch_mismatch();
        check_step_link_gates();
    } else if (!strcmp(argv[1], "step_change")) {
        check_step_change();
    } else if (!strcmp(argv[1], "replay_link")) {
        check_replay_link();
    } else if (!strcmp(argv[1], "load_irq")) {
        check_load_irq();
    } else if (!strcmp(argv[1], "load_lookahead")) {
        check_lookahead();
        check_outside_lookahead();
    } else if (!strcmp(argv[1], "load_coverage")) {
        check_load_coverage();
    } else if (!strcmp(argv[1], "jr_hle")) {
        check_jr_hle();
    } else if (!strcmp(argv[1], "jr_hle_after_setup")) {
        check_jr_hle_after_setup();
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
    } else if (!strcmp(argv[1], "rtps_trace")) {
        check_rtps_trace(getenv("RTPS_TRACE"), getenv("RTPS_KEPT") && atoi(getenv("RTPS_KEPT")));
    } else if (!strcmp(argv[1], "shared_room")) {
        check_shared_room();
    } else if (!strcmp(argv[1], "gte_rtps")) {
        check_gte_rtps();
    } else if (!strcmp(argv[1], "gte_rtpt")) {
        check_gte_rtpt();
    } else if (!strcmp(argv[1], "gte_known")) {
        check_gte_known();
    } else if (!strcmp(argv[1], "gte_dpcs")) {
        check_gte_dpcs();
    } else if (!strcmp(argv[1], "gte_dcpl")) {
        check_gte_dcpl();
    } else if (!strcmp(argv[1], "gte_gpf")) {
        check_gte_gpf();
    } else if (!strcmp(argv[1], "gte_nclip")) {
        check_gte_nclip();
    } else if (!strcmp(argv[1], "gte_nclip_obs")) {
        check_gte_nclip_obs();
    } else if (!strcmp(argv[1], "gte_nf")) {
        check_gte_nf();
    } else if (!strcmp(argv[1], "gte_timing")) {
        check_gte_timing();
    } else if (!strcmp(argv[1], "regions")) {
        check_regions();
    } else if (!strcmp(argv[1], "gte_static")) {
        check_gte_static();
    } else if (!strcmp(argv[1], "gte_join")) {
        check_gte_join();
    } else if (!strcmp(argv[1], "gte_wrap")) {
        check_gte_wrap();
    } else if (!strcmp(argv[1], "cursor_exact")) {
        check_cursor_exact();
    } else if (!strcmp(argv[1], "lazy_saved")) {
        check_lazy_saved();
    } else if (!strcmp(argv[1], "kept_same_page")) {
        check_kept_same_page();
    } else if (!strcmp(argv[1], "kept_same_place")) {
        check_kept_same_place();
    } else if (!strcmp(argv[1], "kept_live_owner")) {
        check_kept_live_owner();
    } else if (!strcmp(argv[1], "kept_detached")) {
        check_kept_detached();
    } else if (!strcmp(argv[1], "link_zero") || !strcmp(argv[1], "one_link")
               || !strcmp(argv[1], "cursor_only") || !strcmp(argv[1], "step_only")) {
        check_link_recover(argv[1]);
    } else if (!strcmp(argv[1], "link_lost")) {
        check_link_lost();
    } else if (!strcmp(argv[1], "link_dense")) {
        check_link_dense();
    } else if (!strcmp(argv[1], "link_jrc")) {
        check_link_jrc();
    } else if (!strcmp(argv[1], "link_publish_fail")) {
        check_link_publish_fail();
    } else if (!strcmp(argv[1], "link_step_loop")) {
        check_link_step_loop();
    } else if (!strcmp(argv[1], "kept_cycle")) {
        check_kept_cycle();
    } else if (!strcmp(argv[1], "kept_publish_fail")) {
        check_kept_publish_fail();
    } else if (!strcmp(argv[1], "store_same")) {
        check_store_same();
    } else if (!strcmp(argv[1], "kept_freed_target")) {
        check_kept_freed_target();
    } else if (!strcmp(argv[1], "kept_step_owner")) {
        check_kept_step_owner();
    } else if (!strcmp(argv[1], "kept_jrc")) {
        check_kept_jrc();
    } else if (!strcmp(argv[1], "kept_running")) {
        check_kept_running();
    } else if (!strcmp(argv[1], "smc_dormant")) {
        check_smc_dormant();
    } else if (!strcmp(argv[1], "dormant_spill")) {
        check_dormant_spill();
    } else if (!strcmp(argv[1], "dormant_aba")) {
        check_dormant_aba();
    } else if (!strcmp(argv[1], "hole_short")) {
        check_hole_short();
    } else if (!strcmp(argv[1], "victim")) {
        check_victim();
    } else if (!strcmp(argv[1], "span_join")) {
        check_span_join();
    } else if (!strcmp(argv[1], "t1_sig")) {
        check_t1_sig();
    } else if (!strcmp(argv[1], "data_region")) {
        check_data_region();
    } else if (!strcmp(argv[1], "pressure")) {
        check_pressure();
    } else if (!strcmp(argv[1], "trim")) {
        check_trim();
    } else if (!strcmp(argv[1], "span_reuse")) {
        check_span_reuse();
    } else if (!strcmp(argv[1], "dormant_group_list")) {
        check_dormant_group_list();
    } else if (!strcmp(argv[1], "dormant_flush")) {
        check_dormant_flush();
    } else if (!strcmp(argv[1], "unlink_chain")) {
        check_unlink_chain();
    } else if (!strcmp(argv[1], "dormant_owner_link")) {
        check_dormant_owner_link();
    } else if (!strcmp(argv[1], "dormant")) {
        check_dormant();
    } else if (!strcmp(argv[1], "link_fail")) {
        check_link_fail();
    } else if (!strcmp(argv[1], "join_arrivals")) {
        check_join_arrivals();
    } else if (!strcmp(argv[1], "join_unseen")) {
        check_join_unseen();
    } else if (!strcmp(argv[1], "join_plain")) {
        check_join_plain();
    } else if (!strcmp(argv[1], "join_stress")) {
        check_join_stress();
    } else if (!strcmp(argv[1], "jrc")) {
        check_jrc();
    } else if (!strcmp(argv[1], "jrc2")) {
        check_jrc2();
    } else if (!strcmp(argv[1], "jrc3")) {
        check_jrc3();
    } else if (!strcmp(argv[1], "emit_bound")) {
        check_emit_bound();
    } else if (!strcmp(argv[1], "busy_thresholds")) {
        check_busy_thresholds();
    } else if (!strcmp(argv[1], "gte_phase_edges")) {
        check_gte_phase_edges();
    } else if (!strcmp(argv[1], "gte_stall_cap")) {
        check_gte_stall_cap();
    } else if (!strcmp(argv[1], "busy_state")) {
        check_busy_state();
    } else if (!strcmp(argv[1], "resume_owner")) {
        check_resume_owner();
    } else if (!strcmp(argv[1], "resume_controls")) {
        check_resume_controls();
    } else if (!strcmp(argv[1], "resume_removed")) {
        check_resume_removed();
    } else if (!strcmp(argv[1], "resume_reuse")) {
        check_resume_reuse();
    } else if (!strcmp(argv[1], "resume_bios")) {
        check_resume_bios();
    } else if (!strcmp(argv[1], "busy_exits")) {
        check_busy_exits(0);
    } else if (!strcmp(argv[1], "busy_exits_no_path")) {
        check_busy_exits(1);
    } else if (!strcmp(argv[1], "busy_retry")) {
        check_busy_retry();
    } else if (!strcmp(argv[1], "busy_points")) {
        check_busy_points();
    } else if (!strcmp(argv[1], "busy_callback")) {
        check_busy_callback();
    } else if (!strcmp(argv[1], "md_dma_wrap")) {
        check_md_dma_wrap();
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
    } else if (!strcmp(argv[1], "cop2_fold")) {
        check_cop2_fold();
    } else if (!strcmp(argv[1], "ram_direct")) {
        check_ram_direct();
        check_addr_copy();
        check_addr_slow();
        check_addr_guard();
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
    } else if (!strcmp(argv[1], "near")) {
        check_near();
    } else if (!strcmp(argv[1], "near_long")) {
        rv32rec_relax_long = 1;
        check_near();
        rv32rec_relax_long = 0;
    } else if (!strcmp(argv[1], "tick")) {
        check_tick();
    } else if (!strcmp(argv[1], "rvc")) {
        check_rvc();
    } else if (!strcmp(argv[1], "link_unlink")) {
        check_unlink();
    } else if (!strcmp(argv[1], "link_full")) {
        check_link_full();
    } else if (!strcmp(argv[1], "lazy")) {
        check_lazy();
    } else if (!strcmp(argv[1], "lazy_regions")) {
        check_lazy_regions();
    } else if (!strcmp(argv[1], "lazy_nested")) {
        check_lazy_nested();
    } else if (!strcmp(argv[1], "a0_loads")) {
        check_a0_loads();
    } else if (!strcmp(argv[1], "lazy_retry")) {
        check_lazy_retry();
        check_lazy_usage();
    } else if (!strcmp(argv[1], "lazy_stale")) {
        check_lazy_stale();
    } else if (!strcmp(argv[1], "link_exit")) {
        check_link_exit();
        check_cut_exit();
    } else if (!strcmp(argv[1], "fix_exit")) {
        check_fix_exit();
    } else if (!strcmp(argv[1], "fused_branch")) {
        check_fused_branch();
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
    } else if (!strcmp(argv[1], "t1_regions")) {
        check_t1_regions();
    } else if (!strcmp(argv[1], "t1_interior")) {
        check_t1_interior();
    } else if (!strcmp(argv[1], "t1_slots")) {
        check_t1_slots();
    } else if (!strcmp(argv[1], "t1_slots5")) {
        check_t1_slots5();
    } else if (!strcmp(argv[1], "t1_writes")) {
        check_t1_writes();
    } else if (!strcmp(argv[1], "t1_ram_end")) {
        check_t1_ram_end();
    } else if (!strcmp(argv[1], "t1_bounds")) {
        check_t1_bounds();
    } else if (!strcmp(argv[1], "t1_keep")) {
        check_t1_keep();
    } else if (!strcmp(argv[1], "t1_chain")) {
        check_t1_chain();
    } else if (!strcmp(argv[1], "t1_branch")) {
        check_t1_branch();
    } else if (!strcmp(argv[1], "t1_f3")) {
        check_t1_f3();
    } else if (!strcmp(argv[1], "t1_f3_align")) {
        check_t1_f3_align();
    } else if (!strcmp(argv[1], "t1_f3_pending")) {
        check_t1_f3_pending();
    } else if (!strcmp(argv[1], "t1_f3_join")) {
        check_t1_f3_join();
    } else if (!strcmp(argv[1], "ram_images")) {
        check_ram_images();
    } else if (!strcmp(argv[1], "ram_img_image_boundary")) {
        check_ram_img_image_boundary();
    } else if (!strcmp(argv[1], "ram_img_page_code_alias")) {
        check_ram_img_page_code_alias();
    } else if (!strcmp(argv[1], "ram_img_nowrite_alias")) {
        check_ram_img_nowrite_alias();
    } else if (!strcmp(argv[1], "ram_img_prediction_miss")) {
        check_ram_img_prediction_miss();
    } else if (!strcmp(argv[1], "astore_words")) {
        check_astore_words();
    } else if (!strcmp(argv[1], "astore_spill")) {
        check_astore_spill();
    } else if (!strcmp(argv[1], "astore_nowrite")) {
        check_astore_nowrite();
    } else if (!strcmp(argv[1], "astore_t1")) {
        check_astore_t1();
    } else if (!strcmp(argv[1], "astore_dirty")) {
        check_astore_dirty();
    } else if (!strcmp(argv[1], "astore_stop")) {
        check_astore_stop();
    } else if (!strcmp(argv[1], "ram_img_alu")) {
        check_ram_img_alu();
    } else if (!strcmp(argv[1], "ram_img_busy")) {
        check_ram_img_busy();
    } else if (!strcmp(argv[1], "ram_img_alignment_and_cop2")) {
        check_ram_img_alignment_and_cop2();
    } else if (!strcmp(argv[1], "t1_spad_first")) {
        check_t1_spad_first();
    } else if (!strcmp(argv[1], "sp_peek")) {
        check_sp_peek();
    } else if (!strcmp(argv[1], "jlook")) {
        check_jlook();
    } else if (!strcmp(argv[1], "step_ready")) {
        check_step_ready();
    } else if (!strcmp(argv[1], "t1_f3_cut")) {
        check_t1_f3_cut();
    } else if (!strcmp(argv[1], "t1_f3_gte")) {
        check_t1_f3_gte();
    } else if (!strcmp(argv[1], "t1_f3_link")) {
        check_t1_f3_link();
    } else if (!strcmp(argv[1], "t1_branch_io")) {
        check_t1_branch_io();
    } else if (!strcmp(argv[1], "t1_io_run")) {
        check_t1_io_run();
    } else if (!strcmp(argv[1], "muldiv_timing")) {
        check_muldiv_timing();
    } else if (!strcmp(argv[1], "t1_cop2")) {
        check_t1_cop2();
    } else if (!strcmp(argv[1], "timer_reads")) {
        check_timer_reads();
    } else if (!strcmp(argv[1], "page_spill")) {
        check_page_spill();
    } else if (!strcmp(argv[1], "t1_f2")) {
        check_t1_f2();
    } else if (!strcmp(argv[1], "t1_cop2_iso")) {
        check_t1_cop2_iso();
    } else if (!strcmp(argv[1], "t1_cop2_smc")) {
        check_t1_cop2_smc();
    } else if (!strcmp(argv[1], "t1_slow_cap")) {
        check_t1_slow_cap();
    } else if (!strcmp(argv[1], "t1_full_block")) {
        check_t1_full_block();
    } else if (!strcmp(argv[1], "t1_build_off")) {
        check_t1_build_off();
    } else if (!strcmp(argv[1], "t1_window")) {
        check_t1_window();
    } else if (!strcmp(argv[1], "t1_tables")) {
        check_t1_tables();
    } else if (!strcmp(argv[1], "mem_align")) {
        check_mem_align();
    } else if (!strcmp(argv[1], "pairs")) {
        check_pairs();
        check_pair_end();
        check_pair_dirty();
    } else if (!strcmp(argv[1], "t1_stores")) {
        check_t1_stores();
    } else if (!strcmp(argv[1], "t1_smc")) {
        check_t1_smc();
    } else if (!strcmp(argv[1], "t1_smc_span")) {
        check_t1_smc_span();
    } else if (!strcmp(argv[1], "t1_smc_wide")) {
        check_t1_smc_wide();
    } else if (!strcmp(argv[1], "t1_pair_neighbor")) {
        check_t1_pair_neighbor();
    } else if (!strcmp(argv[1], "t1_spad_end")) {
        check_t1_spad_end();
    } else if (!strcmp(argv[1], "t1_nowrite")) {
        check_t1_nowrite();
    } else if (!strcmp(argv[1], "t1_store_slots")) {
        check_t1_store_slots();
    } else if (!strcmp(argv[1], "t1_slot_cover")) {
        check_t1_slot_cover();
    } else if (!strcmp(argv[1], "t1_stale")) {
        check_t1_stale();
    } else if (!strcmp(argv[1], "t1_retag")) {
        check_t1_retag();
    } else if (!strcmp(argv[1], "t1_pc0")) {
        check_t1_pc0();
    } else if (!strcmp(argv[1], "stop")) {
        /* Overflow at 0x8000007c: the exception vector equals the next pc. */
        const u32 src[] = {0x20210001, 0x24020001};
        check_program(src, 2, 0x8000007c, 1);
        assert(psxRegs.pc == 0x80000080 && psxRegs.GPR.r[2] == 0);
    } else {
        abort();
    }
    if (exc_obs_checked) {
        fprintf(stderr, "observer: %lu exceptions compared:", exc_obs_checked);
        for (unsigned c = 0; c < 32; c++)
            for (unsigned b = 0; b < 2; b++)
                if (exc_obs_kind[c][b])
                    fprintf(stderr, " code %u%s %lu", c, b ? " bd" : "", exc_obs_kind[c][b]);
        fprintf(stderr, "\n");
    }
    return 0;
}
