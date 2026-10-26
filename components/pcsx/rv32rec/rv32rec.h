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
   treats an event as due when s3 >= s4. From a count of tg (tm) on, the
   GTE (multiply/divide) busy cycle is not ahead of the cycle. Returns reason << 1 | branch in
   the low word and s3 in the high word; the caller adds s3 instructions
   to the cycle count. With branch set, pc is the result of a guest branch;
   the caller then runs the branch test if an event is due. */
typedef uint64_t (*rv32rec_enter)(struct psxRegisters *regs, void *body,
	int32_t budget, uint32_t tg, uint32_t tm);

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
	RV32REC_X_GUARD,	/* a T1 guard failed before the access at pc */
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
   flushes because the cache was full (one region), code regions dropped
   to make room, and blocks and step blocks translated. */
void rv32rec_code_usage(uint32_t *used, uint32_t *size, uint32_t *flushes, uint32_t *drops,
	uint32_t *compiles);

/* The most cycles a budget covers */
#define RV32REC_BUDGET_CYCLES	0x7fff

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
	/* int (*)(regs, addr, rt, n) for LWC2 and SWC2, with the GTE stall;
	   nonzero to exit after SWC2 */
	uintptr_t cop2_mem[2];
	/* u8[512], RV32REC_PAGE_* bits per 4 KiB RAM page. Stores to a page
	   with a bit set take the helper. */
	uintptr_t page_code;
	/* u8[512]: page_code[p] | page_code[p + 1] (page 511: its own byte),
	   so one read covers an access range over at most two pages */
	uintptr_t page_pair;
	uintptr_t ram;		/* guest RAM; fixed while code exists */
	uintptr_t budget;	/* int32_t */
	/* struct rv32rec_cb, for the callback entry of rv32rec_stub() */
	uintptr_t cb;
	/* struct rv32rec_fault, written at an overflow in a delay slot */
	uintptr_t fault;
	/* uint32_t[2], values of loads pending in generated code */
	uintptr_t pend;
	uintptr_t blocks;	/* uint32_t[], RAM word -> block body */
	uintptr_t hw;		/* psxH: I_STAT and I_MASK */
	/* Guest GPRs as a block is entered, read at translation to place
	   scratchpad accesses (a hint only), or 0 */
	uintptr_t gpr;
	/* rcnts[]: constant timer count and mode reads, or 0 (the helper) */
	uintptr_t rcnts;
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
	   subCycleStep up to RV32REC_STEP32, else [1]. A stall adds its
	   cycles as stall_add does. */
	uintptr_t stall, stall_cmd;
	uintptr_t stall_at[2], stall_cmd_at[2];
	/* Adds t1 cycles to the cycle count and sets s4 and *budget to the
	   new budget (MFHI and MFLO stalls) */
	uintptr_t stall_add;
	/* Stores a pending GTE busy cycle (t1 = n | lat << 8) and sets the
	   frame flag; busy_set - 8 first returns when the flag is set */
	uintptr_t busy_set;
	/* A T1 guard's failure exit, entered with t0 = the access pc and
	   t1 = the block pc: writes them to t1_fail, sets pc and leaves with
	   RV32REC_X_GUARD; 0 for none */
	uintptr_t guard_fail;
	/* NCLIP (RV32_CALL_NCLIP); used when gte_nclip is set */
	uintptr_t nclip;
	uint8_t gte_nclip;
	/* RTPS with sf = 1, lm = 0 (RV32_CALL_RTPS); built when gte_rtps,
	   gte_known and gte_divtab are set */
	uintptr_t rtps;
	uint8_t gte_rtps;
	/* gte_divider_tab */
	uintptr_t gte_divtab;
	/* The shared routines (rv32rec_shared()) and their copy at the start
	   of the code region being filled, as seen by generated code; copy 0
	   for none. Calls reach the copy with jal when it is in range. */
	uint32_t shared, shared_size, copy;
	/* Code at host address code_host is seen at code_seen. */
	uintptr_t code_host;
	uint32_t code_seen;
	uint32_t bios_check;	/* pc of the HLE vsync check */
	uint8_t precise;	/* loads and stores run in the interpreter */
	uint8_t stalls;		/* !DisableStalls when the code was built */
	uint8_t cu2;		/* SR.CU2 when the code was built */
	uint8_t hle;		/* Config.HLE when the code was built */
	uint8_t rvc;		/* compressed instructions (C, Zcb) in blocks */
	/* subCycleStep >= 0x10000 when the code was built: each instruction
	   adds a cycle */
	uint8_t step1;
	uint32_t step;		/* subCycleStep when the code was built */
	/* At translation: the handler of a GTE command, as generated code
	   passes it to gte or calls it */
	uint32_t (*gte_handler)(uint32_t code);
	/* At translation: a handler whose FLAG result is not kept, for a
	   command whose FLAG is dead, or 0 (none: the command keeps
	   gte_handler); NULL turns that off */
	uint32_t (*gte_handler_nf)(uint32_t code);
	/* At translation: the cycles of each GTE command (gte_cycletab) */
	const uint8_t *gte_cycles;
	/* uint32_t, cleared by CTC2 to registers 0-23 (rv32rec_gte_known);
	   0: not cleared */
	uintptr_t gte_known;
	/* Slow paths built on first use: helper calls in block tails are
	   stubs (RV32REC_STUB_BYTES and a descriptor) that call the shared
	   slow_build routine, which calls slow_build_fn:
	   uint32_t (*)(uint32_t stub + 4, uint32_t *frame), returning the
	   built path, or 0 (see rv32rec_slow_spill()). */
	uint8_t lazy;
	uint32_t slow_build;
	uintptr_t slow_build_fn;
	/* T1 guarded loads; uint32_t[2] written with the block pc and the
	   access pc when a guard fails; the failed guards,
	   struct rv32rec_t1_no[RV32REC_T1_NO] */
	uint8_t t1;
	uintptr_t t1_fail, t1_no;
	/* JR ra code cache ways (0: none); uint32_t written with a site's
	   descriptor at its training exit */
	uint8_t jrc_ways;
	/* The ways for every JR and JALR, not only JR ra */
	uint8_t jrc_any;
	uintptr_t jrc_site;
};

