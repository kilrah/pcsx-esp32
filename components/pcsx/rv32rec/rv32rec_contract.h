/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Calls from generated code: what each callee reads, writes and clobbers.
   The generator emits its calls from this table; the host tests check the
   callees against it. */

#ifndef RV32REC_CONTRACT_H
#define RV32REC_CONTRACT_H

#include <stdint.h>

/* Callees, with their rv32rec_env entries */
enum rv32_call {
	RV32_CALL_LOAD,		/* load[] */
	RV32_CALL_STORE,	/* store[] */
	RV32_CALL_PARTIAL,	/* store_partial[] */
	RV32_CALL_MFC2,		/* cop2[0], cop2[1] */
	RV32_CALL_MTC2,		/* cop2[2], cop2[3] */
	RV32_CALL_GTE,		/* gte */
	RV32_CALL_LWC2,		/* cop2_mem[0] */
	RV32_CALL_SWC2,		/* cop2_mem[1] */
	RV32_CALL_HILO,		/* hilo[] */
	RV32_CALL_FF,		/* ff */
	/* Generated routines */
	RV32_CALL_RESIDENT,	/* resident */
	RV32_CALL_SPAD_LOAD,	/* spad_load[] */
	RV32_CALL_SPAD_STORE,	/* spad_store[] */
	RV32_CALL_STALL,	/* stall */
	RV32_CALL_STALL_CMD,	/* stall_cmd */
	RV32_CALL_GTE_H,	/* the handler of a GTE command (gte_handler) */
	RV32_CALL_COUNT
};

/* Classes */
enum {
	RV32_CC_U,	/* no cycle, no guest GPR */
	RV32_CC_T,	/* timed: reads the cycle at the call */
	RV32_CC_S,	/* reads or writes guest GPRs */
};

/* Guest state */
enum {
	RV32_ST_GPR = 1 << 0,	/* GPR r1-r31 */
	RV32_ST_HILO = 1 << 1,
	RV32_ST_CP0 = 1 << 2,
	RV32_ST_CP2 = 1 << 3,
	RV32_ST_CPU = 1 << 4,	/* pc, code, branching, load slots */
	RV32_ST_CYCLE = 1 << 5,	/* cycle, subCycle */
	RV32_ST_EVENT = 1 << 6,	/* next_interupt, event state */
	RV32_ST_BUSY = 1 << 7,	/* gteBusyCycle, muldivBusyCycle */
	RV32_ST_MEM = 1 << 8,	/* RAM, scratchpad */
	RV32_ST_IO = 1 << 9,	/* I/O registers, IRQ state with Cause.IP2 */
	RV32_ST_CODE = 1 << 10,	/* translated code, rec_dirty, stop */
};

/* Results */
enum {
	RV32_RES_NONE,
	RV32_RES_VALUE,		/* a0 */
	/* a0 nonzero: the block exits after the store, with pending loads
	   in the interpreter slots */
	RV32_RES_EXIT,
	RV32_RES_COUNT,		/* a0: the new s3 */
	RV32_RES_DONE,		/* a0 nonzero: done; 0: no state changed */
	/* At a hit, returns to ra with a0 = the load value, or 0 after a
	   store; otherwise to ra + 4 */
	RV32_RES_HIT,
	RV32_RES_STALL,		/* t1 nonzero: the caller runs the helper */
};

/* The instruction count passed in count */
enum {
	RV32_N_NONE,
	RV32_N_TOTAL,		/* s3 plus the instructions pending in the block */
	RV32_N_PENDING,		/* the pending ones only; the callee adds s3 */
};

/* Flags */
enum {
	RV32_CF_REGS = 1 << 0,	/* a0 = s0 (regs) */
	/* The callee may move the next event and sets *env->budget then:
	   s4 is reloaded after the call */
	RV32_CF_BUDGET = 1 << 1,
	/* Reads and writes GPRs in psxRegs: the fixed guest registers are
	   stored before and loaded after */
	RV32_CF_HOMES = 1 << 2,
	/* Called with no load pending in generated code */
	RV32_CF_EMPTY = 1 << 3,
};

/* Host registers */
#define RV32_X(n)	(1u << (n))
/* ra, t0-t6, a0-a7: the C calling convention */
#define RV32_CLOBBER_C	0xf003fce2u

struct rv32_contract {
	uint8_t cls;		/* RV32_CC_* */
	uint8_t flags;		/* RV32_CF_* */
	uint8_t result;		/* RV32_RES_* */
	uint8_t n;		/* RV32_N_* */
	uint8_t count;		/* host register for n */
	uint16_t reads, writes;	/* RV32_ST_* */
	uint32_t clobber;	/* host registers the callee may change */
};

#define RV32_ST_ACCESS	(RV32_ST_MEM | RV32_ST_IO | RV32_ST_CYCLE | RV32_ST_EVENT)

