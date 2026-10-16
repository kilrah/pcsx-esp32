/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* MIPS to RV32IM translation. Guest GPRs use host registers and psxRegisters.
   ALU instructions, branches and jumps are translated. Memory accesses
   use LUTs or helpers. For other instructions, the code exits and the
   dispatcher runs them in the interpreter. */

#include <assert.h>
#include <stddef.h>
#include <string.h>

#include "../core/libpcsxcore/r3000a.h"
#include "rv32rec.h"
#include "rv32rec_decode.h"
#include "rv32rec_site.h"

enum {
	X0 = 0, RA = 1, SP = 2, T0 = 5, T1 = 6, T2 = 7, S0 = 8, S1 = 9,
	A0 = 10, A1 = 11, A2 = 12, A3 = 13, A4 = 14, A5 = 15, A6 = 16, A7 = 17,
	S2 = 18, S3 = 19, S4 = 20, S5 = 21, S6 = 22, S7 = 23, S8 = 24, S9 = 25,
	S10 = 26, S11 = 27, T3 = 28, T4 = 29, T5 = 30, T6 = 31,
};

/* Guest registers held in callee-saved host registers while generated
   code runs, also across linked blocks; psxRegs has them only outside
   generated code and around exec_one(). The pool never holds them. */
static const u8 fixed_guest[] = { 2, 3, 4, 16, 1, 31, 29 };	/* v0 v1 a0 s0 at ra sp */
static const u8 fixed_host[] = { S5, S6, S7, S8, S9, S10, S11 };
static const u8 fixed_reg[32] = {
	[1] = S9, [2] = S5, [3] = S6, [4] = S7, [16] = S8, [29] = S11, [31] = S10,
};
#define FIXED	(sizeof(fixed_guest) / sizeof(fixed_guest[0]))

/* Host registers that cache guest registers within a block. Calls do
   not keep them. */
static const u8 pool[] = { T3, T4, T5, T6, A4, A5, A6, A7 };
_Static_assert(sizeof(pool) == RV32REC_POOL, "pool size");
#define POOL	(sizeof(pool) / sizeof(pool[0]))

#define OFF(field) ((int)offsetof(psxRegisters, field))
#define GPR(n) (OFF(GPR.r) + 4 * (n))

_Static_assert(offsetof(psxRegisters, ptrs.memWLUT) < 2048
	&& offsetof(psxRegisters, biosBranchCheck) < 2048
	&& offsetof(psxRegisters, subCycleStep) < 2048
	&& offsetof(psxRegisters, muldivBusyCycle) < 2048
	&& offsetof(psxRegisters, gteBusyCycle) < 2048
	&& offsetof(psxRegisters, CP2D.r[31]) < 2048
	&& offsetof(psxRegisters, CP2C.r[31]) < 2048
	&& offsetof(psxRegisters, code) < 2048
	&& offsetof(psxRegisters, branching) < 2048,
	"registers must be reachable with a 12-bit offset");

/* The branch of a delay slot, for an exception there. The condition
   operands are in x and y; with reg, the target is in s2. */
struct slot_branch {
	u32 code, pc, target;
	s8 x, y;
	u8 reg;
};

/* An overflow exit at the instruction word in fault, with its branch for
   a delay slot */
struct trap {
	u8 *site;
	struct rv32_site fault;
	u32 word;
	struct slot_branch br;
	u8 dyn;	/* the runtime load in slot dloadSel is pending */
};

/* A memory access that the LUT or the page check sends to its helper.
   The helper adds st.pending + 1 instructions to the cycle count first;
   the registers in st.cached, set at the branch to the slow path (regs),
   are reloaded after the call. */
struct slow {
	u8 *site[2];
	u8 *cont;
	struct rv32_site st;
	int regs;
	uintptr_t fn;
	int store;
	/* Store not in a delay slot: exits with pc = next when asked */
	int exit;
	u32 next;
	/* Scratchpad test called first (rv32rec_shared()), or 0 */
	uintptr_t spad;
};

/* A load pending in generated code: its register, or 0, and the JIT word
   (env->pend) that holds its value */
struct pend {
	u8 reg, word;
};

struct gen {
	u8 *p, *base;
	const struct rv32rec_env *env;
	struct rv32rec_exit *exits;
	unsigned nexits;
	struct trap *trap;
	unsigned ntrap;
	struct slow *slow;
	unsigned nslow;
	/* The instruction being translated */
	struct {
		u32 pc;
		u8 bd;
	} at;
	/* Loads pending as the interpreter slots have them. At the boundary
	   before an instruction: ready (its step applies it) and delayed
	   (the step after). During an instruction: cur, the former delayed
	   one, applied by the next step. */
	struct pend ready, delayed, cur;
	/* step: a pending step block (one instruction, unlinked exits).
	   dyn: cur is the runtime load in slot dloadSel, after the step. */
	u8 step, dyn;
	/* Guest words read so far, including ones looked at past the end */
	unsigned seen;
	/* The guest register in each pool register, or -1. Memory always
	   holds the current values; pinned ones hold operands of the
	   instruction being translated. */
	s8 cached[POOL];
	unsigned victim, pinned;
	/* The end of the output, for optional code; NULL for none */
	u8 *end;
};

/* Instructions are stored as halfwords, so 32-bit ones may be 2-byte
   aligned. */
static void emit16(struct gen *g, u16 h)
{
	*(u16 *)g->p = h;
	g->p += 2;
}

static void emit(struct gen *g, u32 w)
{
	emit16(g, w);
	emit16(g, w >> 16);
}

static u32 read32(const u8 *p)
{
	return ((const u16 *)p)[0] | (u32)((const u16 *)p)[1] << 16;
}

static void write32(u8 *p, u32 w)
{
	((u16 *)p)[0] = w;
	((u16 *)p)[1] = w >> 16;
}

