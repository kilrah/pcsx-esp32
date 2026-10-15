/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef RV32REC_H
#define RV32REC_H

#include <stddef.h>
#include <stdint.h>

struct psxRegisters;

/* Calls the block body with s0 = regs, s1 = the shared exit, s3 = 0 and
   s4 = budget. Generated code counts pending instructions in s3 and
   treats an event as due when s3 >= s4. Returns reason << 1 | branch in
   the low word and s3 in the high word; the caller adds s3 instructions
   to the cycle count. With branch set, pc is the result of a guest branch;
   the caller then runs the branch test if an event is due. */
typedef uint64_t (*rv32rec_enter)(struct psxRegisters *regs, void *body,
	int32_t budget);

enum rv32rec_reason {
	RV32REC_X_BRANCH,	/* unlinked branch exit */
	RV32REC_X_DUE,		/* event due at a branch */
	RV32REC_X_CUT,		/* unlinked size cut */
	RV32REC_X_JR,		/* interpreter ran JR */
	RV32REC_X_JALR,
	RV32REC_X_JUMP,		/* translated JR left the block */
	RV32REC_X_JUMPL,	/* translated JALR left the block */
	RV32REC_X_SLOT,		/* branch with a delay slot the interpreter runs */
	RV32REC_X_SYSCALL,	/* SYSCALL, BREAK */
	RV32REC_X_COP0,
	RV32REC_X_END,		/* other instructions that end a block */
	RV32REC_X_PC,		/* interpreter left another pc */
	RV32REC_X_STOP,
	RV32REC_X_DIRTY,	/* translated code was invalidated */
	RV32REC_X_EXC,		/* the interpreter runs pc, which raises an exception */
	RV32REC_X_COUNT
};

/* Platform services. Allocation returns NULL and publication returns 0
   when generated code cannot run. */
void *rv32rec_exec_alloc(size_t size);
void rv32rec_exec_free(void *code);
int rv32rec_exec_publish(void *code, size_t size);
int64_t rv32rec_now_us(void);	/* used with RV32REC_STATS */

/* Code cache bytes in use and available, 0 without generated code, and
   flushes because the cache was full. */
void rv32rec_code_usage(uint32_t *used, uint32_t *size, uint32_t *flushes);

/* Values used by generated code. */
struct rv32rec_env {
	/* int32_t (*)(regs, n): adds n instructions, runs the instruction at
	   pc and returns the new budget */
	uintptr_t exec_one;
	uintptr_t dirty;	/* u8, set when translated code is invalidated */
	/* Memory helpers temporarily add n instructions to the cycle count.
	   They recompute *budget if cycle or next_interupt changes.
	   uint32_t (*)(regs, addr, n) for LB, LBU, LH, LHU, LW */
	uintptr_t load[5];
	/* int (*)(regs, addr, value, n) for SB, SH, SW; nonzero to exit */
	uintptr_t store[3];
	uintptr_t page_code;	/* u8[512], nonzero for 4 KiB RAM pages with code */
	uintptr_t budget;	/* int32_t */
	uintptr_t blocks;	/* uint32_t[], RAM word -> block body */
	uint32_t bios_check;	/* pc of the HLE vsync check */
	uint8_t precise;	/* loads and stores run in the interpreter */
};

/* Guest words in one block, at most. */
#define RV32REC_BLOCK_INSNS	128

/* Host bytes needed for one guest instruction and the block exit. */
#define RV32REC_INSN_ROOM	384

/* Block layout: guest pc word, due exit, event check, then the body.
   Linked branches enter at the check, other entries at the body. */
#define RV32REC_CHECK	12
#define RV32REC_BODY	16

/* Link slots are 4-byte aligned and keep their length. */
#define RV32REC_SLOT	8

/* A block exit with a constant guest target. */
struct rv32rec_exit {
	uint32_t slot;		/* offset of the link slot from out */
	uint32_t target;	/* guest pc */
	uint8_t check;		/* enter the target at its event check */
};

#define RV32REC_MAX_EXITS	(RV32REC_BLOCK_INSNS + 1)

/* Writes the shared entry and exit at out, which is 4-byte aligned. The
   entry is at out. Returns the size. */
size_t rv32rec_stub(void *out);

/* Translates up to count guest words starting at pc into out, which is
   4-byte aligned. Writes at most room bytes and returns how many were
   written, a multiple of 2. Sets *words to the block's guest word count
   and *covered to its dependency span, including lookahead. Fills exits
   with up to RV32REC_MAX_EXITS slots. Returns 0 if a branch is out of
   range. */
size_t rv32rec_translate(void *out, size_t room,
	const struct rv32rec_env *env, uint32_t pc,
	const uint32_t *src, unsigned count, unsigned *words, unsigned *covered,
	struct rv32rec_exit *exits, unsigned *nexits);

/* Points a link slot at code; addresses are as seen by generated code. */
void rv32rec_link(void *slot, uint32_t slot_addr, uint32_t target_addr);

/* Returns a link slot to the shared exit. */
void rv32rec_unlink(void *slot);

/* Returns nonzero if the instruction is translated to native code. */
int rv32rec_is_native(uint32_t code);

#endif