/* A failed T1 guard: block pc and access pc, or RV32REC_T1_ALL for every
   guard of the block. Kept by hash; a collision replaces the entry. Odd
   pcs mark empty entries and the whole block: no instruction is there. */
struct rv32rec_t1_no {
	uint32_t block, at;
};
#define RV32REC_T1_NO	256
#define RV32REC_T1_EMPTY	1u
#define RV32REC_T1_ALL	1u
/* The block after a failed access through base register r: its first fact
   of r has no guard (2 mod 4: never an instruction pc) */
#define RV32REC_T1_BASE(r)	(2u | (uint32_t)(r) << 2)
#define RV32REC_T1_SLOT(block, at) \
	((((block) >> 2) * 0x9e3779b1u >> 24 ^ (at) >> 2) & (RV32REC_T1_NO - 1))

/* A JR or JALR site's code cache (env->jrc_ways ways), after its training
   exit: per way, li t0 = guest pc (lui, addi), bne s2, t0, a link slot
   and a jump to the lookup; the lookup hit goes through the gate word,
   a jump to the training exit until every way is filled. Offsets are
   bytes before the descriptor. */
struct rv32rec_jrc {
	uint32_t pc;		/* the source block's pc */
	uint16_t way[2], gate;
	uint8_t ways, filled;
};
/* The link slot of a way, after its li and bne */
#define RV32REC_JRC_SLOT	12
void rv32rec_jrc_way(void *way, uint32_t pc);
void rv32rec_jrc_open(void *gate);

/* A stub's entry: a link slot (rv32rec_link()) that calls slow_build
   until its path is built */
#define RV32REC_STUB_BYTES	8
/* The largest built path */
#ifndef RV32REC_SLOW_MAX
#define RV32REC_SLOW_MAX	256
#endif
/* Translations dropped at the output end, then made again with fewer
   words */
extern unsigned rv32rec_emit_drops;

#ifdef RV32REC_T1_TEST
/* Test hooks: every T1 guard fails; guards and covered loads emitted */
extern int rv32rec_t1_force;
extern unsigned rv32rec_t1_guards, rv32rec_t1_covered, rv32rec_t1_saved;
/* LWL and LWR pairs emitted as one load */
extern unsigned rv32rec_pairs;
/* Covered loads planned in the last translation of the block at
   rv32rec_t1_watch */
extern uint32_t rv32rec_t1_watch;
extern unsigned rv32rec_t1_watch_covered;
/* F3: branch-word guards emitted, T1 pointers kept at joins, joins with
   wanted pointers that keep none */
extern unsigned rv32rec_t1_pre, rv32rec_t1_join_kept, rv32rec_t1_join_lost;
/* Accesses and guards that test the scratchpad first */
extern unsigned rv32rec_spad_first;
/* Code room of a translation, at most this when set */
extern size_t rv32rec_room_cap;
#endif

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

/* Host bytes kept for one guest instruction and the block exit: a
   translation that needs more is made again with fewer words. */
#ifndef RV32REC_INSN_ROOM
#define RV32REC_INSN_ROOM	384
#endif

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

/* A callback (softCall) run from the callback entry: at a unit boundary
   (a due exit through a block head), generated code goes on into the next
   unit while pc does not end the callback (0x80001000, k0, 0x80000080),
   s3 < budget and left > 0, and decrements left. A branch out of a block
   meets a second check at the target's head with the same s3: it goes on
   without counting. */
struct rv32rec_cb {
	int32_t budget;		/* the event budget; 0 makes every boundary exit */
	int32_t left;		/* units that may still start */
	int32_t last;		/* s3 at the last boundary passed; 0 at entry */
};

/* Writes the shared entry and exit at out, which is 4-byte aligned. The
   entry is at out, the callback entry at *cb_entry. Returns the size. */
size_t rv32rec_stub(void *out, const struct rv32rec_env *env, size_t *cb_entry);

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

/* Writes at out the slow path of the stub whose entry is at stub: the
   helper call that the stub stands for, then a jump back. Its size does
   not depend on out. Returns the size, or 0 when the path does not fit in
   room or RV32REC_SLOW_MAX bytes. */
size_t rv32rec_slow_build(void *out, size_t room, const struct rv32rec_env *env,
	const void *stub);

/* The guest access of the stub whose entry is at stub: its pc, the
   instructions pending before it, and the load pending during it
   (register 0 for none) with its JIT word */
void rv32rec_slow_site(const void *stub, uint32_t *pc, unsigned *pending,
	unsigned *dload, unsigned *dword);

/* When slow_build_fn returns 0, generated code leaves before the access:
   writes the dirty pool registers of the stub's site to gpr (psxRegs
   GPRs) from frame, the registers slow_build saved. */
void rv32rec_slow_spill(const void *stub, const uint32_t *frame, uint32_t *gpr);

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