static u32 r_type(u32 f7, int rs2, int rs1, u32 f3, int rd, u32 op)
{
	return f7 << 25 | rs2 << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static u32 i_type(s32 imm, int rs1, u32 f3, int rd, u32 op)
{
	return (u32)imm << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static u32 s_type(s32 imm, int rs2, int rs1, u32 f3)
{
	return ((u32)imm >> 5 & 0x7f) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
		| ((u32)imm & 0x1f) << 7 | 0x23;
}

static u32 b_type(s32 off, int rs2, int rs1, u32 f3)
{
	u32 o = off;
	return (o >> 12 & 1) << 31 | (o >> 5 & 0x3f) << 25 | rs2 << 20 | rs1 << 15
		| f3 << 12 | (o >> 1 & 0xf) << 8 | (o >> 11 & 1) << 7 | 0x63;
}

static u32 j_type(s32 off, int rd)
{
	u32 o = off;
	return (o >> 20 & 1) << 31 | (o >> 1 & 0x3ff) << 21 | (o >> 11 & 1) << 20
		| (o >> 12 & 0xff) << 12 | rd << 7 | 0x6f;
}

#define ADD(rd, a, b)	r_type(0x00, b, a, 0, rd, 0x33)
#define SUB(rd, a, b)	r_type(0x20, b, a, 0, rd, 0x33)
#define SLL(rd, a, b)	r_type(0x00, b, a, 1, rd, 0x33)
#define SLT(rd, a, b)	r_type(0x00, b, a, 2, rd, 0x33)
#define SLTU(rd, a, b)	r_type(0x00, b, a, 3, rd, 0x33)
#define XOR(rd, a, b)	r_type(0x00, b, a, 4, rd, 0x33)
#define SRL(rd, a, b)	r_type(0x00, b, a, 5, rd, 0x33)
#define SRA(rd, a, b)	r_type(0x20, b, a, 5, rd, 0x33)
#define OR(rd, a, b)	r_type(0x00, b, a, 6, rd, 0x33)
#define AND(rd, a, b)	r_type(0x00, b, a, 7, rd, 0x33)
#define MUL(rd, a, b)	r_type(0x01, b, a, 0, rd, 0x33)
#define MULH(rd, a, b)	r_type(0x01, b, a, 1, rd, 0x33)
#define MULHU(rd, a, b)	r_type(0x01, b, a, 3, rd, 0x33)
#define DIV(rd, a, b)	r_type(0x01, b, a, 4, rd, 0x33)
#define DIVU(rd, a, b)	r_type(0x01, b, a, 5, rd, 0x33)
#define REM(rd, a, b)	r_type(0x01, b, a, 6, rd, 0x33)
#define REMU(rd, a, b)	r_type(0x01, b, a, 7, rd, 0x33)
#define CLZ(rd, a)	i_type(0x600, a, 1, rd, 0x13)
#define ADDI(rd, a, i)	i_type(i, a, 0, rd, 0x13)
#define SLTI(rd, a, i)	i_type(i, a, 2, rd, 0x13)
#define SLTIU(rd, a, i)	i_type(i, a, 3, rd, 0x13)
#define XORI(rd, a, i)	i_type(i, a, 4, rd, 0x13)
#define ORI(rd, a, i)	i_type(i, a, 6, rd, 0x13)
#define ANDI(rd, a, i)	i_type(i, a, 7, rd, 0x13)
#define SLLI(rd, a, i)	i_type(i, a, 1, rd, 0x13)
#define SRLI(rd, a, i)	i_type(i, a, 5, rd, 0x13)
#define SRAI(rd, a, i)	i_type(0x400 | (i), a, 5, rd, 0x13)
#define LB(rd, a, i)	i_type(i, a, 0, rd, 0x03)
#define LH(rd, a, i)	i_type(i, a, 1, rd, 0x03)
#define LW(rd, a, i)	i_type(i, a, 2, rd, 0x03)
#define LBU(rd, a, i)	i_type(i, a, 4, rd, 0x03)
#define LHU(rd, a, i)	i_type(i, a, 5, rd, 0x03)
#define SW(rs, a, i)	s_type(i, rs, a, 2)
#define SH(rs, a, i)	s_type(i, rs, a, 1)
#define SB(rs, a, i)	s_type(i, rs, a, 0)
#define BEQ(a, b, off)	b_type(off, b, a, 0)
#define BNE(a, b, off)	b_type(off, b, a, 1)
#define BLT(a, b, off)	b_type(off, b, a, 4)
#define BGE(a, b, off)	b_type(off, b, a, 5)
#define BLTU(a, b, off)	b_type(off, b, a, 6)
#define BGEU(a, b, off)	b_type(off, b, a, 7)
#define JAL(rd, off)	j_type(off, rd)
#define JALR(rd, a, i)	i_type(i, a, 0, rd, 0x67)
#define LUI(rd, v)	(((u32)(v) & 0xfffff000u) | (rd) << 7 | 0x37)
#define AUIPC(rd, v)	(((u32)(v) & 0xfffff000u) | (rd) << 7 | 0x17)
#define NOP		ADDI(X0, X0, 0)
#define C_NOP		0x0001

static int fits12(s32 v)
{
	return v >= -2048 && v < 2048;
}

static void li(struct gen *g, int rd, u32 v)
{
	s32 lo = (s32)(v << 20) >> 20;
	u32 hi = v - (u32)lo;

	if (hi) {
		emit(g, LUI(rd, hi));
		if (lo)
			emit(g, ADDI(rd, rd, lo));
	} else
		emit(g, ADDI(rd, X0, lo));
}

#define RET(reason, branch)	((RV32REC_X_##reason) << 1 | (branch))

#ifdef RV32REC_TEST
struct rv32_meta *rv32rec_meta;
#endif
/* Whether the exit being written leaves a step block's runtime load in
   the slots, for leave_note() */
static u8 rv32rec_dyn;

/* Records an exit for tests. */
static void leave_note(int pc, u32 target, u32 next, int fixed, int dload,
	int ret, int link)
{
#ifdef RV32REC_TEST
	struct rv32_meta *m = rv32rec_meta;
	struct rv32_leave *l;

	if (!m || m->nleave >= sizeof(m->leave) / sizeof(m->leave[0]))
		return;
	l = &m->leave[m->nleave++];
	l->target = target;
	l->next = next;
	l->pc = pc;
	l->fixed = fixed;
	l->dload = dload;
	l->ret = ret;
	l->link = link;
	l->ddyn = rv32rec_dyn;
#else
	(void)pc; (void)target; (void)next; (void)fixed; (void)dload;
	(void)ret; (void)link;
#endif
}

/* Records the ready load of the last exit for tests. */
static void leave_ready(int reg)
{
#ifdef RV32REC_TEST
	if (rv32rec_meta && rv32rec_meta->nleave)
		rv32rec_meta->leave[rv32rec_meta->nleave - 1].dready = reg;
#else
	(void)reg;
#endif
}

/* Records a site for tests. */
static void site_note(int kind, const struct rv32_site *st)
{
#ifdef RV32REC_TEST
	struct rv32_meta *m = rv32rec_meta;

	if (!m || m->nsite >= sizeof(m->site) / sizeof(m->site[0]))
		return;
	m->site[m->nsite].kind = kind;
	m->site[m->nsite].st = *st;
	m->nsite++;
#else
	(void)kind; (void)st;
#endif
}

/* Leaves through the shared exit with ret in a0. */
static void exit_now(struct gen *g, int ret)
{
	emit(g, ADDI(A0, X0, ret));
	emit(g, JALR(X0, S1, 0));
}

static void fixed_store(struct gen *g);
static void fixed_load(struct gen *g);

#define HEAD_EXIT_BYTES 12

size_t rv32rec_stub(void *out)
{
	struct gen g = { .p = out, .base = out };

	/* s2 keeps a branch decision or target across helper calls. s3
	   counts instructions not yet added to the cycle count; s4 is the
	   count at which an event is due. */
	static const u8 saved[] = { RA, S0, S1, S2, S3, S4, S5, S6, S7, S8, S9, S10, S11 };
	unsigned k;

	emit(&g, ADDI(SP, SP, -64));
	for (k = 0; k < sizeof(saved); k++)
		emit(&g, SW(saved[k], SP, 4 * k));
	emit(&g, ADDI(S0, A0, 0));
	fixed_load(&g);
	emit(&g, ADDI(S3, X0, 0));
	emit(&g, ADDI(S4, A2, 0));
	emit(&g, AUIPC(S1, 0));
	emit(&g, ADDI(S1, S1, 12 + HEAD_EXIT_BYTES));
	emit(&g, JALR(X0, A1, 0));
	/* A head check leaves t0 pointing just after its due jump. */
	emit(&g, LW(T1, T0, -RV32REC_CHECK));
	emit(&g, SW(T1, S0, OFF(pc)));
	emit(&g, ADDI(A0, X0, RET(DUE, 1)));
	/* Guest values first, then the caller's registers */
	fixed_store(&g);
	emit(&g, ADDI(A1, S3, 0));
	for (k = 0; k < sizeof(saved); k++)
		emit(&g, LW(saved[k], SP, 4 * k));
	emit(&g, ADDI(SP, SP, 64));
	emit(&g, JALR(X0, RA, 0));
	return g.p - (u8 *)out;
}

/* Sets the target of the 32-bit branch or jump at site. */
/* Set when a branch target is out of range; the block is dropped. */
static int patch_failed;

static void patch(u8 *site, const u8 *target)
{
	u32 w = read32(site);
	ptrdiff_t off = target - site;

	if ((w & 0x7f) == 0x6f) {
		patch_failed |= off < -(1 << 20) || off >= 1 << 20;
		w = j_type(off, w >> 7 & 31);
	} else {
		patch_failed |= off < -4096 || off >= 4096;
		w = b_type(off, 0, 0, 0) | (w & 0x01fff07f);
	}
	write32(site, w);
}

void rv32rec_link(void *slot, u32 slot_addr, u32 target_addr)
{
	s32 off = target_addr - slot_addr;
	s32 lo = (s32)(target_addr << 20) >> 20;

	if (off >= -(1 << 20) && off < (1 << 20)) {
		write32(slot, JAL(X0, off));
		write32((u8 *)slot + 4, NOP);
	} else {
		write32(slot, LUI(T0, target_addr - (u32)lo));
		write32((u8 *)slot + 4, JALR(X0, T0, lo));
	}
}

void rv32rec_unlink(void *slot)
{
	write32(slot, NOP);
	write32((u8 *)slot + 4, NOP);
}

/* Upper bounds for exit_slot(), an overflow exit and a slow access in
   blocks. An overflow exit is up to 21 instructions (in a slot; one
   outside a slot with a pending load commit is 13), a slow store exit up
   to 27 plus the pool reloads with a pending load publish. A step block,
   with its runtime load commits (33 instructions each), stays within
   STEP_BYTES. */
#define EXIT_BYTES 36
#define TRAP_BYTES 112
#define SLOW_BYTES (144 + 4 * POOL)
#define STEP_BYTES (4 * RV32REC_INSN_ROOM)

/* Exits with pc = target through a link slot. After a guest branch, the
   link enters the target at its event check. */
static void exit_slot(struct gen *g, u32 target, int branch)
{
	struct rv32rec_exit *e;

	leave_note(RV32_PC_CONST, target, 0, RV32_FX_HOST, 0,
		branch ? RET(BRANCH, 1) : RET(CUT, 0),
		target != g->env->bios_check && !g->step);
	/* The dispatcher runs the HLE vsync check; step blocks are not
	   linked. */
	if (target != g->env->bios_check && !g->step) {
		if ((uintptr_t)g->p & 2)
			emit16(g, C_NOP);
		e = &g->exits[g->nexits++];
		e->slot = g->p - g->base;
		e->target = target;
		e->check = branch;
		emit(g, NOP);
		emit(g, NOP);
	}
	li(g, T0, target);
	emit(g, SW(T0, S0, OFF(pc)));
	emit(g, ADDI(A0, X0, branch ? RET(BRANCH, 1) : RET(CUT, 0)));
	emit(g, JALR(X0, S1, 0));
}

/* Exits to the dispatcher with pc = target when an event is due or target
   is the HLE vsync check. Otherwise jumps over the exit; returns that
   jump for patching, or NULL when the exit is unconditional. */
static u8 *exit_if_due(struct gen *g, u32 target)
{
	u8 *due, *j;

	if (target != g->env->bios_check) {
		due = g->p;
		emit(g, BGE(S3, S4, 0));
		j = g->p;
		emit(g, JAL(X0, 0));
		patch(due, g->p);
	} else
		j = NULL;
	leave_note(RV32_PC_CONST, target, 0, RV32_FX_HOST, 0, RET(DUE, 1), 0);
	li(g, T0, target);
	emit(g, SW(T0, S0, OFF(pc)));
	exit_now(g, RET(DUE, 1));
	return j;
}

/* Exits to the dispatcher with pc = target and a delay slot load to
   register dload pending, or none. */
static void exit_pc(struct gen *g, u32 target, int ret, int dload)
{
	leave_note(RV32_PC_CONST, target, 0, RV32_FX_HOST, dload, ret, 0);
	li(g, T0, target);
	emit(g, SW(T0, S0, OFF(pc)));
	exit_now(g, ret);
}

/* Writes the fixed block head; see RV32REC_CHECK and RV32REC_BODY. */
static void head(struct gen *g, u32 pc)
{
	write32(g->p, pc);
	g->p += 4;
	leave_note(RV32_PC_CONST, pc, 0, RV32_FX_HOST, 0, RET(DUE, 1), 0);
	emit(g, NOP);
	emit(g, JALR(T0, S1, -HEAD_EXIT_BYTES));
	emit(g, BGE(S3, S4, 4 - RV32REC_CHECK));
}

/* Adds n instructions to s3. */
static void flush_cycles(struct gen *g, unsigned n)
{
	if (!n)
		return;
	if (fits12(n))
		emit(g, ADDI(S3, S3, n));
	else {
		li(g, T1, n);
		emit(g, ADD(S3, S3, T1));
	}
}

/* Sets st to the current instruction, reached in phase with pending
   instructions before it. */
static void site_here(const struct gen *g, struct rv32_site *st,
	unsigned pending, int phase)
{
	st->pc = g->at.pc;
	st->pending = pending;
	st->phase = phase;
	st->bd = g->at.bd;
	st->fixed = RV32_FX_HOST;
	st->dload = g->cur.reg;
	st->dword = g->cur.word;
	st->ddyn = g->dyn;
	memcpy(st->cached, g->cached, sizeof(st->cached));
	st->dirty = 0;
}

/* Records the cached registers at st. */
static void site_regs(const struct gen *g, struct rv32_site *st)
{
	memcpy(st->cached, g->cached, sizeof(st->cached));
}

/* Forgets all cached guest registers, at joins and after calls. */
static void cache_reset(struct gen *g)
{
	for (unsigned k = 0; k < POOL; k++)
		g->cached[k] = -1;
	g->pinned = 0;
}

/* Starts an instruction; operands of earlier ones may be replaced. */
static void cache_begin(struct gen *g)
{
	g->pinned = 0;
}

static int cache_find(const struct gen *g, int r)
{
	for (unsigned k = 0; k < POOL; k++)
		if (g->cached[k] == r)
			return k;
	return -1;
}

/* Returns a pool register for guest register r, which keeps its own one,
   without loading it. Operands of the instruction are not replaced. */
static int cache_slot(struct gen *g, int r)
{
	int k = cache_find(g, r);

	if (k < 0) {
		do
			k = g->victim++ % POOL;
		while (g->pinned >> k & 1);
		g->cached[k] = r;
	}
	g->pinned |= 1u << k;
	return k;
}

/* Returns the host register holding guest register r. */
static int get(struct gen *g, int r, int tmp)
{
	int k;

	(void)tmp;
	if (!r)
		return X0;
	if (fixed_reg[r])
		return fixed_reg[r];
	k = cache_find(g, r);
	if (k >= 0) {
		g->pinned |= 1u << k;
		return pool[k];
	}
	k = cache_slot(g, r);
	emit(g, LW(pool[k], S0, GPR(r)));
	return pool[k];
}

/* Copies guest register r into tmp. */
static int get_copy(struct gen *g, int r, int tmp)
{
	int k;

	if (!r)
		return X0;
	if (fixed_reg[r]) {
		emit(g, ADDI(tmp, fixed_reg[r], 0));
		return tmp;
	}
	k = cache_find(g, r);
	if (k >= 0)
		emit(g, ADDI(tmp, pool[k], 0));
	else
		emit(g, LW(tmp, S0, GPR(r)));
	return tmp;
}

/* Writes guest register r from src; a cached copy of r is dropped. */
static void put(struct gen *g, int r, int src)
{
	int k;

	if (fixed_reg[r]) {
		if (src != fixed_reg[r])
			emit(g, ADDI(fixed_reg[r], src, 0));
		return;
	}
	k = cache_find(g, r);
	emit(g, SW(src, S0, GPR(r)));
	if (k >= 0 && pool[k] != src)
		g->cached[k] = -1;
}

/* Returns the host register that receives guest register r. */
static int dest(struct gen *g, int r)
{
	if (fixed_reg[r])
		return fixed_reg[r];
	return pool[cache_slot(g, r)];
}

/* Puts the load in a0 to register rt in interpreter slot dloadSel, which
   the next step applies, or with ahead, in the other slot. */
static void slot_write(struct gen *g, u32 rt, int ahead)
{
	emit(g, LBU(T0, S0, OFF(dloadSel)));
	if (ahead)
		emit(g, XORI(T0, T0, 1));
	emit(g, ADD(T1, S0, T0));
	emit(g, ADDI(T2, X0, rt));
	emit(g, SB(T2, T1, OFF(dloadReg)));
	emit(g, SLLI(T0, T0, 2));
	emit(g, ADD(T1, S0, T0));
	emit(g, SW(A0, T1, OFF(dloadVal)));
}

static uintptr_t pend_addr(const struct gen *g, int word)
{
	return g->env->pend + 4 * word;
}

/* Writes the pending load p to its register, as a step or a flush. */
static void pend_commit(struct gen *g, const struct pend *p)
{
	if (!p->reg)
		return;
	li(g, T1, pend_addr(g, p->word));
	emit(g, LW(T0, T1, 0));
	put(g, p->reg, T0);
}

/* Puts the pending load p in its interpreter slot for an exit; see
   slot_write(). */
static void pend_publish(struct gen *g, const struct pend *p, int ahead)
{
	if (!p->reg)
		return;
	li(g, T1, pend_addr(g, p->word));
	emit(g, LW(A0, T1, 0));
	slot_write(g, p->reg, ahead);
}

/* The step of the instruction being translated */
static void pend_step(struct gen *g)
{
	pend_commit(g, &g->ready);
	g->ready.reg = 0;
	g->cur = g->delayed;
	g->delayed.reg = 0;
}

/* Makes the load in a0 to rt the delayed one, in a word that cur does not
   use. */
static void pend_new(struct gen *g, u32 rt)
{
	int w = g->cur.reg && !g->cur.word;

	li(g, T1, pend_addr(g, w));
	emit(g, SW(A0, T1, 0));
	g->delayed.reg = rt;
	g->delayed.word = w;
}

/* The runtime load in slot dloadSel: t1 = &psxRegs + sel, t2 = its
   register. Branches to the returned site when there is none. */
static u8 *dyn_slot(struct gen *g)
{
	u8 *none;

	emit(g, LBU(T0, S0, OFF(dloadSel)));
	emit(g, ADD(T1, S0, T0));
	emit(g, LBU(T2, T1, OFF(dloadReg)));
	none = g->p;
	emit(g, BEQ(T2, X0, 0));
	return none;
}

/* Writes the runtime load in slot dloadSel to its register and clears
   the slot, as dloadStep() or dloadFlush(): to psxRegs, and to the host
   register of a fixed one. Host registers hold no newer fixed values
   here. Uses t0-t2. */
static void dyn_commit(struct gen *g)
{
	u8 *none = dyn_slot(g), *skip;

	emit(g, SB(X0, T1, OFF(dloadReg)));
	emit(g, SLLI(T0, T0, 2));
	emit(g, ADD(T1, S0, T0));
	emit(g, LW(T0, T1, OFF(dloadVal)));
	emit(g, SW(X0, T1, OFF(dloadVal)));
	emit(g, SLLI(T1, T2, 2));
	emit(g, ADD(T1, S0, T1));
	emit(g, SW(T0, T1, GPR(0)));
	for (unsigned k = 0; k < FIXED; k++) {
		emit(g, ADDI(T1, X0, fixed_guest[k]));
		skip = g->p;
		emit(g, BNE(T2, T1, 0));
		emit(g, ADDI(fixed_host[k], T0, 0));
		patch(skip, g->p);
	}
	patch(none, g->p);
	/* A cached copy of the register is old. */
	cache_reset(g);
}

/* The runtime load before a branch: flushed before a link and applied by
   the slot's step, which also switches the slots, as doBranch() does. */
static void dyn_slot_step(struct gen *g)
{
	dyn_commit(g);
	emit(g, LBU(T0, S0, OFF(dloadSel)));
	emit(g, XORI(T0, T0, 1));
	emit(g, SB(T0, S0, OFF(dloadSel)));
}

/* Clears the runtime load in slot dloadSel when it is for register r, as
   a write of r does. Uses t0-t2. */
static void dyn_cancel(struct gen *g, u32 r)
{
	u8 *none, *other;

	if (!r)
		return;
	none = dyn_slot(g);
	emit(g, ADDI(T0, X0, r));
	other = g->p;
	emit(g, BNE(T2, T0, 0));
	emit(g, SB(X0, T1, OFF(dloadReg)));
	emit(g, LBU(T0, S0, OFF(dloadSel)));
	emit(g, SLLI(T0, T0, 2));
	emit(g, ADD(T1, S0, T0));
	emit(g, SW(X0, T1, OFF(dloadVal)));
	patch(none, g->p);
	patch(other, g->p);
}

/* Ends a load to rt with its value in a0 in a step block: it cancels a
   runtime load to rt and goes to the other slot, as doLoad() does. */
static void dyn_load(struct gen *g, u32 rt)
{
	if (!rt)
		return;
	dyn_cancel(g, rt);
	slot_write(g, rt, 1);
}

/* Ends the instruction, which wrote register wrote (or 0) normally: a
   write or a load to cur's register cancels it, as dloadRt() and doLoad()
   do. Otherwise cur becomes ready. */
static void pend_done(struct gen *g, u32 wrote)
{
	if (g->cur.reg && g->cur.reg != wrote)
		g->ready = g->cur;
	g->cur.reg = 0;
}

int rv32rec_is_native(u32 code)
{
	struct rv32_op op;

	rv32rec_decode(code, &op);
	return op.kind == RV32_K_NATIVE;
}

/* ADD, ADDI and SUB at fault, in the delay slot of br or with br NULL.
   On overflow, the code leaves to raise the exception without writing
   the result. Uses t0-t2 only, so a1, a2 and s2 keep the branch. */
static void emit_trap_alu(struct gen *g, u32 code,
	const struct rv32_site *fault, const struct slot_branch *br)
{
	int rs = code >> 21 & 31, rt = code >> 16 & 31, rd = code >> 11 & 31;
	s32 imm = (s16)code;
	struct trap *tr;
	int a, b, dst;
	u8 *ok;

	a = get(g, rs, T0);
	if (code >> 26 == 0x08) {
		if (!imm) {
			if (rt)
				put(g, rt, a);
			return;
		}
		if (fits12(imm))
			emit(g, ADDI(T2, a, imm));
		else {
			li(g, T1, imm);
			emit(g, ADD(T2, a, T1));
		}
		ok = g->p;
		emit(g, imm > 0 ? BGE(T2, a, 0) : BGE(a, T2, 0));
		dst = rt;
	} else {
		b = get(g, rt, T1);
		if ((code & 0x3f) == 0x20) {
			emit(g, ADD(T2, a, b));
			emit(g, XOR(T0, a, T2));
			emit(g, XOR(T1, b, T2));
		} else {
			emit(g, SUB(T2, a, b));
			emit(g, XOR(T1, a, b));
			emit(g, XOR(T0, a, T2));
		}
		/* Negative when the sign is wrong. */
		emit(g, AND(T0, T0, T1));
		ok = g->p;
		emit(g, BGE(T0, X0, 0));
		dst = rd;
	}
	tr = &g->trap[g->ntrap++];
	tr->site = g->p;
	tr->fault = *fault;
	tr->word = code;
	tr->dyn = g->dyn;
	if (br)
		tr->br = *br;
	site_regs(g, &tr->fault);
	emit(g, JAL(X0, 0));
	patch(ok, g->p);
	if (dst)
		put(g, dst, T2);
}

/* Translates the native instruction code at fault, in the delay slot
   of br or with br NULL. */
static void emit_native(struct gen *g, u32 code,
	const struct rv32_site *fault, const struct slot_branch *br)
{
	int rs = code >> 21 & 31, rt = code >> 16 & 31, rd = code >> 11 & 31;
	int sa = code >> 6 & 31;
	s32 imm = (s16)code;
	u32 immu = code & 0xffff;
	int a, b, d;

	cache_begin(g);
	if (code >> 26 == 0x08 || (code >> 26 == 0 && (code & 0x3d) == 0x20)) {
		emit_trap_alu(g, code, fault, br);
		return;
	}
	if (code >> 26 == 0) {
		if (!rd)
			return;
		switch (code & 0x3f) {
		case 0x00: case 0x02: case 0x03:
			a = get(g, rt, T0);
			d = dest(g, rd);
			switch (code & 0x3f) {
			case 0x00: emit(g, SLLI(d, a, sa)); break;
			case 0x02: emit(g, SRLI(d, a, sa)); break;
			case 0x03: emit(g, SRAI(d, a, sa)); break;
			}
			break;
		default:
			a = get(g, rs, T0);
			b = get(g, rt, T1);
			d = dest(g, rd);
			switch (code & 0x3f) {
			case 0x04: emit(g, SLL(d, b, a)); break;
			case 0x06: emit(g, SRL(d, b, a)); break;
			case 0x07: emit(g, SRA(d, b, a)); break;
			case 0x21: emit(g, ADD(d, a, b)); break;
			case 0x23: emit(g, SUB(d, a, b)); break;
			case 0x24: emit(g, AND(d, a, b)); break;
			case 0x25: emit(g, OR(d, a, b)); break;
			case 0x26: emit(g, XOR(d, a, b)); break;
			case 0x27: emit(g, OR(d, a, b)); emit(g, XORI(d, d, -1)); break;
			case 0x2a: emit(g, SLT(d, a, b)); break;
			case 0x2b: emit(g, SLTU(d, a, b)); break;
			}
		}
		put(g, rd, d);
		return;
	}

	if (!rt)
		return;
	if (code >> 26 == 0x0f) {
		d = dest(g, rt);
		emit(g, LUI(d, immu << 16));
		put(g, rt, d);
		return;
	}
	a = get(g, rs, T0);
	d = dest(g, rt);
	switch (code >> 26) {
	case 0x09:
		if (fits12(imm)) { emit(g, ADDI(d, a, imm)); break; }
		li(g, T1, imm); emit(g, ADD(d, a, T1)); break;
	case 0x0a:
		if (fits12(imm)) { emit(g, SLTI(d, a, imm)); break; }
		li(g, T1, imm); emit(g, SLT(d, a, T1)); break;
	case 0x0b:
		/* Both compare with the sign-extended immediate as unsigned. */
		if (fits12(imm)) { emit(g, SLTIU(d, a, imm)); break; }
		li(g, T1, imm); emit(g, SLTU(d, a, T1)); break;
	case 0x0c:
		if (immu < 2048) { emit(g, ANDI(d, a, immu)); break; }
		li(g, T1, immu); emit(g, AND(d, a, T1)); break;
	case 0x0d:
		if (immu < 2048) { emit(g, ORI(d, a, immu)); break; }
		li(g, T1, immu); emit(g, OR(d, a, T1)); break;
	case 0x0e:
		if (immu < 2048) { emit(g, XORI(d, a, immu)); break; }
		li(g, T1, immu); emit(g, XOR(d, a, T1)); break;
	}
	put(g, rt, d);
}

/* Translation kinds; see enum rv32_kind */
enum kind {
	K_NATIVE = RV32_K_NATIVE,
	K_OTHER = RV32_K_OTHER,
	K_LOAD = RV32_K_LOAD,
	K_STORE = RV32_K_STORE,
	K_END = RV32_K_END,
};

static enum kind classify(u32 code)
{
	struct rv32_op op;

	rv32rec_decode(code, &op);
	return op.kind;
}

/* Returns nonzero for a branch with a constant target, and the target. */
static int branch_target(u32 code, u32 pc, u32 *target)
{
	u32 ds = pc + 4;

	switch (code >> 26) {
	case 0x01: case 0x04: case 0x05: case 0x06: case 0x07:
		*target = ds + ((u32)(s32)(s16)code << 2);
		return 1;
	case 0x02: case 0x03:
		*target = (ds & 0xf0000000) | (code & 0x3ffffff) << 2;
		return 1;
	}
	return 0;
}

/* Returns nonzero if code may read or write guest register r. */
static int uses_reg(u32 code, u32 r)
{
	struct rv32_op op;

	rv32rec_decode(code, &op);
	return op.legacy_uses >> r & 1;
}

/* Returns the index in env->load or env->store, or -1. */
static int load_index(u32 code)
{
	switch (code >> 26) {
	case 0x20: return 0;
	case 0x24: return 1;
	case 0x21: return 2;
	case 0x25: return 3;
	case 0x23: return 4;
	}
	return -1;
}

/* Returns the index in env->cop2 for MFC2, CFC2, MTC2 or CTC2 with the low
   bits clear, or -1. The interpreter passes those bits to the stall check. */
static int cop2_index(u32 code)
{
	u32 rs = code >> 21 & 31;

	if (code >> 26 != 0x12 || (code & 0x7ff) || (rs & 0x19))
		return -1;
	return rs >> 1;
}

/* Returns nonzero for a GTE command. */
static int is_gte(u32 code)
{
	return code >> 26 == 0x12 && (code >> 25 & 1);
}

/* Returns the index in env->store_partial for SWL or SWR, or -1. */
static int store_partial_index(u32 code)
{
	switch (code >> 26) {
	case 0x2a: return 0;
	case 0x2e: return 1;
	}
	return -1;
}

/* Returns the index in env->cop2_mem for LWC2 or SWC2, or -1. */
static int cop2_mem_index(u32 code)
{
	switch (code >> 26) {
	case 0x32: return 0;
	case 0x3a: return 1;
	}
	return -1;
}

static int store_index(u32 code)
{
	switch (code >> 26) {
	case 0x28: return 0;
	case 0x29: return 1;
	case 0x2b: return 2;
	}
	return -1;
}

/* Calls fn(regs, a1, a2). fn must not use the guest GPRs in psxRegs;
   load, store and COP2 helpers only take their arguments. */
static void call(struct gen *g, uintptr_t fn)
{
	emit(g, ADDI(A0, S0, 0));
	li(g, T1, fn);
	emit(g, JALR(RA, T1, 0));
	cache_reset(g);
}

static void fixed_store(struct gen *g)
{
	for (unsigned k = 0; k < FIXED; k++)
		emit(g, SW(fixed_host[k], S0, GPR(fixed_guest[k])));
}

static void fixed_load(struct gen *g)
{
	for (unsigned k = 0; k < FIXED; k++)
		emit(g, LW(fixed_host[k], S0, GPR(fixed_guest[k])));
}

/* Sets a1 to the address of a load or store. */
static void mem_addr(struct gen *g, u32 code)
{
	s32 imm = (s16)code;
	int a = get(g, code >> 21 & 31, A1);

	if (fits12(imm))
		emit(g, ADDI(A1, a, imm));
	else {
		li(g, T1, imm);
		emit(g, ADD(A1, a, T1));
	}
}

/* Maps a1 to t0. Unmapped accesses and misaligned stores take the slow
   path without changing a1. Loads are aligned by the caller. */
static void lut_addr(struct gen *g, struct slow *sl, int write, unsigned align)
{
	emit(g, SRLI(T0, A1, 19));
	emit(g, SLLI(T0, T0, 2));
	emit(g, LW(T1, S0, write ? OFF(ptrs.memWLUT) : OFF(ptrs.memRLUT)));
	emit(g, ADD(T0, T0, T1));
	emit(g, LW(T0, T0, 0));
	emit(g, ADDI(T1, T0, 1));
	/* Slow paths follow the block, out of conditional branch range. */
	if (align) {
		emit(g, ANDI(T2, A1, align));
		emit(g, BNE(T2, X0, 8));
	}
	emit(g, BNE(T1, X0, 8));
	sl->site[0] = g->p;
	emit(g, JAL(X0, 0));
	emit(g, ADD(T0, T0, A1));
	site_regs(g, &sl->st);
	sl->regs = 1;
}

static struct slow *slow_add(struct gen *g, uintptr_t fn, unsigned n)
{
	struct slow *sl = &g->slow[g->nslow++];

	sl->site[0] = sl->site[1] = NULL;
	site_here(g, &sl->st, n - 1, RV32_PH_DURING);
	sl->regs = 0;
	sl->fn = fn;
	sl->store = sl->exit = 0;
	sl->spad = 0;
	return sl;
}

/* The load with index k of off(t0) into a0 */
static u32 load_insn(int k, int off)
{
	switch (k) {
	case 0: return LB(A0, T0, off);
	case 1: return LBU(A0, T0, off);
	case 2: return LH(A0, T0, off);
	case 3: return LHU(A0, T0, off);
	}
	return LW(A0, T0, off);
}

static void load_at(struct gen *g, int k, int off)
{
	emit(g, load_insn(k, off));
}

/* Loads code into a0 directly from mapped memory, or through its helper
   with n instructions still to add. */
static void emit_load_as(struct gen *g, u32 code, unsigned n, int k)
{
	struct slow *sl = slow_add(g, g->env->load[k], n);
	u32 base = (u32)g->env->ram - 0x80000000u;
	s32 lo = (s32)(base << 20) >> 20;
	u8 *fast, *j;

	sl->spad = g->env->spad_load[k];
	cache_begin(g);
	mem_addr(g, code);
	/* As the interpreter, LH, LHU and LW ignore the low address bits. */
	if (k >= 2)
		emit(g, ANDI(A1, A1, k == 4 ? -4 : -2));
	/* The first 2 MiB of KSEG0 are read without the LUT. */
	emit(g, SRLI(T0, A1, 21));
	emit(g, ADDI(T1, X0, 0x400));
	fast = g->p;
	emit(g, BEQ(T0, T1, 0));
	lut_addr(g, sl, 0, 0);
	load_at(g, k, 0);
	j = g->p;
	emit(g, JAL(X0, 0));
	patch(fast, g->p);
	/* Fold the RAM base's low bits into the load. */
	emit(g, LUI(T0, base - (u32)lo));
	emit(g, ADD(T0, T0, A1));
	load_at(g, k, lo);
	patch(j, g->p);
	sl->cont = g->p;
}

static void emit_load(struct gen *g, u32 code, unsigned n)
{
	emit_load_as(g, code, n, load_index(code));
}

/* Returns nonzero for LWL and LWR. */
static int is_partial(u32 code)
{
	return code >> 26 == 0x22 || code >> 26 == 0x26;
}

/* LWL or LWR with n instructions still to add: reads the aligned word as
   LW does, then merges it into rt in a0 as doLWL() and doLWR() do. The
   address bits come from rs again, which the helper does not change. A
   load to rt pending during the instruction gives the old value. */
static void emit_partial(struct gen *g, u32 code, unsigned n)
{
	int rs = code >> 21 & 31, rt = code >> 16 & 31, old, a;
	s32 imm = (s16)code;

	emit_load_as(g, code, n, 4);
	if (!rt)
		return;
	cache_begin(g);
	a = get(g, rs, T0);
	if (fits12(imm))
		emit(g, ADDI(T1, a, imm));
	else {
		li(g, T1, imm);
		emit(g, ADD(T1, a, T1));
	}
	emit(g, ANDI(T1, T1, 3));
	emit(g, SLLI(T1, T1, 3));
	if ((u32)rt == g->cur.reg) {
		/* t2 holds the mask below */
		li(g, A2, pend_addr(g, g->cur.word));
		emit(g, LW(A2, A2, 0));
		old = A2;
	} else if (g->dyn) {
		/* The runtime load to rt, if any, is the old value. */
		u8 *other;

		old = get(g, rt, T2);
		emit(g, ADDI(A2, old, 0));
		emit(g, LBU(A3, S0, OFF(dloadSel)));
		emit(g, ADD(T2, S0, A3));
		emit(g, LBU(T2, T2, OFF(dloadReg)));
		emit(g, XORI(T2, T2, rt));
		other = g->p;
		emit(g, BNE(T2, X0, 0));
		emit(g, SLLI(A3, A3, 2));
		emit(g, ADD(A3, S0, A3));
		emit(g, LW(A2, A3, OFF(dloadVal)));
		patch(other, g->p);
		old = A2;
	} else
		old = get(g, rt, T2);
	if (code >> 26 == 0x22) {
		/* (old & 0x00ffffff >> 8s) | mem << (24 - 8s) */
		emit(g, ADDI(T0, X0, 24));
		emit(g, SUB(T0, T0, T1));
		emit(g, SLL(A0, A0, T0));
		li(g, T2, 0x00ffffff);
		emit(g, SRL(T2, T2, T1));
	} else {
		/* (old & ~(0xffffffff >> 8s)) | mem >> 8s */
		emit(g, SRL(A0, A0, T1));
		emit(g, ADDI(T2, X0, -1));
		emit(g, SRL(T2, T2, T1));
		emit(g, XORI(T2, T2, -1));
	}
	emit(g, AND(T2, old, T2));
	emit(g, OR(A0, A0, T2));
}

static void cycle_at(struct gen *g);

/* Sets t0 to the cycle count at an instruction with n instructions still
   to add, as add_insns() computes it, without changing the count. Uses t1
   and t2. */
static void cycle_now(struct gen *g, unsigned n)
{
	li(g, T1, n);
	emit(g, ADD(T1, S3, T1));
	cycle_at(g);
}

/* Sets t0 to the cycle count after t1 instructions, as add_insns()
   computes it. Uses t1 and t2. */
static void cycle_at(struct gen *g)
{
	emit(g, LW(T2, S0, OFF(subCycleStep)));
	emit(g, MUL(T0, T1, T2));
	emit(g, MULHU(T1, T1, T2));
	emit(g, LW(T2, S0, OFF(subCycle)));
	emit(g, ADD(T0, T0, T2));
	emit(g, SLTU(T2, T0, T2));
	emit(g, ADD(T1, T1, T2));
	emit(g, SRLI(T0, T0, 16));
	emit(g, SLLI(T1, T1, 16));
	emit(g, OR(T0, T0, T1));
	emit(g, LW(T1, S0, OFF(cycle)));
	emit(g, ADD(T0, T0, T1));
}

/* SXY FIFO, IRGB/ORGB and FLAG accesses keep their helpers. */
static int cop2_inline(int k, int rd)
{
	switch (k) {
	case 0: return rd != 15 && rd != 28 && rd != 29;
	case 2: return rd != 15 && rd != 28;
	case 3: return rd != 31;
	}
	return 1;
}

/* Emits a transfer with n instructions pending. With stalls enabled,
   busy - now <= 44 calls the helper; otherwise gteBusyCycle becomes now,
   also for rt = 0.
   a1 holds the MTC2/CTC2 value; MFC2/CFC2 return the value in a0. */
static void emit_cop2_inline(struct gen *g, u32 code, unsigned n)
{
	int k = cop2_index(code), rd = code >> 11 & 31;
	struct slow *sl = NULL;

	if (g->env->stalls) {
		sl = slow_add(g, g->env->cop2[k], n);
		emit(g, ADDI(A2, X0, rd));	/* helper arguments in a1, a2 */
		sl->store = 1;	/* n goes in a3 */
		/* t1 = 1 at a stall, else busy = now (rv32rec_shared()) */
		li(g, T0, n);
		li(g, T1, g->env->stall);
		emit(g, JALR(RA, T1, 0));
		emit(g, BEQ(T1, X0, 8));
		sl->site[0] = g->p;
		emit(g, JAL(X0, 0));
		site_regs(g, &sl->st);
		sl->regs = 1;
	}
	switch (k) {
	case 0:
		/* MFC2 writes the register back as it reads it. */
		switch (rd) {
		case 1: case 3: case 5: case 8: case 9: case 10: case 11:
			emit(g, LH(A0, S0, OFF(CP2D.r[rd])));
			emit(g, SW(A0, S0, OFF(CP2D.r[rd])));
			break;
		case 7: case 16: case 17: case 18: case 19:
			emit(g, LHU(A0, S0, OFF(CP2D.r[rd])));
			emit(g, SW(A0, S0, OFF(CP2D.r[rd])));
			break;
		default:
			emit(g, LW(A0, S0, OFF(CP2D.r[rd])));
		}
		break;
	case 1:
		emit(g, LW(A0, S0, OFF(CP2C.r[rd])));
		break;
	case 2:
		if (rd == 30) {
			/* LZCR = 1 + clrsb(LZCS): clz(v ^ v >> 31), 32 for 0
			   and -1 */
			emit(g, SW(A1, S0, OFF(CP2D.r[30])));
			emit(g, SRAI(T1, A1, 31));
			emit(g, XOR(T1, A1, T1));
			emit(g, CLZ(T1, T1));
			emit(g, SW(T1, S0, OFF(CP2D.r[31])));
		} else if (rd != 31)
			emit(g, SW(A1, S0, OFF(CP2D.r[rd])));
		break;
	case 3:
		switch (rd) {
		case 4: case 12: case 20: case 26: case 27: case 29: case 30:
			emit(g, SLLI(A1, A1, 16));
			emit(g, SRAI(A1, A1, 16));
		}
		emit(g, SW(A1, S0, OFF(CP2C.r[rd])));
		break;
	}
	if (sl)
		sl->cont = g->p;
}

/* Emits a transfer or calls its helper with n instructions pending.
   MFC2/CFC2 return the value in a0. */
static void emit_cop2(struct gen *g, u32 code, unsigned n)
{
	int k = cop2_index(code), rd = code >> 11 & 31, r;

	cache_begin(g);
	if (k >= 2) {
		r = get(g, code >> 16 & 31, A1);
		if (r != A1)
			emit(g, ADDI(A1, r, 0));
	}
	if (cop2_inline(k, rd)) {
		emit_cop2_inline(g, code, n);
		return;
	}
	emit(g, ADDI(A2, X0, rd));
	li(g, T0, n);
	emit(g, ADD(A3, S3, T0));
	call(g, g->env->cop2[k]);
	/* The GTE stall may move the next event. */
	li(g, T1, g->env->budget);
	emit(g, LW(S4, T1, 0));
}

/* Calls the GTE command helper with n instructions still to add. The
   command reads no GPR. */
static void emit_gte(struct gen *g, u32 code, unsigned n)
{
	cache_begin(g);
	li(g, A1, code);
	li(g, T0, n);
	emit(g, ADD(A2, S3, T0));
	call(g, g->env->gte);
	/* The GTE stall may move the next event. */
	li(g, T1, g->env->budget);
	emit(g, LW(S4, T1, 0));
}

/* Returns the index in env->muldiv of MFHI, MFLO, MULT, MULTU, DIV or
   DIVU, or -1. */
static int muldiv_index(u32 code)
{
	if (code >> 26)
		return -1;
	switch (code & 0x3f) {
	case 0x10: return 0;
	case 0x12: return 1;
	case 0x18: case 0x19: case 0x1a: case 0x1b: return 2 + (code & 3);
	}
	return -1;
}

/* Returns nonzero for MTHI and MTLO. */
static int is_mthilo(u32 code)
{
	return !(code >> 26) && ((code & 0x3f) == 0x11 || (code & 0x3f) == 0x13);
}

/* MTHI and MTLO write HI or LO directly. */
static void emit_mthilo(struct gen *g, u32 code)
{
	int a;

	cache_begin(g);
	a = get(g, code >> 21 & 31, T0);
	emit(g, SW(a, S0, GPR((code & 0x3f) == 0x11 ? 33 : 32)));
}

/* MULT, MULTU, DIV, DIVU, MFHI and MFLO with n instructions still to add,
   as the interpreter runs them, with the multiply and divide stall unless
   DisableStalls. MFHI and MFLO leave the value in a0; a stall runs their
   helper on a slow path. */
static void emit_muldiv(struct gen *g, u32 code, unsigned n)
{
	int k = muldiv_index(code), a, b;
	u8 *br[2];

	cache_begin(g);
	if (k < 2) {
		struct slow *sl = NULL;

		if (g->env->stalls) {
			/* Stalls when busy - cycle <= 37. */
			sl = slow_add(g, g->env->hilo[k], n);
			cycle_now(g, n);
			emit(g, LW(T1, S0, OFF(muldivBusyCycle)));
			emit(g, SUB(T1, T1, T0));
			emit(g, ADDI(T2, X0, 38));
			emit(g, BGEU(T1, T2, 8));
			sl->site[0] = g->p;
			emit(g, JAL(X0, 0));
			site_regs(g, &sl->st);
			sl->regs = 1;
		}
		emit(g, LW(A0, S0, GPR(k ? 32 : 33)));
		if (sl)
			sl->cont = g->p;
		return;
	}
	a = get(g, code >> 21 & 31, T0);
	b = get(g, code >> 16 & 31, T1);
	switch (k) {
	case 2: case 3:
		emit(g, MUL(T0, a, b));
		emit(g, SW(T0, S0, GPR(32)));
		emit(g, k == 2 ? MULH(T0, a, b) : MULHU(T0, a, b));
		emit(g, SW(T0, S0, GPR(33)));
		if (!g->env->stalls)
			return;
		/* 7 + (2 - clz / 11) * 4 with clz of rs ^ (rs >> 21) or rs, | 1;
		   clz * 187 >> 11 is clz / 11 below 32. */
		if (k == 2) {
			emit(g, SRAI(A1, a, 21));
			emit(g, XOR(A1, a, A1));
			emit(g, ORI(A1, A1, 1));
		} else
			emit(g, ORI(A1, a, 1));
		emit(g, CLZ(A1, A1));
		emit(g, ADDI(A2, X0, 187));
		emit(g, MUL(A1, A1, A2));
		emit(g, SRLI(A1, A1, 11));
		emit(g, SLLI(A1, A1, 2));
		emit(g, ADDI(A2, X0, 15));
		emit(g, SUB(A1, A2, A1));
		break;
	case 4:
		/* RV32 gives rs and -1 for a zero divisor and the PS1 results
		   for INT_MIN / -1; LO is 1 for a negative rs over zero. */
		emit(g, DIV(T0, a, b));
		emit(g, REM(T1, a, b));
		br[0] = g->p;
		emit(g, BNE(b, X0, 0));
		br[1] = g->p;
		emit(g, BGE(a, X0, 0));
		emit(g, ADDI(T0, X0, 1));
		patch(br[0], g->p);
		patch(br[1], g->p);
		emit(g, SW(T0, S0, GPR(32)));
		emit(g, SW(T1, S0, GPR(33)));
		if (!g->env->stalls)
			return;
		emit(g, ADDI(A1, X0, 37));
		break;
	case 5:
		/* RV32 gives the PS1 results for a zero divisor. */
		emit(g, DIVU(T0, a, b));
		emit(g, REMU(T1, a, b));
		emit(g, SW(T0, S0, GPR(32)));
		emit(g, SW(T1, S0, GPR(33)));
		if (!g->env->stalls)
			return;
		emit(g, ADDI(A1, X0, 37));
		break;
	}
	cycle_now(g, n);
	emit(g, ADD(T0, T0, A1));
	emit(g, SW(T0, S0, OFF(muldivBusyCycle)));
}

/* Stores code directly into mapped memory without translated code, or
   through its helper with n instructions still to add. In a delay slot,
   a0 is then the helper's exit flag. Otherwise the slow path exits with
   pc = next when the helper asks. */
static void emit_store(struct gen *g, u32 code, unsigned n, int slot, u32 next)
{
	int k = store_index(code);
	struct slow *sl = slow_add(g, g->env->store[k], n);

	sl->store = 1;
	sl->spad = g->env->spad_store[k];
	cache_begin(g);
	mem_addr(g, code);
	if (get_copy(g, code >> 16 & 31, A2) == X0)
		emit(g, ADDI(A2, X0, 0));
	lut_addr(g, sl, 1, k == 2 ? 3 : k);
	/* Pages with translated code go through the helper. */
	emit(g, SRLI(T1, A1, 12));
	emit(g, ANDI(T1, T1, 511));
	li(g, T2, g->env->page_code);
	emit(g, ADD(T1, T1, T2));
	emit(g, LBU(T1, T1, 0));
	emit(g, BEQ(T1, X0, 8));
	sl->site[1] = g->p;
	emit(g, JAL(X0, 0));
	switch (k) {
	case 0: emit(g, SB(A2, T0, 0)); break;
	case 1: emit(g, SH(A2, T0, 0)); break;
	case 2: emit(g, SW(A2, T0, 0)); break;
	}
	if (slot)
		emit(g, ADDI(A0, X0, 0));
	else {
		sl->exit = 1;
		sl->next = next;
	}
	sl->cont = g->p;
}

/* SWL or SWR through its helper with n instructions still to add, with
   rt as the value. In a delay slot, a0 is then the exit flag. Otherwise
   the slow path exits with pc = next when the helper asks. */
static void emit_store_partial(struct gen *g, u32 code, unsigned n, int slot, u32 next)
{
	struct slow *sl = slow_add(g, g->env->store_partial[store_partial_index(code)], n);

	sl->store = 1;
	cache_begin(g);
	mem_addr(g, code);
	if (get_copy(g, code >> 16 & 31, A2) == X0)
		emit(g, ADDI(A2, X0, 0));
	site_regs(g, &sl->st);
	sl->regs = 1;
	sl->site[0] = g->p;
	emit(g, JAL(X0, 0));
	if (!slot) {
		sl->exit = 1;
		sl->next = next;
	}
	sl->cont = g->p;
}

/* LWC2 or SWC2 through its helper with n instructions still to add; no
   GPR is written. In a delay slot, a0 is then the SWC2 exit flag.
   Otherwise the slow path exits after SWC2 with pc = next when the
   helper asks. */
static void emit_cop2_mem(struct gen *g, u32 code, unsigned n, int slot, u32 next)
{
	int k = cop2_mem_index(code);
	struct slow *sl = slow_add(g, g->env->cop2_mem[k], n);

	/* (regs, addr, rt, n) as the store helpers take them */
	sl->store = 1;
	cache_begin(g);
	mem_addr(g, code);
	emit(g, ADDI(A2, X0, code >> 16 & 31));
	site_regs(g, &sl->st);
	sl->regs = 1;
	sl->site[0] = g->p;
	emit(g, JAL(X0, 0));
	if (k && !slot) {
		sl->exit = 1;
		sl->next = next;
	}
	sl->cont = g->p;
}

/* Returns the exit that asks the dispatcher to run code with kind k in
   the interpreter. */
static int request(const struct rv32rec_env *env, u32 code, enum kind k)
{
	u32 target;

	if (k != K_END)
		return RET(EXEC, 0);
	switch (code >> 26) {
	case 0x00:
		switch (code & 0x3f) {
		case 0x08: return RET(JR, 0);
		case 0x09: return RET(JALR, 0);
		}
		/* SYSCALL with any code field; BREAK is END */
		if (!env->precise && (code & 0x3f) == 0x0c)
			return RET(SYSCALL, 0);
		break;
	case 0x10:
		return RET(COP0, 0);
	case 0x3b:
		if (!env->precise)
			return RET(HLE, 0);
		break;
	}
	if (branch_target(code, 0, &target))
		return RET(SLOT, 0);
	return RET(END, 0);
}

/* Returns nonzero if the branch is always taken. */
static int branch_always(u32 code)
{
	u32 rs = code >> 21 & 31, rt = code >> 16 & 31;

	switch (code >> 26) {
	case 0x01: return !rs && (rt & 1);	/* BGEZ(AL) zero */
	case 0x02: case 0x03: return 1;
	case 0x04: return rs == rt;
	case 0x06: return !rs;
	}
	return 0;
}

struct block {
	const u32 *src;
	u32 pc;
	unsigned count;
	u8 *label[RV32REC_BLOCK_INSNS];	/* code at a branch target */
	u8 is_target[RV32REC_BLOCK_INSNS];
	struct {
		u8 *site;
		unsigned to;
	} fix[RV32REC_BLOCK_INSNS];
	unsigned nfix;
};

/* Returns the index of target in the block, or -1. */
static int block_index(const struct block *b, u32 target)
{
	u32 i = (target - b->pc) / 4;

	return !(target & 3) && target >= b->pc && i < b->count ? (int)i : -1;
}

enum {
	SLOT_NATIVE, SLOT_LOAD, SLOT_STORE, SLOT_MULDIV, SLOT_GTE, SLOT_LWC2,
	SLOT_NONE
};

/* Returns how the delay slot runs. With SLOT_NONE, the interpreter runs
   the branch and its slot. */
static int slot_kind(const struct rv32rec_env *env, u32 code)
{
	if (rv32rec_is_native(code))
		return SLOT_NATIVE;
	if (!env->precise && load_index(code) >= 0)
		return SLOT_LOAD;
	if (!env->precise && (store_index(code) >= 0 || store_partial_index(code) >= 0
	    || cop2_mem_index(code) == 1))
		return SLOT_STORE;
	if (!env->precise && cop2_mem_index(code) == 0)
		return SLOT_LWC2;
	if (is_mthilo(code) || muldiv_index(code) >= 0)
		return SLOT_MULDIV;
	if (!env->precise && env->cu2 && is_gte(code))
		return SLOT_GTE;
	return SLOT_NONE;
}

/* Sets s2 to 1 when the conditional branch is taken. */
static void branch_cond(struct gen *g, u32 code, int x, int y)
{
	switch (code >> 26) {
	case 0x01:
		emit(g, SLT(S2, x, X0));
		if (code >> 16 & 1)
			emit(g, XORI(S2, S2, 1));
		break;
	case 0x04:
		emit(g, XOR(S2, x, y));
		emit(g, SLTIU(S2, S2, 1));
		break;
	case 0x05:
		emit(g, XOR(S2, x, y));
		emit(g, SLTU(S2, X0, S2));
		break;
	case 0x06:
		emit(g, SLT(S2, X0, x));
		emit(g, XORI(S2, S2, 1));
		break;
	case 0x07:
		emit(g, SLT(S2, X0, x));
		break;
	}
}

/* Sets branching as doBranch() has it when the delay slot of br raises
   an exception, and the pc after the branch in env->fault. Uses s2. */
static void trap_branch(struct gen *g, const struct slot_branch *br)
{
	u8 *nt;

	if (br->reg) {
		emit(g, ADDI(T0, S2, 0));
		emit(g, ADDI(T1, X0, R3000A_BRANCH_TAKEN));
	} else {
		branch_cond(g, br->code, br->x, br->y);
		emit(g, ADDI(T1, S2, R3000A_BRANCH_NOT_TAKEN));
		li(g, T0, br->pc + 8);
		nt = g->p;
		emit(g, BEQ(S2, X0, 0));
		li(g, T0, br->target);
		patch(nt, g->p);
	}
	emit(g, SB(T1, S0, OFF(branching)));
	li(g, T2, g->env->fault);
	emit(g, SW(T0, T2, offsetof(struct rv32rec_fault, target)));
}

/* Runs the delay slot at pc. Returns the cycles still to add: helpers
   see the cycle count at their instruction, as in the interpreter. A
   load leaves its value in a0; a store leaves the exit flag in a0. */
static unsigned emit_slot(struct gen *g, u32 pc, u32 slot, int kind,
	unsigned pending, const struct slot_branch *br)
{
	struct rv32_site fault;

	g->at.pc = pc;
	g->at.bd = 1;
	switch (kind) {
	case SLOT_NATIVE:
		/* The delay slot keeps a1, a2 and s2. */
		site_here(g, &fault, pending, RV32_PH_DURING);
		emit_native(g, slot, &fault, br);
		return pending + 1;
	case SLOT_LOAD:
		emit_load(g, slot, pending + 1);
		return pending + 1;
	case SLOT_MULDIV:
		/* These keep s2. */
		if (is_mthilo(slot))
			emit_mthilo(g, slot);
		else {
			emit_muldiv(g, slot, pending + 1);
			if (muldiv_index(slot) < 2 && (slot >> 11 & 31))
				put(g, slot >> 11 & 31, A0);
		}
		return pending + 1;
	case SLOT_GTE:
		/* The helper keeps s2. */
		emit_gte(g, slot, pending + 1);
		return pending + 1;
	case SLOT_LWC2:
		emit_cop2_mem(g, slot, pending + 1, 1, 0);
		return pending + 1;
	}
	assert(kind == SLOT_STORE);
	if (cop2_mem_index(slot) == 1)
		emit_cop2_mem(g, slot, pending + 1, 1, 0);
	else if (store_partial_index(slot) >= 0)
		emit_store_partial(g, slot, pending + 1, 1, 0);
	else
		emit_store(g, slot, pending + 1, 1, 0);
	return pending + 1;
}

/* After a store in a delay slot, exits when the store asks to. The next
   pc is target, next or s2 ? target : next as the branch goes. */
static void slot_store_exit(struct gen *g, int always, u32 target, u32 next,
	int reg, int ret)
{
	u8 *ok = g->p, *nt = NULL;

	leave_note(reg ? RV32_PC_S2 : always ? RV32_PC_CONST : RV32_PC_BRANCH,
		target, next, RV32_FX_HOST, 0, ret, 0);
	emit(g, BEQ(A0, X0, 0));
	if (reg)
		emit(g, ADDI(T0, S2, 0));
	else if (always)
		li(g, T0, target);
	else {
		li(g, T0, next);
		nt = g->p;
		emit(g, BEQ(S2, X0, 0));
		li(g, T0, target);
		patch(nt, g->p);
	}
	emit(g, SW(T0, S0, OFF(pc)));
	exit_now(g, ret);
	patch(ok, g->p);
}

/* Leaves the delay slot load in a0 pending for register rt, as the
   interpreter does. The load goes to the slot that the second next
   instruction applies; see doLoad() and dloadStep() in the interpreter. */
static void slot_load_pending(struct gen *g, u32 rt)
{
	slot_write(g, rt, 1);
}

static void see(struct gen *g, unsigned words)
{
	if (g->seen < words)
		g->seen = words;
}

/* Returns nonzero when the instruction at index i, as translated here,
   lets a load before it that it does not read be applied before anything
   can see it pending: it does not exit or request before that load is
   applied or flushed. A load at i may still be a request (joins, room);
   loads do not stop the frame or run other guest code. The callers
   cover word i; the delay slot read here is covered either way. */
static int early_ok(struct gen *g, const struct block *b, unsigned i)
{
	const struct rv32rec_env *env = g->env;
	u32 code = b->src[i], target;

	if (classify(code) == K_NATIVE || is_mthilo(code) || muldiv_index(code) >= 0)
		return 1;
	if (env->precise)
		return 0;
	if (load_index(code) >= 0 || is_partial(code) || cop2_mem_index(code) == 0)
		return 1;
	if (env->cu2 && (cop2_index(code) >= 0 || is_gte(code)))
		return 1;
	if (i + 1 < b->count && (branch_target(code, b->pc + 4 * i, &target)
	    || (code >> 26 == 0 && (code & 0x3e) == 0x08))) {
		see(g, i + 2);
		return slot_kind(env, b->src[i + 1]) != SLOT_NONE;
	}
	return 0;
}

/* Continues at pc after a delay slot load in a0 to a nonzero register.
   The value is written at once if the instruction at pc is in the block,
   does not read it and allows it (early_ok()), and no event is due.
   Otherwise the load stays pending and the block exits. Returns the jump
   to pc for patching, or NULL. */
static u8 *slot_load_next(struct gen *g, const struct block *b, u32 slot,
	u32 pc)
{
	u32 rt = slot >> 16 & 31;
	int i = block_index(b, pc);
	u8 *ok, *j;

	if (i >= 0)
		see(g, i + 1);
	if (i < 0 || pc == g->env->bios_check || uses_reg(b->src[i], rt)
	    || !early_ok(g, b, i)) {
		slot_load_pending(g, rt);
		exit_pc(g, pc, RET(BRANCH, 1), rt);
		return NULL;
	}
	ok = g->p;
	emit(g, BLT(S3, S4, 0));
	slot_load_pending(g, rt);
	exit_pc(g, pc, RET(DUE, 1), rt);
	patch(ok, g->p);
	put(g, rt, A0);
	j = g->p;
	emit(g, JAL(X0, 0));
	return j;
}

/* Loop fast-forward: a back edge whose loop pass qualifies calls env->ff,
   which may skip whole passes up to the next event; see struct
   rv32rec_ff. */

const uint32_t *rv32rec_ff_page;
uint32_t rv32rec_ff_page_pc, rv32rec_ff_lo, rv32rec_ff_hi;

enum { FF_BAD, FF_ALU, FF_LOAD, FF_STORE, FF_BRANCH, FF_J };

/* The kind of a guest instruction a loop pass may contain */
static int ff_kind(u32 code)
{
	u32 op = code >> 26, fn = code & 63, rt = code >> 16 & 31;

	switch (op) {
	case 0x00:
		switch (fn) {
		case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
		case 0x21: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
		case 0x2a: case 0x2b:
			return FF_ALU;
		}
		return FF_BAD;
	case 0x01:
		return rt < 2 ? FF_BRANCH : FF_BAD;
	case 0x02:
		return FF_J;
	case 0x04: case 0x05: case 0x06: case 0x07:
		return FF_BRANCH;
	case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x0e: case 0x0f:
		return FF_ALU;
	case 0x20: case 0x21: case 0x23: case 0x24: case 0x25:
		return FF_LOAD;
	case 0x2b:
		return FF_STORE;
	}
	return FF_BAD;
}

/* The register an instruction writes, or 0 */
static u32 ff_dest(u32 code)
{
	switch (ff_kind(code)) {
	case FF_ALU:
		return code >> 26 ? code >> 16 & 31 : code >> 11 & 31;
	case FF_LOAD:
		return code >> 16 & 31;
	}
	return 0;
}

/* The registers an instruction reads, as a mask */
static u32 ff_reads(u32 code)
{
	u32 op = code >> 26, rs = 1u << (code >> 21 & 31), rt = 1u << (code >> 16 & 31);

	switch (ff_kind(code)) {
	case FF_ALU:
		if (op)
			return op == 0x0f ? 0 : rs;
		return (code & 63) < 4 ? rt : rs | rt;
	case FF_LOAD:
		return rs;
	case FF_STORE:
		return rs | rt;
	case FF_BRANCH:
		return op == 0x04 || op == 0x05 ? rs | rt : rs;
	}
	return 0;
}

struct ff_ctx {
	const struct block *b;
	u32 head, back, bios;
};

struct ff_path {
	unsigned n;
	u32 taken;
	u32 pc[RV32REC_FF_MAX], code[RV32REC_FF_MAX];
};

/* Reads the guest word at pc: from the block, or from the page of the back
   edge. */
static int ff_read(const struct ff_ctx *c, u32 pc, u32 *w)
{
	const struct block *b = c->b;

	if ((pc ^ c->back) & ~0xfffu || pc & 3)
		return 0;
	if (pc - b->pc < 4 * b->count) {
		*w = b->src[(pc - b->pc) / 4];
		return 1;
	}
	if (!rv32rec_ff_page || (pc & ~0xfffu) != rv32rec_ff_page_pc)
		return 0;
	*w = rv32rec_ff_page[(pc & 0xfff) / 4];
	return 1;
}

/* Whether the dispatcher may act at pc: the HLE vsync check or the low
   vectors (exception, A0, B0, C0), as RAM offsets */
static int ff_special(const struct ff_ctx *c, u32 pc)
{
	return (pc & 0x1fffff) < 0x100 || !((pc ^ c->bios) & 0x1fffff);
}

/* Follows one pass to the back edge. Rejects special pcs except in ALU
   delay slots; each other branch has one returning path. */
static int ff_walk(const struct ff_ctx *c, struct ff_path *p, u32 pc)
{
	for (;;) {
		u32 code, slot, target = 0;
		unsigned at;
		int k;

		for (unsigned i = 0; i < p->n; i++)
			if (p->pc[i] == pc)
				return 0;
		if (p->n + 2 > RV32REC_FF_MAX || ff_special(c, pc) || !ff_read(c, pc, &code))
			return 0;
		k = ff_kind(code);
		if (k == FF_BAD)
			return 0;
		if (k != FF_BRANCH && k != FF_J) {
			p->pc[p->n] = pc;
			p->code[p->n++] = code;
			pc += 4;
			continue;
		}
		/* Delay slots: plain ALU instructions */
		if (!ff_read(c, pc + 4, &slot) || ff_kind(slot) != FF_ALU)
			return 0;
		branch_target(code, pc, &target);
		if (ff_special(c, target) || (k != FF_J && ff_special(c, pc + 8)))
			return 0;
		at = p->n;
		p->pc[p->n] = pc;
		p->code[p->n++] = code;
		p->pc[p->n] = pc + 4;
		p->code[p->n++] = slot;
		if (pc == c->back) {
			p->taken |= 1u << at;
			return target == c->head;
		}
		if (k == FF_J) {
			pc = target;
			continue;
		}
		{
			struct ff_path t = *p, nt = *p;
			int a, b;

			t.taken |= 1u << at;
			a = ff_walk(c, &t, target);
			b = ff_walk(c, &nt, pc + 8);
			if (a == b)
				return 0;
			*p = a ? t : nt;
			return 1;
		}
	}
}

/* Values: invariant (registers the pass does not write, constants, and
   what is computed from them only), loaded (a load result, or computed
   from one), or the counter plus a constant */
enum { V_INV, V_LOAD, V_AFF };

/* Checks the data flow of a pass and fills d: one counter at most (a
   register read before it is written, or the one stored word); other
   values recomputed before use; load and store addresses invariant; the
   counter only moved by constants, stored, or compared for equality with
   a register the pass does not write, the pass leaving when equal. */
static int ff_flow(const struct ff_path *p, struct rv32rec_ff *d)
{
	u32 written = 0, seen = 0, carried = 0;
	u8 kind[32] = {0};
	s32 aff[32] = {0}, stored = 0;
	int store = -1, have_store = 0;
	unsigned i;

	memset(d, 0, sizeof(*d));
	d->n = p->n;
	d->taken = p->taken;
	for (i = 0; i < p->n; i++) {
		u32 c = p->code[i], w = ff_dest(c);

		carried |= ff_reads(c) & ~seen & ~1u;
		if (w)
			seen |= 1u << w;
		written |= w ? 1u << w : 0;
		d->code[i] = c;
		if (ff_kind(c) == FF_STORE) {
			if (store >= 0)
				return 0;
			store = i;
		}
	}
	for (i = 0; i < p->n; i++) {
		u32 c = p->code[i], w = ff_dest(c);

		/* A load's next instruction neither reads nor writes it. */
		if (ff_kind(c) == FF_LOAD && w && (ff_reads(p->code[i + 1]) >> w & 1
			|| ff_dest(p->code[i + 1]) == w))
			return 0;
	}
	carried &= written;
	if (store >= 0) {
		u32 c = p->code[store];

		if (carried || written >> (c >> 21 & 31) & 1)
			return 0;
		d->counter = RV32REC_FF_WORD;
		d->reg = c >> 21 & 31;
		d->off = (s16)c;
	} else if (carried) {
		if (carried & (carried - 1))
			return 0;
		d->counter = RV32REC_FF_REG;
		d->reg = __builtin_ctz(carried);
		kind[d->reg] = V_AFF;
	}
	for (i = 0; i < p->n; i++) {
		u32 c = p->code[i], op = c >> 26, rs = c >> 21 & 31, rt = c >> 16 & 31;
		u32 fn = c & 63, w = ff_dest(c), r = ff_reads(c);
		int k = ff_kind(c), v = V_INV;
		s32 a = 0;

		switch (k) {
		case FF_ALU:
			if (!op && (fn == 0x21 || fn == 0x25) && (!rs || !rt)
			    && kind[rs ? rs : rt] == V_AFF) {
				v = V_AFF;
				a = aff[rs ? rs : rt];
			} else if (!op && fn == 0x23 && !rt && kind[rs] == V_AFF) {
				v = V_AFF;
				a = aff[rs];
			} else if (op == 0x09 && kind[rs] == V_AFF) {
				v = V_AFF;
				a = aff[rs] + (s16)c;
			} else if ((r & 1u << rs && kind[rs] == V_AFF)
				   || (r & 1u << rt && kind[rt] == V_AFF))
				return 0;
			else if ((r & 1u << rs && kind[rs] == V_LOAD)
				 || (r & 1u << rt && kind[rt] == V_LOAD))
				v = V_LOAD;
			break;
		case FF_LOAD:
			/* The same address in every pass */
			if (kind[rs] != V_INV)
				return 0;
			v = V_LOAD;
			if (d->counter == RV32REC_FF_WORD && rs == d->reg && (s16)c == d->off) {
				if (op != 0x23)
					return 0;
				v = V_AFF;
				a = have_store ? stored : 0;
			}
			break;
		case FF_STORE:
			if (kind[rt] != V_AFF || aff[rt] == 0)
				return 0;
			have_store = 1;
			stored = aff[rt];
			break;
		case FF_BRANCH:
			if (kind[rs] == V_AFF || (r & 1u << rt && kind[rt] == V_AFF)) {
				u32 other = kind[rs] == V_AFF ? rt : rs;
				int cont = d->taken >> i & 1;

				/* Only ne-continues: the pass leaves when equal. */
				if ((op != 0x05 || !cont) && (op != 0x04 || cont))
					return 0;
				if (kind[other] == V_AFF || written >> other & 1
				    || d->nexit == RV32REC_FF_EXITS)
					return 0;
				d->exit[d->nexit].add = aff[kind[rs] == V_AFF ? rs : rt];
				d->exit[d->nexit++].reg = other;
			}
			break;
		}
		if (w) {
			kind[w] = v;
			aff[w] = a;
		}
	}
	if (d->counter == RV32REC_FF_WORD) {
		if (!have_store)
			return 0;
		d->delta = stored;
	} else if (d->counter == RV32REC_FF_REG) {
		if (kind[d->reg] != V_AFF || !aff[d->reg])
			return 0;
		d->delta = aff[d->reg];
	}
	return 1;
}

/* Passes that must fit the budget before a call */
#ifndef RV32REC_FF_MIN
#define RV32REC_FF_MIN	2
#endif

#define FF_DESC_MAX (sizeof(struct rv32rec_ff) + 4 * RV32REC_FF_MAX)
/* The call sequence around the pass, without it */
#define FF_CODE_BYTES (4 * (8 + 2 * FIXED + 8) + 4)

/* At the taken side of the back edge at pc to target: when the pass
   qualifies and two passes fit the budget, calls env->ff and sets s3 to
   what it returns. Uses only fixed registers afterwards; the pool is
   clobbered on this path only. */
static void emit_ff(struct gen *g, const struct block *b, u32 pc, u32 target)
{
	struct ff_ctx c = { b, target, pc, g->env->bios_check };
	struct ff_path p = { 0 };
	union {
		struct rv32rec_ff d;
		u8 bytes[FF_DESC_MAX];
	} u;
	u8 *check, *skip, *ai, *j, *data;
	size_t size;

	if (!g->env->ff || g->step || target > pc || !g->end
	    || !ff_walk(&c, &p, target) || !ff_flow(&p, &u.d))
		return;
	size = sizeof(u.d) + 4 * p.n;
	if (g->end - g->p < (ptrdiff_t)(FF_CODE_BYTES + size + 2 * RV32REC_INSN_ROOM))
		return;
	for (unsigned i = 0; i < p.n; i++) {
		if (!rv32rec_ff_hi || p.pc[i] < rv32rec_ff_lo)
			rv32rec_ff_lo = p.pc[i];
		if (p.pc[i] + 4 > rv32rec_ff_hi)
			rv32rec_ff_hi = p.pc[i] + 4;
	}
	/* Worth a call when RV32REC_FF_MIN passes fit before the event. */
	check = g->p;
	emit(g, SUB(T0, S4, S3));
	li(g, T1, RV32REC_FF_MIN * p.n + 1);
	skip = g->p;
	emit(g, BLT(T0, T1, 0));
	fixed_store(g);
	ai = g->p;
	emit(g, AUIPC(A1, 0));
	emit(g, ADDI(A1, A1, 0));
	emit(g, ADDI(A2, S3, 0));
	emit(g, ADDI(A3, S4, 0));
	emit(g, ADDI(A0, S0, 0));
	li(g, T1, g->env->ff);
	emit(g, JALR(RA, T1, 0));
	emit(g, ADDI(S3, A0, 0));
	fixed_load(g);
	j = g->p;
	emit(g, JAL(X0, 0));
	if ((uintptr_t)g->p & 2)
		emit16(g, C_NOP);
	data = g->p;
	u.d.site = data - check;
	memcpy(g->p, u.bytes, size);
	g->p += size;
	write32(ai + 4, ADDI(A1, A1, data - ai));
	patch(skip, g->p);
	patch(j, g->p);
}

void *rv32rec_ff_off(struct rv32rec_ff *d)
{
	u8 *check = (u8 *)d - d->site;

	write32(check, JAL(X0, (u8 *)d + sizeof(*d) + 4 * d->n - check));
	return check;
}

/* Translates the branch at index i and its delay slot. The condition and
   link use the registers before the delay slot. Event checks follow the
   delay slot, as in the interpreter. */
static void emit_branch(struct gen *g, struct block *b, unsigned i,
	u32 code, u32 slot, unsigned pending)
{
	u32 op = code >> 26, rs = code >> 21 & 31, rt = code >> 16 & 31;
	u32 pc = b->pc + 4 * i, target = 0, next = pc + 8;
	int always = branch_always(code), kind = slot_kind(g->env, slot);
	int to, load, x = X0, y = X0;
	struct slot_branch br;
	u8 *nt = NULL, *j;

	branch_target(code, pc, &target);
	cache_begin(g);
	if (!always) {
		/* A native slot may change cached registers before the test. */
		x = kind == SLOT_NATIVE ? get_copy(g, rs, A1) : get(g, rs, A1);
		if (op == 0x04 || op == 0x05)
			y = kind == SLOT_NATIVE ? get_copy(g, rt, A2) : get(g, rt, A2);
		/* Helpers keep s2. */
		if (kind != SLOT_NATIVE)
			branch_cond(g, code, x, y);
	}
	/* The load before the branch: flushed before the link, or applied
	   by the slot's step. */
	pend_commit(g, &g->cur);
	g->cur.reg = 0;
	if (g->dyn) {
		dyn_slot_step(g);
		g->dyn = rv32rec_dyn = 0;
	}
	if (op == 0x03 || (op == 0x01 && (rt & 0x1e) == 0x10)) {
		li(g, T0, next);
		put(g, 31, T0);
	}
	br.code = always ? 0x10000000 : code;	/* BEQ zero, zero when always */
	br.pc = pc;
	br.target = target;
	br.x = x;
	br.y = y;
	br.reg = 0;
	pending = emit_slot(g, pc + 4, slot, kind, pending + 1, &br);
	flush_cycles(g, pending);
	if (kind == SLOT_STORE)
		slot_store_exit(g, always, target, next, 0, RET(DIRTY, 1));

	if (!always) {
		nt = g->p;
		if (kind != SLOT_NATIVE)
			emit(g, BEQ(S2, X0, 0));
		else switch (op) {
		case 0x01: emit(g, rt & 1 ? BLT(x, X0, 0) : BGE(x, X0, 0)); break;
		case 0x04: emit(g, BNE(x, y, 0)); break;
		case 0x05: emit(g, BEQ(x, y, 0)); break;
		case 0x06: emit(g, BLT(X0, x, 0)); break;
		case 0x07: emit(g, BGE(X0, x, 0)); break;
		}
	}
	to = block_index(b, target);
	load = kind == SLOT_LOAD && slot >> 16 & 31;
	if (!load)
		emit_ff(g, b, pc, target);
	if (to >= 0 || load) {
		j = load ? slot_load_next(g, b, slot, target) : exit_if_due(g, target);
		if (j) {
			b->fix[b->nfix].site = j;
			b->fix[b->nfix++].to = to;
		}
	} else
		exit_slot(g, target, 1);
	if (nt) {
		patch(nt, g->p);
		j = load ? slot_load_next(g, b, slot, next) : exit_if_due(g, next);
		if (j)
			patch(j, g->p);
	}
}

/* Translates JR or JALR at index i and its delay slot. The target block
   is found in env->blocks and entered at its event check. Low targets,
   where HLE BIOS calls are, and the HLE vsync check return to the
   dispatcher. */
static void emit_jump_reg(struct gen *g, struct block *b, unsigned i,
	u32 code, u32 slot, unsigned pending)
{
	u32 rd = code >> 11 & 31, pc = b->pc + 4 * i;
	int kind = slot_kind(g->env, slot), ret;
	struct slot_branch br;
	u8 *miss[6], *seg;
	unsigned n = 0;

	ret = (code & 0x3f) == 0x08 ? RET(JUMP, 1) : RET(JUMPL, 1);
	cache_begin(g);
	if (get_copy(g, code >> 21 & 31, S2) == X0)
		emit(g, ADDI(S2, X0, 0));
	emit(g, ANDI(S2, S2, -4));
	pend_commit(g, &g->cur);
	g->cur.reg = 0;
	if (g->dyn) {
		dyn_slot_step(g);
		g->dyn = rv32rec_dyn = 0;
	}
	if ((code & 0x3f) == 0x09 && rd) {
		li(g, T0, pc + 8);
		put(g, rd, T0);
	}
	br.code = code;
	br.pc = pc;
	br.target = 0;
	br.x = br.y = X0;
	br.reg = 1;
	pending = emit_slot(g, pc + 4, slot, kind, pending + 1, &br);
	flush_cycles(g, pending);
	/* Keep the JR return reason for the BIOS hook after a store exit. */
	if (kind == SLOT_STORE)
		slot_store_exit(g, 1, 0, 0, 1, ret);
	emit(g, SW(S2, S0, OFF(pc)));
	if (kind == SLOT_LOAD && slot >> 16 & 31) {
		slot_load_pending(g, slot >> 16 & 31);
		leave_note(RV32_PC_SET, 0, 0, RV32_FX_HOST, slot >> 16 & 31, ret, 0);
		exit_now(g, ret);
		return;
	}
	/* Step blocks leave without the block lookup. */
	if (g->step) {
		leave_note(RV32_PC_SET, 0, 0, RV32_FX_HOST, 0, ret, 0);
		exit_now(g, ret);
		return;
	}

	/* RAM segments 0, 4 and 5 below 8 MiB. */
	emit(g, SRLI(T0, S2, 29));
	seg = g->p;
	emit(g, BEQ(T0, X0, 0));
	emit(g, SRLI(T0, T0, 1));
	emit(g, ADDI(T1, X0, 2));
	miss[n++] = g->p;
	emit(g, BNE(T0, T1, 0));
	patch(seg, g->p);
	emit(g, SLLI(T0, S2, 3));
	emit(g, SRLI(T0, T0, 3));
	emit(g, LUI(T1, 0x800000));
	miss[n++] = g->p;
	emit(g, BGEU(T0, T1, 0));
	/* t0 = RAM word; the low words hold the BIOS call vectors. */
	emit(g, SLLI(T0, S2, 11));
	emit(g, SRLI(T0, T0, 13));
	emit(g, ADDI(T1, X0, 0xc0 / 4));
	miss[n++] = g->p;
	emit(g, BGEU(T1, T0, 0));
	/* The dispatcher runs the HLE vsync check. */
	li(g, T1, g->env->bios_check);
	miss[n++] = g->p;
	emit(g, BEQ(S2, T1, 0));
	emit(g, SLLI(T0, T0, 2));
	li(g, T1, g->env->blocks);
	emit(g, ADD(T1, T1, T0));
	emit(g, LW(T1, T1, 0));
	miss[n++] = g->p;
	emit(g, BEQ(T1, X0, 0));
	emit(g, LW(T0, T1, -RV32REC_BODY));
	miss[n++] = g->p;
	emit(g, BNE(T0, S2, 0));
	emit(g, ADDI(T1, T1, RV32REC_CHECK - RV32REC_BODY));
	leave_note(RV32_PC_SET, 0, 0, RV32_FX_HOST, 0, ret, 1);
	emit(g, JALR(X0, T1, 0));
	while (n)
		patch(miss[--n], g->p);
	leave_note(RV32_PC_SET, 0, 0, RV32_FX_HOST, 0, ret, 0);
	exit_now(g, ret);
}

/* Returns the register that the native instruction writes, or 0. */
static u32 native_dest(u32 code)
{
	struct rv32_op op;

	rv32rec_decode(code, &op);
	op.writes &= RV32_GPRS;
	return op.writes ? __builtin_ctzll(op.writes) : 0;
}

/* Ends a load to rt with its value in a0: written at once, or pending for
   the next instruction with dep. Either way a load to cur's register
   cancels cur, as doLoad() does. */
static void load_done(struct gen *g, u32 rt, int dep)
{
	if (dep)
		pend_new(g, rt);
	else if (rt)
		put(g, rt, A0);
	pend_done(g, rt);
}

/* Exits with pc = target before its instruction runs, with the pending
   loads in the interpreter slots. */
static void leave_pending(struct gen *g, u32 target, int ret)
{
	pend_publish(g, &g->ready, 0);
	pend_publish(g, &g->delayed, 1);
	exit_pc(g, target, ret, g->delayed.reg);
	leave_ready(g->ready.reg);
	g->ready.reg = g->delayed.reg = 0;
}

/* Translates the instruction at pc in a step block, with the runtime load
   in slot dloadSel pending; a branch also translates its slot. Sets
   *words. Returns 0 when a step block cannot run it. */
static int step_insn(struct gen *g, struct block *b, u32 pc, const u32 *src,
	unsigned count, unsigned *words)
{
	const struct rv32rec_env *env = g->env;
	u32 code = src[0], rt = code >> 16 & 31, target;
	struct rv32_site st;
	int n;

	g->at.pc = pc;
	g->at.bd = 0;
	*words = 1;
	if (classify(code) == K_NATIVE) {
		site_here(g, &st, 0, RV32_PH_DURING);
		emit_native(g, code, &st, NULL);
		dyn_cancel(g, native_dest(code));
	} else if (!env->precise && load_index(code) >= 0) {
		emit_load(g, code, 1);
		dyn_load(g, rt);
	} else if (!env->precise && is_partial(code)) {
		emit_partial(g, code, 1);
		dyn_load(g, rt);
	} else if (!env->precise && env->cu2 && (n = cop2_index(code) + 1)) {
		emit_cop2(g, code, 1);
		if (n <= 2)
			dyn_load(g, rt);
	} else if (!env->precise && env->cu2 && is_gte(code)) {
		emit_gte(g, code, 1);
	} else if (!env->precise && cop2_mem_index(code) >= 0) {
		emit_cop2_mem(g, code, 1, 0, pc + 4);
	} else if (is_mthilo(code)) {
		emit_mthilo(g, code);
	} else if ((n = muldiv_index(code) + 1)) {
		emit_muldiv(g, code, 1);
		rt = code >> 11 & 31;	/* rd of MFHI and MFLO */
		if (n <= 2 && rt) {
			put(g, rt, A0);
			dyn_cancel(g, rt);
		}
	} else if (!env->precise && store_index(code) >= 0) {
		emit_store(g, code, 1, 0, pc + 4);
	} else if (!env->precise && store_partial_index(code) >= 0) {
		emit_store_partial(g, code, 1, 0, pc + 4);
	} else if (count >= 2 && branch_target(code, pc, &target)
	    && slot_kind(env, src[1]) != SLOT_NONE) {
		emit_branch(g, b, 0, code, src[1], 0);
		/* Not taken */
		exit_slot(g, pc + 8, 1);
		*words = 2;
		return 1;
	} else if (count >= 2 && !env->precise && code >> 26 == 0
	    && (code & 0x3e) == 0x08 && slot_kind(env, src[1]) != SLOT_NONE) {
		emit_jump_reg(g, b, 0, code, src[1], 0);
		*words = 2;
		return 1;
	} else
		return 0;
	/* The next instruction applies the load left in slot dloadSel. */
	flush_cycles(g, 1);
	exit_pc(g, pc + 4, RET(CUT, 0), 0);
	return 1;
}

/* Calls the resident routine for the SYSCALL at pc: on success, continues
   at pc + 4 through a link slot, entering its block's body as the
   dispatcher would; otherwise falls through to the request exit. */
static void emit_resident(struct gen *g, u32 pc)
{
	u8 *slow;

	li(g, A1, pc);
	li(g, T1, g->env->resident);
	emit(g, JALR(RA, T1, 0));
	cache_reset(g);
	slow = g->p;
	emit(g, BEQ(A0, X0, 0));
	exit_slot(g, pc + 4, 0);
	patch(slow, g->p);
}

static size_t translate(void *out, size_t room,
	const struct rv32rec_env *env, u32 pc,
	const u32 *src, unsigned count, unsigned *words, unsigned *covered,
	struct rv32rec_exit *exits, unsigned *nexits, int *first, int step)
{
	static struct block b;
	u8 *end = (u8 *)out + room;
	static struct trap traps[RV32REC_BLOCK_INSNS];
	static struct slow slows[RV32REC_BLOCK_INSNS];
	struct gen g = { .p = out, .base = out, .env = env, .exits = exits,
		.trap = traps, .slow = slows, .end = (u8 *)out + room };
	unsigned i = 0, pending = 0, n, f;
	int resident;
	enum kind k;
	struct rv32_site st;
	int to, dep, early, ret;
	u32 target, rt;
	u8 *br;

	if (count > RV32REC_BLOCK_INSNS)
		count = RV32REC_BLOCK_INSNS;
	patch_failed = 0;
	rv32rec_ff_lo = rv32rec_ff_hi = 0;
	b.src = src;
	b.pc = pc;
	b.count = count;
	b.nfix = 0;
	for (i = 0; i < count; i++) {
		b.label[i] = NULL;
		b.is_target[i] = 0;
	}
	for (i = 0; i < count; i++)
		if (branch_target(src[i], pc + 4 * i, &target)
		    && (to = block_index(&b, target)) >= 0)
			b.is_target[to] = 1;

	i = 0;
	rv32rec_dyn = 0;
	if (step && (!count || room < STEP_BYTES))
		return 0;
	head(&g, pc);
	cache_reset(&g);
	if (step) {
		/* The instruction's step: apply slot dloadSel, then switch to
		   the other one. */
		g.step = 1;
		dyn_commit(&g);
		emit(&g, LBU(T0, S0, OFF(dloadSel)));
		emit(&g, XORI(T0, T0, 1));
		emit(&g, SB(T0, S0, OFF(dloadSel)));
		g.dyn = rv32rec_dyn = 1;
		/* No branch target is in the block. */
		b.count = 0;
		if (!step_insn(&g, &b, pc, src, count, &i))
			return 0;
		goto done;
	}
	while (i < count && end - g.p >= RV32REC_INSN_ROOM + EXIT_BYTES * b.nfix
	       + TRAP_BYTES * g.ntrap + SLOW_BYTES * g.nslow) {
		if (b.is_target[i]) {
			assert(!g.ready.reg && !g.delayed.reg);
			flush_cycles(&g, pending);
			pending = 0;
			b.label[i] = g.p;
			/* Other paths join here. */
			cache_reset(&g);
		}
		g.at.pc = pc + 4 * i;
		g.at.bd = 0;
		k = classify(src[i]);
		if (k == K_NATIVE) {
			pend_step(&g);
			site_here(&g, &st, pending, RV32_PH_DURING);
			emit_native(&g, src[i], &st, NULL);
			/* Only a pending load needs the written register. */
			pend_done(&g, g.cur.reg ? native_dest(src[i]) : 0);
			i++;
			pending++;
			continue;
		}
		rt = src[i] >> 16 & 31;
		/* A load is written at once when the next instruction does not
		   read it and allows it, with room left for that instruction;
		   otherwise it stays pending for that instruction, see struct
		   pend. A pending load needs the next two instructions not to be
		   joins, so labels have no pending load. */
		early = 0;
		/* The check reads the next word of a load. */
		if (rt && i + 1 < count && !env->precise
		    && (load_index(src[i]) >= 0 || is_partial(src[i])
			|| (env->cu2 && (unsigned)cop2_index(src[i]) < 2))) {
			see(&g, i + 2);
			early = !uses_reg(src[i + 1], rt) && early_ok(&g, &b, i + 1)
				&& end - g.p >= 2 * RV32REC_INSN_ROOM + EXIT_BYTES * b.nfix
				+ TRAP_BYTES * g.ntrap + SLOW_BYTES * (g.nslow + 2);
		}
		dep = rt && i + 1 < count && !early
			&& !b.is_target[i + 1] && (i + 2 >= count || !b.is_target[i + 2]);
		if (!env->precise && (n = load_index(src[i]) + 1)
		    && i + 1 < count && (!rt || early || dep)) {
			pend_step(&g);
			emit_load(&g, src[i], ++pending);
			load_done(&g, rt, dep);
			if (g.seen < i + 2)
				g.seen = i + 2;
			i++;
			continue;
		}
		/* LWL and LWR on the same condition */
		if (!env->precise && is_partial(src[i])
		    && i + 1 < count && (!rt || early || dep)) {
			pend_step(&g);
			emit_partial(&g, src[i], ++pending);
			load_done(&g, rt, dep);
			if (g.seen < i + 2)
				g.seen = i + 2;
			i++;
			continue;
		}
		/* MFC2 and CFC2 on the same condition; MTC2 and CTC2 */
		if (!env->precise && env->cu2 && (n = cop2_index(src[i]) + 1)
		    && (n > 2 || (i + 1 < count && (!rt || early || dep)))) {
			pend_step(&g);
			emit_cop2(&g, src[i], ++pending);
			if (n <= 2) {
				load_done(&g, rt, dep);
				if (g.seen < i + 2)
					g.seen = i + 2;
			} else
				pend_done(&g, 0);
			i++;
			continue;
		}
		if (!env->precise && env->cu2 && is_gte(src[i])) {
			pend_step(&g);
			emit_gte(&g, src[i++], ++pending);
			pend_done(&g, 0);
			continue;
		}
		if (!env->precise && cop2_mem_index(src[i]) >= 0) {
			pend_step(&g);
			emit_cop2_mem(&g, src[i], ++pending, 0, pc + 4 * (i + 1));
			pend_done(&g, 0);
			i++;
			continue;
		}
		if (is_mthilo(src[i])) {
			pend_step(&g);
			emit_mthilo(&g, src[i++]);
			pend_done(&g, 0);
			pending++;
			continue;
		}
		if ((n = muldiv_index(src[i]) + 1)) {
			pend_step(&g);
			emit_muldiv(&g, src[i], ++pending);
			rt = src[i] >> 11 & 31;	/* rd of MFHI and MFLO */
			if (n <= 2 && rt)
				put(&g, rt, A0);
			pend_done(&g, n <= 2 ? rt : 0);
			i++;
			continue;
		}
		if (!env->precise && store_index(src[i]) >= 0) {
			pend_step(&g);
			emit_store(&g, src[i], ++pending, 0, pc + 4 * (i + 1));
			pend_done(&g, 0);
			i++;
			continue;
		}
		if (!env->precise && store_partial_index(src[i]) >= 0) {
			pend_step(&g);
			emit_store_partial(&g, src[i], ++pending, 0, pc + 4 * (i + 1));
			pend_done(&g, 0);
			i++;
			continue;
		}
		if (i + 1 < count && branch_target(src[i], pc + 4 * i, &target)
		    && slot_kind(env, src[i + 1]) != SLOT_NONE) {
			pend_step(&g);
			emit_branch(&g, &b, i, src[i], src[i + 1], pending);
			cache_reset(&g);
			pending = 0;
			i += 2;
			if (branch_always(src[i - 2]))
				goto done;
			continue;
		}
		if (i + 1 < count && !env->precise && src[i] >> 26 == 0
		    && (src[i] & 0x3e) == 0x08
		    && slot_kind(env, src[i + 1]) != SLOT_NONE) {
			pend_step(&g);
			emit_jump_reg(&g, &b, i, src[i], src[i + 1], pending);
			i += 2;
			goto done;
		}

		/* The dispatcher runs the instruction in the interpreter with
		   its own load step, and continues at the pc that it leaves;
		   a load still pending then goes to the next step. */
		site_here(&g, &st, pending, RV32_PH_BEFORE);
		site_note(RV32_SITE_EXEC, &st);
		flush_cycles(&g, pending);
		pending = 0;
		ret = request(env, src[i], k);
		resident = ret == RET(SYSCALL, 0) && src[i] == 0x0000000c
			&& env->resident && env->hle && !g.ready.reg && !g.delayed.reg;
		/* The block is only this exit: no load is pending at the start.
		   A resident SYSCALL needs the block entered. */
		if (first && !i)
			*first = resident ? 0 : ret;
		if (resident)
			emit_resident(&g, pc + 4 * i);
		leave_pending(&g, pc + 4 * i, ret);
		/* The exit depends on the word at pc, and on its delay slot
		   for a branch or jump. */
		n = i + 1;
		if (i + 1 < count && (branch_target(src[i], pc + 4 * i, &target)
		    || (src[i] >> 26 == 0 && (src[i] & 0x3e) == 0x08)))
			n = i + 2;
		if (g.seen < n)
			g.seen = n;
		/* A resident SYSCALL is translated. */
		i += resident;
		goto done;
	}

	/* A block cut by its size continues without a branch test, through
	   the dispatcher when loads are pending. */
	flush_cycles(&g, pending);
	if (g.ready.reg || g.delayed.reg)
		leave_pending(&g, pc + 4 * i, RET(CUT, 0));
	else
		exit_slot(&g, pc + 4 * i, 0);
done:
	/* Targets without code, such as delay slots, exit to the dispatcher. */
	for (f = 0; f < b.nfix; f++) {
		if (b.label[b.fix[f].to]) {
			patch(b.fix[f].site, b.label[b.fix[f].to]);
			continue;
		}
		patch(b.fix[f].site, g.p);
		exit_slot(&g, pc + 4 * b.fix[f].to, 1);
	}
	for (f = 0; f < g.ntrap; f++) {
		struct trap *tr = &g.trap[f];

		patch(tr->site, g.p);
		site_note(RV32_SITE_TRAP, &tr->fault);
		/* dloadFlush() commits the load pending at the fault. */
		if (tr->dyn)
			dyn_commit(&g);
		rv32rec_dyn = 0;
		if (tr->fault.dload) {
			struct pend p = { tr->fault.dload, tr->fault.dword };

			pend_commit(&g, &p);
		}
		/* The faulting instruction's cycles count. */
		flush_cycles(&g, tr->fault.pending + 1);
		li(&g, T0, tr->word);
		emit(&g, SW(T0, S0, OFF(code)));
		if (tr->fault.bd)
			trap_branch(&g, &tr->br);
		exit_pc(&g, tr->fault.pc, tr->fault.bd ? RET(OVBD, 0) : RET(OV, 0), 0);
	}
	for (f = 0; f < g.nslow; f++) {
		struct slow *sl = &g.slow[f];

		patch(sl->site[0], g.p);
		if (sl->site[1])
			patch(sl->site[1], g.p);
		assert(sl->regs);
		site_note(RV32_SITE_SLOW, &sl->st);
		rv32rec_dyn = sl->st.ddyn;
		if (sl->spad) {
			/* Returns here at a hit, after this jump otherwise */
			li(&g, T1, sl->spad);
			emit(&g, JALR(RA, T1, 0));
			br = g.p;
			emit(&g, JAL(X0, 0));
			patch(br, sl->cont);
		}
		li(&g, T0, sl->st.pending + 1);
		emit(&g, ADD(sl->store ? A3 : A2, S3, T0));
		call(&g, sl->fn);
		/* The helper may move the next event. */
		li(&g, T1, env->budget);
		emit(&g, LW(S4, T1, 0));
		/* The code after the access uses the registers cached there. */
		for (unsigned k = 0; k < POOL; k++)
			if (sl->st.cached[k] >= 0)
				emit(&g, LW(pool[k], S0, GPR(sl->st.cached[k])));
		if (sl->exit) {
			br = g.p;
			emit(&g, BEQ(A0, X0, 0));
			flush_cycles(&g, sl->st.pending + 1);
			/* After the store, the next step applies the pending
			   load. */
			if (sl->st.dload) {
				struct pend p = { sl->st.dload, sl->st.dword };

				pend_publish(&g, &p, 0);
			}
			exit_pc(&g, sl->next, RET(DIRTY, 0), 0);
			leave_ready(sl->st.dload);
			patch(br, g.p);
		}
		br = g.p;
		emit(&g, JAL(X0, 0));
		patch(br, sl->cont);
	}
	assert(!step || g.p - (u8 *)out <= STEP_BYTES);
	*words = i;
	*covered = i > g.seen ? i : g.seen;
	*nexits = g.nexits;
	return patch_failed ? 0 : g.p - (u8 *)out;
}

/* HLE BIOS RAM layout and cycle charges of the SYSCALL a0 = 1/2 path
   (psxbios.c): psxBiosException 2 * 46, one chain entry 2 * 14, the
   callback 2 * 30 and ReturnFromException 2 * 53. */
enum {
	B_EXCB = 0x100, B_PCB = 0x108, B_EXC_SP = 0x6cf0, B_EEXIT_PTR = 0x75d0,
	B_ENTRY = 0x6da8, B_CALLBACK = 0x1a00,
	B_TCB_SIZE = 192, B_SAVE_CYCLES = 120, B_RETURN_CYCLES = 166,
};

/* The resident routine: rejects jump to one label. */
struct rej {
	u8 *site[160];
	unsigned n;
};

static void rej_add(struct rej *rj, u8 *site)
{
	assert(rj->n < sizeof(rj->site) / sizeof(rj->site[0]));
	rj->site[rj->n++] = site;
}

/* Branches to the reject label; returns nothing to patch here. */
static void rej_branch(struct gen *g, struct rej *rj, u32 insn)
{
	rej_add(rj, g->p);
	emit(g, insn);
}

/* Loads the word at RAM offset off (a2 = RAM) into rd; uses t2. */
static void ram_lw(struct gen *g, int rd, u32 off)
{
	if (fits12(off))
		emit(g, LW(rd, A2, off));
	else {
		li(g, T2, off);
		emit(g, ADD(T2, A2, T2));
		emit(g, LW(rd, T2, 0));
	}
}

/* Rejects unless the word at RAM offset off is v. Uses t0-t2. */
static void ram_is(struct gen *g, struct rej *rj, u32 off, u32 v)
{
	ram_lw(g, T0, off);
	li(g, T1, v);
	rej_branch(g, rj, BNE(T0, T1, 0));
}

/* Sets o to the RAM offset of guest address v for n bytes, or rejects:
   aligned, RAM in segments 0, 4 or 5, the bytes inside the first 2 MiB.
   Uses t0. */
static void ram_range(struct gen *g, struct rej *rj, int o, int v, u32 n)
{
	emit(g, ANDI(T0, v, 3));
	rej_branch(g, rj, BNE(T0, X0, 0));
	li(g, T0, 0x5f800000);
	emit(g, AND(T0, v, T0));
	rej_branch(g, rj, BNE(T0, X0, 0));
	li(g, T0, 0x1fffff);
	emit(g, AND(o, v, T0));
	li(g, T0, 0x200000 - n);
	rej_branch(g, rj, BLTU(T0, o, 0));
}

/* Rejects when the TCB (offset in t3) meets [b, b + m); b is a register
   (breg) or the constant bc. Uses t0 and t1. */
static void tcb_apart(struct gen *g, struct rej *rj, int breg, u32 bc, u32 m)
{
	u8 *skip;

	if (breg)
		emit(g, ADDI(T0, breg, m));
	else
		li(g, T0, bc + m);
	skip = g->p;
	emit(g, BGEU(T3, T0, 0));
	emit(g, ADDI(T1, T3, B_TCB_SIZE));
	if (!breg) {
		li(g, T0, bc);
		breg = T0;
	}
	rej_branch(g, rj, BLTU(breg, T1, 0));
	patch(skip, g->p);
}

/* Rejects unless the u8 field at off of psxRegs is 0. */
static void regs_zero8(struct gen *g, struct rej *rj, int off)
{
	emit(g, LBU(T0, S0, off));
	rej_branch(g, rj, BNE(T0, X0, 0));
}

static void regs_zero32(struct gen *g, struct rej *rj, int off)
{
	emit(g, LW(T0, S0, off));
	rej_branch(g, rj, BNE(T0, X0, 0));
}

size_t rv32rec_resident(void *out, size_t room, const struct rv32rec_env *env,
	const struct rv32rec_resident *rs)
{
	static const u8 fixed_tcb[][2] = {
		{ 1, S9 }, { 2, S5 }, { 3, S6 }, { 4, S7 }, { 16, S8 }, { 29, S11 }, { 31, S10 },
	};
	struct gen g = { .p = out, .base = out, .env = env };
	struct rej rj = { .n = 0 };
	u8 *exit_case, *join, *loop, *done, *next;
	unsigned k, i;

	/* The routine is about 2 KiB. */
	if (room < 4096)
		return 0;
	patch_failed = 0;

	/* G1: interpreter and CPU state of the standard path */
	emit(&g, ADDI(T0, S7, -1));
	emit(&g, SLTIU(T0, T0, 2));
	rej_branch(&g, &rj, BEQ(T0, X0, 0));
	li(&g, T0, 0x80001000);
	rej_branch(&g, &rj, BEQ(S10, T0, 0));
	regs_zero8(&g, &rj, OFF(stop));
	regs_zero8(&g, &rj, OFF(branching));
	regs_zero8(&g, &rj, OFF(dloadReg[0]));
	regs_zero8(&g, &rj, OFF(dloadReg[1]));
	regs_zero32(&g, &rj, OFF(dloadVal[0]));
	regs_zero32(&g, &rj, OFF(dloadVal[1]));
	regs_zero32(&g, &rj, OFF(cpuInRecursion));
	emit(&g, LW(A0, S0, OFF(CP0.n.SR)));
	li(&g, T0, 1u << 16 | 1u << 22);
	emit(&g, AND(T0, A0, T0));
	rej_branch(&g, &rj, BNE(T0, X0, 0));
	emit(&g, LW(T0, S0, OFF(CP0.n.DCIC)));
	emit(&g, SRLI(T0, T0, 23));
	emit(&g, ANDI(T0, T0, 1));
	rej_branch(&g, &rj, BNE(T0, X0, 0));
	emit(&g, LW(T0, S0, OFF(CP0.n.Cause)));
	emit(&g, ANDI(T0, T0, 0x300));
	rej_branch(&g, &rj, BNE(T0, X0, 0));
	li(&g, T1, env->hw + 0x1070);
	emit(&g, LW(T0, T1, 0));
	emit(&g, LW(T1, T1, 4));
	emit(&g, AND(T0, T0, T1));
	rej_branch(&g, &rj, BNE(T0, X0, 0));
	emit(&g, LW(A6, S0, OFF(subCycleStep)));
	rej_branch(&g, &rj, BEQ(A6, X0, 0));
	li(&g, T0, (4u << 16) + 1);
	rej_branch(&g, &rj, BGEU(A6, T0, 0));
	emit(&g, LW(A5, S0, OFF(subCycle)));
	emit(&g, SRLI(T0, A5, 16));
	rej_branch(&g, &rj, BNE(T0, X0, 0));

	/* G2: live code: the SYSCALL, the vector, the handler and the
	   callback's HLE op */
	li(&g, A2, env->ram);
	li(&g, T0, 0x1fffff);
	emit(&g, AND(A3, A1, T0));
	emit(&g, ADD(T0, A2, A3));
	emit(&g, LW(T0, T0, 0));
	emit(&g, ADDI(T1, X0, 0x0c));
	rej_branch(&g, &rj, BNE(T0, T1, 0));
	for (k = 0; k < 4; k++)
		ram_is(&g, &rj, 0x80 + 4 * k, rs->vector[k]);
	li(&g, A0, rs->handler_pc);
	emit(&g, ADD(A0, A2, A0));
	for (k = 0; k < 45; k++) {
		emit(&g, LW(T0, A0, 4 * k));
		li(&g, T1, rs->handler[k]);
		rej_branch(&g, &rj, BNE(T0, T1, 0));
	}
	ram_is(&g, &rj, B_CALLBACK, rs->callback_op);

	/* G3: the standard chain: one entry with the callback. The exception
	   exit pointer is not read: psxBiosException returns once the
	   callback's ReturnFromException has set pc = k0. */
	ram_lw(&g, T1, B_EXCB);
	ram_range(&g, &rj, T6, T1, 32);
	emit(&g, ADD(T0, A2, T6));
	emit(&g, LW(T0, T0, 0));
	li(&g, T1, B_ENTRY);
	rej_branch(&g, &rj, BNE(T0, T1, 0));
	ram_is(&g, &rj, B_ENTRY, 0);
	ram_is(&g, &rj, B_ENTRY + 4, 0);
	ram_is(&g, &rj, B_ENTRY + 8, B_CALLBACK);

	/* G4: PCB and TCB, apart from everything the path reads */
	ram_lw(&g, T1, B_PCB);
	ram_range(&g, &rj, T5, T1, 4);
	emit(&g, ADD(T0, A2, T5));
	emit(&g, LW(T1, T0, 0));
	ram_range(&g, &rj, T3, T1, B_TCB_SIZE);
	emit(&g, ADD(T4, A2, T3));
	tcb_apart(&g, &rj, 0, 0x80, 16);
	tcb_apart(&g, &rj, 0, rs->handler_pc, 4 * 45);
	tcb_apart(&g, &rj, 0, B_PCB, 4);
	tcb_apart(&g, &rj, 0, B_EXCB, 4);
	tcb_apart(&g, &rj, 0, B_EXC_SP, 4);
	tcb_apart(&g, &rj, 0, B_EEXIT_PTR, 4);
	tcb_apart(&g, &rj, T5, 0, 4);
	tcb_apart(&g, &rj, T6, 0, 32);
	tcb_apart(&g, &rj, 0, B_ENTRY, 12);
	tcb_apart(&g, &rj, 0, B_CALLBACK, 4);
	tcb_apart(&g, &rj, A3, 0, 4);
	li(&g, T1, env->page_code);
	emit(&g, SRLI(T0, T3, 12));
	emit(&g, ADD(T0, T1, T0));
	emit(&g, LBU(T0, T0, 0));
	rej_branch(&g, &rj, BNE(T0, X0, 0));
	emit(&g, ADDI(T0, T3, B_TCB_SIZE - 1));
	emit(&g, SRLI(T0, T0, 12));
	emit(&g, ADD(T0, T1, T0));
	emit(&g, LBU(T0, T0, 0));
	rej_branch(&g, &rj, BNE(T0, X0, 0));

	/* G5: the callback runs as an HLE request: its block is built and
	   only makes that request (a missing block would be compiled). */
	li(&g, T1, env->blocks + B_CALLBACK);
	emit(&g, LW(T0, T1, 0));
	rej_branch(&g, &rj, BEQ(T0, X0, 0));
	emit(&g, LW(T1, T0, -RV32REC_BODY));
	li(&g, T2, B_CALLBACK);
	rej_branch(&g, &rj, BNE(T1, T2, 0));
	emit(&g, LW(T1, T0, -RV32REC_BODY - 4));
	emit(&g, ADDI(T2, X0, RET(HLE, 0)));
	rej_branch(&g, &rj, BNE(T1, T2, 0));

	/* G6: no event, root counter or vsync check on the way. a4/a5 are
	   cycle/subCycle with s3 added, as add_insns() would. */
	emit(&g, MUL(T0, S3, A6));
	emit(&g, MULHU(T1, S3, A6));
	emit(&g, ADD(T0, T0, A5));
	emit(&g, SLTU(T2, T0, A5));
	emit(&g, ADD(T1, T1, T2));
	emit(&g, SLLI(A5, T0, 16));
	emit(&g, SRLI(A5, A5, 16));
	emit(&g, SRLI(T0, T0, 16));
	emit(&g, SLLI(T1, T1, 16));
	emit(&g, OR(T0, T0, T1));
	emit(&g, LW(A4, S0, OFF(cycle)));
	emit(&g, ADD(A4, A4, T0));
	/* The vector window, as run_vector() checks it after the SYSCALL */
	emit(&g, ADDI(T0, X0, 1 + 48));
	emit(&g, MUL(T0, T0, A6));
	emit(&g, ADD(T0, T0, A5));
	emit(&g, SRLI(T0, T0, 16));
	emit(&g, LW(T1, S0, OFF(next_interupt)));
	emit(&g, SUB(T1, T1, A4));
	rej_branch(&g, &rj, BGE(T0, T1, 0));
	/* a7 = cycles up to the second branch test: SYSCALL, vector and the
	   HLE op, the BIOS charges, the callback from subCycle 0 */
	emit(&g, ADDI(T0, X0, 1 + 48 + 1));
	emit(&g, MUL(T0, T0, A6));
	emit(&g, ADD(T0, T0, A5));
	emit(&g, SRLI(A7, T0, 16));
	emit(&g, SRLI(T0, A6, 16));
	emit(&g, ADD(A7, A7, T0));
	emit(&g, ADDI(A7, A7, B_SAVE_CYCLES + B_RETURN_CYCLES));
	/* Root counter: age = cycle - start below the period now, and the
	   path shorter than the rest, so no update falls inside it. */
	emit(&g, LW(T0, S0, OFF(psxNextsCounter)));
	emit(&g, LW(T1, S0, OFF(psxNextCounter)));
	emit(&g, SUB(T2, A4, T0));
	rej_branch(&g, &rj, BGEU(T2, T1, 0));
	emit(&g, SUB(T0, T1, T2));
	rej_branch(&g, &rj, BGEU(A7, T0, 0));
	/* Every pending event after the end; no unknown bits */
	emit(&g, LW(T0, S0, OFF(interrupt)));
	emit(&g, SRLI(T1, T0, rs->events));
	rej_branch(&g, &rj, BNE(T1, X0, 0));
	emit(&g, ADDI(T2, S0, OFF(event_cycles)));
	loop = g.p;
	done = g.p;
	emit(&g, BEQ(T0, X0, 0));
	emit(&g, ANDI(T1, T0, 1));
	next = g.p;
	emit(&g, BEQ(T1, X0, 0));
	emit(&g, LW(T1, T2, 0));
	emit(&g, SUB(T1, T1, A4));
	rej_branch(&g, &rj, BGE(A7, T1, 0));
	patch(next, g.p);
	emit(&g, SRLI(T0, T0, 1));
	emit(&g, ADDI(T2, T2, 4));
	emit(&g, JAL(X0, loop - g.p));
	patch(done, g.p);
	/* The vsync check at neither branch test, the callback or the code */
	emit(&g, LW(T0, S0, OFF(biosBranchCheck)));
	rej_branch(&g, &rj, BEQ(T0, A1, 0));
	emit(&g, ADDI(T1, A1, 4));
	rej_branch(&g, &rj, BEQ(T0, T1, 0));
	li(&g, T1, B_CALLBACK);
	rej_branch(&g, &rj, BEQ(T0, T1, 0));
	li(&g, T1, 0x1fffffff);
	emit(&g, AND(T0, T0, T1));
	emit(&g, ADDI(T1, T0, -0x80));
	emit(&g, SLTIU(T1, T1, 16));
	rej_branch(&g, &rj, BNE(T1, X0, 0));
	li(&g, T1, rs->handler_pc);
	emit(&g, SUB(T1, T0, T1));
	emit(&g, SLTIU(T1, T1, 4 * 45));
	rej_branch(&g, &rj, BNE(T1, X0, 0));

	/* Effects: the final state of the path. Between the TCB save and
	   ReturnFromException no code reads the GPRs, so they end as they
	   were except k0 and, for EnterCritical, v0. */
	/* t0 = SR saved in the TCB: pushed by the exception, edited by a0 */
	emit(&g, LW(A0, S0, OFF(CP0.n.SR)));
	emit(&g, ANDI(T0, A0, -64));
	emit(&g, ANDI(T1, A0, 15));
	emit(&g, SLLI(T1, T1, 2));
	emit(&g, OR(T0, T0, T1));
	for (k = 0; k < sizeof(fixed_tcb) / sizeof(fixed_tcb[0]); k++)
		emit(&g, SW(fixed_tcb[k][1], T4, 8 + 4 * fixed_tcb[k][0]));
	for (i = 1; i < 32; i++) {
		int fixed = 0;

		for (k = 0; k < sizeof(fixed_tcb) / sizeof(fixed_tcb[0]); k++)
			fixed |= fixed_tcb[k][0] == i;
		if (fixed || i == 26)
			continue;
		emit(&g, LW(T1, S0, GPR(i)));
		emit(&g, SW(T1, T4, 8 + 4 * i));
	}
	emit(&g, ADDI(T1, X0, 1));
	exit_case = g.p;
	emit(&g, BNE(S7, T1, 0));
	/* EnterCritical: v0 = IRQs were enabled */
	emit(&g, ANDI(T1, T0, 0x404));
	emit(&g, XORI(T1, T1, 0x404));
	emit(&g, SLTIU(S5, T1, 1));
	emit(&g, SW(S5, T4, 8 + 4 * 2));
	emit(&g, ANDI(T0, T0, ~0x404));
	join = g.p;
	emit(&g, JAL(X0, 0));
	patch(exit_case, g.p);
	emit(&g, ORI(T0, T0, 0x404));
	patch(join, g.p);
	emit(&g, ADDI(T1, A1, 4));
	emit(&g, SW(T1, T4, 136));
	emit(&g, SW(T1, S0, GPR(26)));
	emit(&g, LW(T1, S0, GPR(33)));
	emit(&g, SW(T1, T4, 140));
	emit(&g, LW(T1, S0, GPR(32)));
	emit(&g, SW(T1, T4, 144));
	emit(&g, SW(T0, T4, 148));
	emit(&g, ADDI(T1, X0, R3000E_Syscall << 2));
	emit(&g, SW(T1, T4, 152));
	emit(&g, SW(T1, S0, OFF(CP0.n.Cause)));
	emit(&g, SW(A1, S0, OFF(CP0.n.EPC)));
	/* ReturnFromException's SR */
	emit(&g, ANDI(T1, T0, -16));
	emit(&g, ANDI(T2, T0, 0x3c));
	emit(&g, SRLI(T2, T2, 2));
	emit(&g, OR(T1, T1, T2));
	emit(&g, SW(T1, S0, OFF(CP0.n.SR)));
	/* Cycles: the deadline is now at the callback's notify; then the
	   callback step from subCycle 0 and the return charges. */
	emit(&g, ADDI(T0, X0, 1 + 48 + 1));
	emit(&g, MUL(T0, T0, A6));
	emit(&g, ADD(T0, T0, A5));
	emit(&g, SRLI(T0, T0, 16));
	emit(&g, ADD(A4, A4, T0));
	emit(&g, ADDI(A4, A4, B_SAVE_CYCLES));
	emit(&g, SW(A4, S0, OFF(next_interupt)));
	emit(&g, SRLI(T0, A6, 16));
	emit(&g, ADD(A4, A4, T0));
	emit(&g, ADDI(A4, A4, B_RETURN_CYCLES));
	emit(&g, SW(A4, S0, OFF(cycle)));
	emit(&g, SLLI(T0, A6, 16));
	emit(&g, SRLI(T0, T0, 16));
	emit(&g, SW(T0, S0, OFF(subCycle)));
	li(&g, T0, rs->callback_op);
	emit(&g, SW(T0, S0, OFF(code)));
	emit(&g, ADDI(T0, X0, 1));
	emit(&g, SB(T0, S0, OFF(dloadSel)));
	emit(&g, ADDI(T0, X0, R3000A_BRANCH_HLE_RETURN));
	emit(&g, SB(T0, S0, OFF(branchSeen)));
	/* The deadline is now, as the notify left it. */
	emit(&g, ADDI(S3, X0, 0));
	emit(&g, ADDI(S4, X0, 0));
	li(&g, T0, env->budget);
	emit(&g, SW(X0, T0, 0));
	emit(&g, ADDI(A0, X0, 1));
	emit(&g, JALR(X0, RA, 0));

	/* Rejected before any guest effect */
	for (k = 0; k < rj.n; k++)
		patch(rj.site[k], g.p);
	emit(&g, ADDI(A0, X0, 0));
	emit(&g, JALR(X0, RA, 0));
	if (patch_failed || (size_t)(g.p - (u8 *)out) > room)
		return 0;
	return g.p - (u8 *)out;
}

size_t rv32rec_translate(void *out, size_t room,
	const struct rv32rec_env *env, u32 pc,
	const u32 *src, unsigned count, unsigned *words, unsigned *covered,
	struct rv32rec_exit *exits, unsigned *nexits, int *first)
{
	if (first)
		*first = 0;
	return translate(out, room, env, pc, src, count, words, covered,
		exits, nexits, first, 0);
}

size_t rv32rec_translate_step(void *out, size_t room,
	const struct rv32rec_env *env, u32 pc,
	const u32 *src, unsigned count, unsigned *words, unsigned *covered)
{
	unsigned nexits;

	return translate(out, room, env, pc, src, count, words, covered,
		NULL, &nexits, NULL, 1);
}

size_t rv32rec_shared(void *out, u32 addr, size_t room, struct rv32rec_env *env)
{
	static const u32 pages[] = { 0x1f800000, 0x9f800000, 0xbf800000 };
	struct gen g = { .p = out, .base = out };
	s32 lo = (s32)((u32)env->hw << 20) >> 20;
	u8 *b;

	if (room < 512)
		return 0;
	patch_failed = 0;
	/* Loads and stores: the scratchpad as psxmem.c maps it, returning to
	   ra; other addresses return to ra + 4 */
	for (int k = 0; k < 8; k++) {
		int store = k >= 5, size = store ? 1 << (k - 5) : k < 2 ? 1 : k < 4 ? 2 : 4;
		u8 *hit[3];

		if (store)
			env->spad_store[k - 5] = addr + (u32)(g.p - (u8 *)out);
		else
			env->spad_load[k] = addr + (u32)(g.p - (u8 *)out);
		emit(&g, SRLI(T0, A1, 10));
		for (unsigned i = 0; i < 3; i++) {
			emit(&g, LUI(T1, pages[i] >> 10));
			hit[i] = g.p;
			emit(&g, BEQ(T0, T1, 0));
		}
		emit(&g, JALR(X0, RA, 4));
		for (unsigned i = 0; i < 3; i++)
			patch(hit[i], g.p);
		emit(&g, ANDI(T0, A1, 0x400 - size));
		emit(&g, LUI(T1, (u32)env->hw - (u32)lo));
		emit(&g, ADD(T0, T0, T1));
		if (!store)
			emit(&g, load_insn(k, lo));
		else {
			emit(&g, size == 1 ? SB(A2, T0, lo) : size == 2 ? SH(A2, T0, lo) : SW(A2, T0, lo));
			/* No exit after the store */
			emit(&g, ADDI(A0, X0, 0));
		}
		emit(&g, JALR(X0, RA, 0));
	}
	/* The GTE stall check of COP2 transfers with t0 instructions still to
	   add: t1 = 1 when busy - now <= 44, else t1 = 0 and busy = now, as
	   gteCheckStall(0) sets it without a stall */
	env->stall = addr + (u32)(g.p - (u8 *)out);
	emit(&g, ADD(T1, S3, T0));
	cycle_at(&g);
	emit(&g, LW(T1, S0, OFF(gteBusyCycle)));
	emit(&g, SUB(T1, T1, T0));
	emit(&g, ADDI(T2, X0, 45));
	emit(&g, SLTU(T1, T1, T2));
	b = g.p;
	emit(&g, BNE(T1, X0, 0));
	emit(&g, SW(T0, S0, OFF(gteBusyCycle)));
	patch(b, g.p);
	emit(&g, JALR(X0, RA, 0));
	return patch_failed ? 0 : g.p - (u8 *)out;
}