static const struct rv32_contract rv32_contract[RV32_CALL_COUNT] = {
	[RV32_CALL_LOAD] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_VALUE,
		RV32_N_TOTAL, 12, RV32_ST_ACCESS, RV32_ST_ACCESS, RV32_CLOBBER_C },
	[RV32_CALL_STORE] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_EXIT,
		RV32_N_TOTAL, 13, RV32_ST_ACCESS, RV32_ST_ACCESS | RV32_ST_CODE,
		RV32_CLOBBER_C },
	[RV32_CALL_PARTIAL] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_EXIT,
		RV32_N_TOTAL, 13, RV32_ST_ACCESS, RV32_ST_ACCESS | RV32_ST_CODE,
		RV32_CLOBBER_C },
	[RV32_CALL_MFC2] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_VALUE,
		RV32_N_TOTAL, 13, RV32_ST_CP2 | RV32_ST_BUSY | RV32_ST_CYCLE | RV32_ST_EVENT,
		RV32_ST_CP2 | RV32_ST_BUSY | RV32_ST_CYCLE, RV32_CLOBBER_C },
	[RV32_CALL_MTC2] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_NONE,
		RV32_N_TOTAL, 13, RV32_ST_CP2 | RV32_ST_BUSY | RV32_ST_CYCLE | RV32_ST_EVENT,
		RV32_ST_CP2 | RV32_ST_BUSY | RV32_ST_CYCLE, RV32_CLOBBER_C },
	/* a1 = the command, a3 = its handler */
	[RV32_CALL_GTE] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_NONE,
		RV32_N_TOTAL, 12, RV32_ST_CP2 | RV32_ST_BUSY | RV32_ST_CYCLE | RV32_ST_EVENT,
		RV32_ST_CP2 | RV32_ST_BUSY | RV32_ST_CYCLE, RV32_CLOBBER_C },
	[RV32_CALL_LWC2] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_NONE,
		RV32_N_TOTAL, 13, RV32_ST_ACCESS | RV32_ST_CP2 | RV32_ST_BUSY,
		RV32_ST_ACCESS | RV32_ST_CP2 | RV32_ST_BUSY, RV32_CLOBBER_C },
	[RV32_CALL_SWC2] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_EXIT,
		RV32_N_TOTAL, 13, RV32_ST_ACCESS | RV32_ST_CP2 | RV32_ST_BUSY,
		RV32_ST_ACCESS | RV32_ST_CODE | RV32_ST_CP2 | RV32_ST_BUSY, RV32_CLOBBER_C },
	[RV32_CALL_HILO] = {
		RV32_CC_T, RV32_CF_REGS | RV32_CF_BUDGET, RV32_RES_VALUE,
		RV32_N_TOTAL, 12, RV32_ST_HILO | RV32_ST_BUSY | RV32_ST_CYCLE | RV32_ST_EVENT,
		RV32_ST_CYCLE, RV32_CLOBBER_C },
	/* a1 = the pass descriptor, a2 = s3, a3 = s4. Skipped passes go to
	   the count, not the cycle. */
	[RV32_CALL_FF] = {
		RV32_CC_S, RV32_CF_REGS | RV32_CF_HOMES | RV32_CF_EMPTY, RV32_RES_COUNT,
		RV32_N_NONE, 0, RV32_ST_GPR | RV32_ST_CP0 | RV32_ST_ACCESS | RV32_ST_CODE,
		RV32_ST_GPR | RV32_ST_MEM | RV32_ST_CODE, RV32_CLOBBER_C },
	/* a1 = the SYSCALL pc. Uses the fixed registers as homes; at a hit,
	   sets v0 and s3 = s4 = 0. */
	[RV32_CALL_RESIDENT] = {
		RV32_CC_S, RV32_CF_EMPTY, RV32_RES_DONE, RV32_N_NONE, 0,
		RV32_ST_GPR | RV32_ST_HILO | RV32_ST_CP0 | RV32_ST_CPU | RV32_ST_ACCESS,
		RV32_ST_GPR | RV32_ST_CP0 | RV32_ST_CPU | RV32_ST_MEM | RV32_ST_CYCLE
		| RV32_ST_EVENT,
		RV32_CLOBBER_C | RV32_X(19) | RV32_X(20) | RV32_X(21) },
	/* a1 = the address, a2 = the store value; kept */
	[RV32_CALL_SPAD_LOAD] = {
		RV32_CC_U, 0, RV32_RES_HIT, RV32_N_NONE, 0, RV32_ST_MEM, 0,
		RV32_X(1) | RV32_X(5) | RV32_X(6) | RV32_X(10) },
	/* Also RAM through the write LUT, by page_code */
	[RV32_CALL_SPAD_STORE] = {
		RV32_CC_U, 0, RV32_RES_HIT, RV32_N_NONE, 0, RV32_ST_MEM | RV32_ST_CODE,
		RV32_ST_MEM, RV32_X(1) | RV32_X(5) | RV32_X(6) | RV32_X(10) },
	/* t0 = n; with no stall, sets gteBusyCycle to the cycle */
	[RV32_CALL_STALL] = {
		RV32_CC_T, 0, RV32_RES_STALL, RV32_N_PENDING, 5,
		RV32_ST_BUSY | RV32_ST_CYCLE, RV32_ST_BUSY,
		RV32_X(1) | RV32_X(5) | RV32_X(6) | RV32_X(7) },
	/* t0 = n, a2 = the command's cycles; with no stall, sets gteBusyCycle
	   to the cycle plus a2 */
	[RV32_CALL_STALL_CMD] = {
		RV32_CC_T, 0, RV32_RES_STALL, RV32_N_PENDING, 5,
		RV32_ST_BUSY | RV32_ST_CYCLE, RV32_ST_BUSY,
		RV32_X(1) | RV32_X(5) | RV32_X(6) | RV32_X(7) },
	/* a0 = &regs->CP2, a1 = the command */
	[RV32_CALL_GTE_H] = {
		RV32_CC_U, 0, RV32_RES_NONE, RV32_N_NONE, 0, RV32_ST_CP2, RV32_ST_CP2,
		RV32_CLOBBER_C },
};

#endif
