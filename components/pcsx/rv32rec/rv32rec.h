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

/* From RV32REC_X_EXEC on, the caller runs the instruction at pc in the
   interpreter; the code has not run it. */
enum rv32rec_reason {
	RV32REC_X_BRANCH,	/* unlinked branch exit */
	RV32REC_X_DUE,		/* event due at a branch */
	RV32REC_X_CUT,		/* unlinked size cut */
	RV32REC_X_JUMP,		/* translated JR left the block */
	RV32REC_X_JUMPL,	/* translated JALR left the block */
	RV32REC_X_DIRTY,	/* translated code was invalidated */
	/* The instruction at pc overflowed, outside or in a delay slot. code
	   is its word; in a slot, branching is set as doBranch() has it and
	   env->fault holds the rest. The caller raises the exception. */
	RV32REC_X_OV,
	RV32REC_X_OVBD,
	RV32REC_X_EXEC,		/* pc continues the block, such as a load */
	RV32REC_X_HLE,		/* HLE op */
	RV32REC_X_SYSCALL,	/* SYSCALL outside precise mode */
	RV32REC_X_JR,
	RV32REC_X_JALR,
	RV32REC_X_SLOT,		/* branch with a delay slot the interpreter runs */
	RV32REC_X_COP0,
	RV32REC_X_END,		/* other instructions that end a block */
	RV32REC_X_COUNT
};

/* A value an overflow exit in a delay slot passes to the caller,
   outside psxRegs: the pc after the branch */
struct rv32rec_fault {
	uint32_t target;
};

/* Platform services. Allocation returns NULL and publication returns 0
   when generated code cannot run. */
void *rv32rec_exec_alloc(size_t size);
void rv32rec_exec_free(void *code);
int rv32rec_exec_publish(void *code, size_t size);
int64_t rv32rec_now_us(void);	/* used with RV32REC_STATS */

/* Code cache bytes in use and available, 0 without generated code,
   flushes because the cache was full, and blocks and step blocks
   translated. */
void rv32rec_code_usage(uint32_t *used, uint32_t *size, uint32_t *flushes, uint32_t *compiles);

/* page_code bits */
#define RV32REC_PAGE_CODE	1	/* translated code reads words of the page */
/* An alias of the page is not RAM in the write LUT, such as the first
   2 MiB of KUSEG and KSEG0 while the cache is isolated */
#define RV32REC_PAGE_NOWRITE	2

/* Values used by generated code. */
struct rv32rec_env {
	uintptr_t dirty;	/* u8, set when translated code is invalidated */
	/* Memory helpers temporarily add n instructions to the cycle count.
	   They recompute *budget if cycle or next_interupt changes.
	   uint32_t (*)(regs, addr, n) for LB, LBU, LH, LHU, LW */
	uintptr_t load[5];
	/* int (*)(regs, addr, value, n) for SB, SH, SW; nonzero to exit */
	uintptr_t store[3];
	/* int (*)(regs, addr, value, n) for SWL, SWR; nonzero to exit */
	uintptr_t store_partial[2];
	/* uint32_t (*)(regs, value, rd, n) for MFC2, CFC2, MTC2, CTC2, with
	   the GTE stall; MFC2 and CFC2 return the register */
	uintptr_t cop2[4];
	/* void (*)(regs, code, n, handler) for GTE commands, with the GTE
	   stall; handler is from gte_handler. Generated code calls the
	   handler itself when the command does not stall. */
	uintptr_t gte;
	/* int (*)(regs, addr, rt, n) for LWC2 and SWC2, with the GTE stall;
	   nonzero to exit after SWC2 */
	uintptr_t cop2_mem[2];
	/* uint32_t (*)(regs, unused, n) for MFHI and MFLO with a stall: adds
	   the stall to the cycle count and returns the value */
	uintptr_t hilo[2];
	/* u8[512], RV32REC_PAGE_* bits per 4 KiB RAM page. Stores to a page
	   with a bit set take the helper. */
	uintptr_t page_code;
	uintptr_t ram;		/* guest RAM; fixed while code exists */
	uintptr_t budget;	/* int32_t */
	/* struct rv32rec_fault, written at an overflow in a delay slot */
	uintptr_t fault;
	/* uint32_t[2], values of loads pending in generated code */
	uintptr_t pend;
	uintptr_t blocks;	/* uint32_t[], RAM word -> block body */
	uintptr_t hw;		/* psxH: I_STAT and I_MASK */
	/* The resident SYSCALL routine, or 0: see rv32rec_resident() */
	uintptr_t resident;
	/* uint32_t (*)(regs, pass, s3, s4) for a loop pass found at a back
	   edge (struct rv32rec_ff at code address pass): returns s3 after
	   the passes it skipped. 0: no loop fast-forward. */
	uintptr_t ff;
	/* Shared scratchpad access and COP2 stall routines, or 0. The store
	   routines also write RAM through the write LUT. */
	uintptr_t spad_load[5];
	uintptr_t spad_store[3];
	/* GTE stall checks of COP2 transfers and of GTE commands, the ones
	   generated code calls: [0] with 32-bit cycle arithmetic, for a
	   subCycleStep up to RV32REC_STEP32, else [1] */
	uintptr_t stall, stall_cmd;
	uintptr_t stall_at[2], stall_cmd_at[2];
	uint32_t bios_check;	/* pc of the HLE vsync check */
	uint8_t precise;	/* loads and stores run in the interpreter */
	uint8_t stalls;		/* !DisableStalls when the code was built */
	uint8_t cu2;		/* SR.CU2 when the code was built */
	uint8_t hle;		/* Config.HLE when the code was built */
	uint8_t rvc;		/* compressed instructions (C, Zcb) in blocks */
	/* subCycleStep >= 0x10000 when the code was built: each instruction
	   adds a cycle */
	uint8_t step1;
	/* At translation: the handler of a GTE command, as generated code
	   passes it to gte or calls it */
	uint32_t (*gte_handler)(uint32_t code);
	/* At translation: the cycles of each GTE command (gte_cycletab) */
	const uint8_t *gte_cycles;
};

/* The largest subCycleStep for the 32-bit stall routines. With the
   budget capped at 0x7fff cycles, (s3 + n) * step + subCycle stays below
   2^31 + 259 * step < 2^32. */
#define RV32REC_STEP32	(1u << 22)

/* The HLE BIOS exception vector at 0x80, its handler up to the HLE op, and
   the HLE op of the standard SYSCALL callback, as the resident routine
   requires them */
struct rv32rec_resident {
	uint32_t vector[4];
	uint32_t handler_pc;
	uint32_t handler[45];
	uint32_t callback_op;
	uint32_t events;	/* event bits in psxRegs.interrupt */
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

/* Writes the resident routine for SYSCALL a0 = 1 or 2 (EnterCritical,
   ExitCritical) at out, which is 4-byte aligned, with at most room bytes.
   It is called from translated code with a1 = the SYSCALL pc and s3 the
   instructions not yet added. When the guest state matches the HLE BIOS
   standard path with no event, IRQ or alias on the way, it applies the
   final state of that path, sets s3 = s4 = 0 and returns 1 in a0;
   otherwise it returns 0 and changes no guest state. Returns the size,
   or 0 when room is too small. */
size_t rv32rec_resident(void *out, size_t room, const struct rv32rec_env *env,
	const struct rv32rec_resident *r);

/* A loop pass that generated code may skip: n guest words in execution
   order, a conditional branch followed by its delay slot, ending with the
   back edge. Values other than the counter are loop invariant or
   recomputed before use in each pass; load and store addresses are the
   same in every pass. The counter changes by delta per pass; an exit
   compares the counter at the pass start plus add with the unchanged
   register reg and leaves when they are equal. */
#define RV32REC_FF_MAX	32
#define RV32REC_FF_EXITS	4

enum { RV32REC_FF_NONE, RV32REC_FF_REG, RV32REC_FF_WORD };

struct rv32rec_ff {
	uint8_t n;
	uint8_t counter;	/* RV32REC_FF_* */
	uint8_t reg;		/* counter register, or the word's base register */
	uint8_t nexit;
	int16_t off;		/* offset of the counter word */
	uint16_t site;		/* bytes from the call's budget check to this */
	int32_t delta;
	uint32_t taken;		/* bit i: the branch at word i continues when taken */
	struct {
		int32_t add;
		uint32_t reg;
	} exit[RV32REC_FF_EXITS];
	uint32_t code[];	/* n words */
};

/* Turns the budget check before d's call into a jump past the call and
   returns the changed word, to be published. */
void *rv32rec_ff_off(struct rv32rec_ff *d);

/* The guest words of the 4 KiB page being translated, for loop analysis,
   with the page's first pc; NULL when unknown. Loop analysis reads words
   outside the block only from this page. rv32rec_translate() sets
   rv32rec_ff_lo and rv32rec_ff_hi to the pc span of the loop passes it
   uses, or both to 0. */
extern const uint32_t *rv32rec_ff_page;
extern uint32_t rv32rec_ff_page_pc, rv32rec_ff_lo, rv32rec_ff_hi;

/* Writes shared routines to out, seen at addr, and sets their env entries.
   Needs env->hw. Returns the size, or 0 without room. */
size_t rv32rec_shared(void *out, uint32_t addr, size_t room, struct rv32rec_env *env);

/* Translates up to count guest words starting at pc into out, which is
   4-byte aligned. Writes at most room bytes and returns how many were
   written, a multiple of 2. Sets *words to the block's guest word count
   and *covered to its dependency span, including lookahead. Fills exits
   with up to RV32REC_MAX_EXITS slots. If first is not NULL, sets *first
   to the exit of a request at pc that the block makes before running any
   instruction, or 0. Returns 0 if a branch is out of range. */
size_t rv32rec_translate(void *out, size_t room,
	const struct rv32rec_env *env, uint32_t pc,
	const uint32_t *src, unsigned count, unsigned *words, unsigned *covered,
	struct rv32rec_exit *exits, unsigned *nexits, int *first);

/* As rv32rec_translate() for the instruction at pc entered with loads
   pending in the interpreter slots: runs its step, the instruction (a
   branch with its slot) and leaves without link slots. Needs room for 4
   * RV32REC_INSN_ROOM bytes. Returns 0 when the instruction is not
   supported there, and also, writing nothing, when the room is smaller or
   count is 0. */
size_t rv32rec_translate_step(void *out, size_t room,
	const struct rv32rec_env *env, uint32_t pc,
	const uint32_t *src, unsigned count, unsigned *words, unsigned *covered);

/* Points a link slot at code; addresses are as seen by generated code. */
void rv32rec_link(void *slot, uint32_t slot_addr, uint32_t target_addr);

/* Returns a link slot to the shared exit. */
void rv32rec_unlink(void *slot);

/* Returns nonzero if the instruction is translated to native code. */
int rv32rec_is_native(uint32_t code);

#endif
