/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* MIPS to RV32IM translation. Guest registers stay in psxRegisters.
   ALU instructions, branches and jumps are translated. Memory accesses
   use LUTs or helpers; other instructions call execI(). */

#include <stddef.h>

#include "../core/libpcsxcore/r3000a.h"
#include "rv32rec.h"

enum {
	X0 = 0, RA = 1, SP = 2, T0 = 5, T1 = 6, T2 = 7, S0 = 8, S1 = 9,
	A0 = 10, A1 = 11, A2 = 12, A3 = 13, S2 = 18, S3 = 19, S4 = 20,
};

#define OFF(field) ((int)offsetof(psxRegisters, field))
#define GPR(r) (OFF(GPR.r) + 4 * (r))

_Static_assert(offsetof(psxRegisters, ptrs.memWLUT) < 2048
	&& offsetof(psxRegisters, biosBranchCheck) < 2048,
	"registers must be reachable with a 12-bit offset");

/* An overflow exit: runs pc in the interpreter after adding pending
   instructions. */
struct trap {
	u8 *site;
	u32 pc;
	unsigned pending;
};

/* A memory access that the LUT or the page check sends to its helper.
   The helper adds n instructions to the cycle count first. */
struct slow {
	u8 *site[2];
	u8 *cont;
	uintptr_t fn;
	unsigned n;
	int store;
	/* Store not in a delay slot: exits with pc = next when asked */
	int exit;
	u32 next;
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
	/* Where an overflow in the next instruction restarts. */
	u32 replay_pc;
	unsigned replay_pending;
	/* Guest words read so far, including ones looked at past the end */
	unsigned seen;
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

/* Leaves through the shared exit with ret in a0. */
static void exit_now(struct gen *g, int ret)
{
	emit(g, ADDI(A0, X0, ret));
	emit(g, JALR(X0, S1, 0));
}

size_t rv32rec_stub(void *out)
{
	struct gen g = { out, out, NULL, NULL, 0, NULL, 0, NULL, 0, 0, 0, 0 };

	/* s2 keeps a branch decision or target across helper calls. s3
	   counts instructions not yet added to the cycle count; s4 is the
	   count at which an event is due. */
	emit(&g, ADDI(SP, SP, -32));
	emit(&g, SW(RA, SP, 20));
	emit(&g, SW(S0, SP, 16));
	emit(&g, SW(S1, SP, 12));
	emit(&g, SW(S2, SP, 8));
	emit(&g, SW(S3, SP, 4));
	emit(&g, SW(S4, SP, 0));
	emit(&g, ADDI(S0, A0, 0));
	emit(&g, ADDI(S3, X0, 0));
	emit(&g, ADDI(S4, A2, 0));
	emit(&g, AUIPC(S1, 0));
	emit(&g, ADDI(S1, S1, 12));	/* the exit below */
	emit(&g, JALR(X0, A1, 0));
	emit(&g, ADDI(A1, S3, 0));
	emit(&g, LW(RA, SP, 20));
	emit(&g, LW(S0, SP, 16));
	emit(&g, LW(S1, SP, 12));
	emit(&g, LW(S2, SP, 8));
	emit(&g, LW(S3, SP, 4));
	emit(&g, LW(S4, SP, 0));
	emit(&g, ADDI(SP, SP, 32));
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
	write32(slot, JALR(X0, S1, 0));
	write32((u8 *)slot + 4, NOP);
}

/* Exits when t0 != t1. */
static void exit_if_ne(struct gen *g, int ret)
{
	u8 *br = g->p;

	emit(g, BEQ(T0, T1, 0));
	exit_now(g, ret);
	patch(br, g->p);
}

/* Upper bounds for exit_slot(), an overflow exit and a slow access. */
#define EXIT_BYTES 32
#define TRAP_BYTES 72
#define SLOW_BYTES 96

/* Exits with pc = target through a link slot. After a guest branch, the
   link enters the target at its event check. */
static void exit_slot(struct gen *g, u32 target, int branch)
{
	struct rv32rec_exit *e;

	li(g, T0, target);
	emit(g, SW(T0, S0, OFF(pc)));
	emit(g, ADDI(A0, X0, branch ? RET(BRANCH, 1) : RET(CUT, 0)));
	/* The dispatcher runs the HLE vsync check. */
	if (target == g->env->bios_check) {
		emit(g, JALR(X0, S1, 0));
		return;
	}
	if ((uintptr_t)g->p & 2)
		emit16(g, C_NOP);
	e = &g->exits[g->nexits++];
	e->slot = g->p - g->base;
	e->target = target;
	e->check = branch;
	emit(g, JALR(X0, S1, 0));
	emit(g, NOP);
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
	li(g, T0, target);
	emit(g, SW(T0, S0, OFF(pc)));
	exit_now(g, RET(DUE, 1));
	return j;
}

/* Exits to the dispatcher with pc = target. */
static void exit_pc(struct gen *g, u32 target, int ret)
{
	li(g, T0, target);
	emit(g, SW(T0, S0, OFF(pc)));
	exit_now(g, ret);
}

/* Writes the fixed block head; see RV32REC_CHECK and RV32REC_BODY. */
static void head(struct gen *g, u32 pc)
{
	write32(g->p, pc);
	g->p += 4;
	exit_now(g, RET(DUE, 1));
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

/* After exec_one(), whose result is the new event count. */
static void exec_done(struct gen *g)
{
	emit(g, ADDI(S4, A0, 0));
	emit(g, ADDI(S3, X0, 0));
}

/* Returns the host register holding guest register r. */
static int get(struct gen *g, int r, int tmp)
{
	if (!r)
		return X0;
	emit(g, LW(tmp, S0, GPR(r)));
	return tmp;
}

static void put(struct gen *g, int r, int src)
{
	emit(g, SW(src, S0, GPR(r)));
}

int rv32rec_is_native(u32 code)
{
	switch (code >> 26) {
	case 0x00:
		switch (code & 0x3f) {
		case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
		case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
		case 0x26: case 0x27: case 0x2a: case 0x2b:
			return 1;
		}
		return 0;
	case 0x08: case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d:
	case 0x0e: case 0x0f:
		return 1;
	}
	return 0;
}

/* ADD, ADDI and SUB. On overflow, the interpreter runs from replay_pc
   and raises the exception. */
static void emit_trap_alu(struct gen *g, u32 code)
{
	int rs = code >> 21 & 31, rt = code >> 16 & 31, rd = code >> 11 & 31;
	s32 imm = (s16)code;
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
	g->trap[g->ntrap].site = g->p;
	g->trap[g->ntrap].pc = g->replay_pc;
	g->trap[g->ntrap++].pending = g->replay_pending;
	emit(g, JAL(X0, 0));
	patch(ok, g->p);
	if (dst)
		put(g, dst, T2);
}

static void emit_native(struct gen *g, u32 code)
{
	int rs = code >> 21 & 31, rt = code >> 16 & 31, rd = code >> 11 & 31;
	int sa = code >> 6 & 31;
	s32 imm = (s16)code;
	u32 immu = code & 0xffff;
	int a, b;

	if (code >> 26 == 0x08 || (code >> 26 == 0 && (code & 0x3d) == 0x20)) {
		emit_trap_alu(g, code);
		return;
	}
	if (code >> 26 == 0) {
		if (!rd)
			return;
		switch (code & 0x3f) {
		case 0x00: emit(g, SLLI(T0, get(g, rt, T0), sa)); break;
		case 0x02: emit(g, SRLI(T0, get(g, rt, T0), sa)); break;
		case 0x03: emit(g, SRAI(T0, get(g, rt, T0), sa)); break;
		default:
			a = get(g, rs, T0);
			b = get(g, rt, T1);
			switch (code & 0x3f) {
			case 0x04: emit(g, SLL(T0, b, a)); break;
			case 0x06: emit(g, SRL(T0, b, a)); break;
			case 0x07: emit(g, SRA(T0, b, a)); break;
			case 0x21: emit(g, ADD(T0, a, b)); break;
			case 0x23: emit(g, SUB(T0, a, b)); break;
			case 0x24: emit(g, AND(T0, a, b)); break;
			case 0x25: emit(g, OR(T0, a, b)); break;
			case 0x26: emit(g, XOR(T0, a, b)); break;
			case 0x27: emit(g, OR(T0, a, b)); emit(g, XORI(T0, T0, -1)); break;
			case 0x2a: emit(g, SLT(T0, a, b)); break;
			case 0x2b: emit(g, SLTU(T0, a, b)); break;
			}
		}
		put(g, rd, T0);
		return;
	}

	if (!rt)
		return;
	if (code >> 26 == 0x0f) {
		emit(g, LUI(T0, immu << 16));
		put(g, rt, T0);
		return;
	}
	a = get(g, rs, T0);
	switch (code >> 26) {
	case 0x09:
		if (fits12(imm)) { emit(g, ADDI(T0, a, imm)); break; }
		li(g, T1, imm); emit(g, ADD(T0, a, T1)); break;
	case 0x0a:
		if (fits12(imm)) { emit(g, SLTI(T0, a, imm)); break; }
		li(g, T1, imm); emit(g, SLT(T0, a, T1)); break;
	case 0x0b:
		/* Both compare with the sign-extended immediate as unsigned. */
		if (fits12(imm)) { emit(g, SLTIU(T0, a, imm)); break; }
		li(g, T1, imm); emit(g, SLTU(T0, a, T1)); break;
	case 0x0c:
		if (immu < 2048) { emit(g, ANDI(T0, a, immu)); break; }
		li(g, T1, immu); emit(g, AND(T0, a, T1)); break;
	case 0x0d:
		if (immu < 2048) { emit(g, ORI(T0, a, immu)); break; }
		li(g, T1, immu); emit(g, OR(T0, a, T1)); break;
	case 0x0e:
		if (immu < 2048) { emit(g, XORI(T0, a, immu)); break; }
		li(g, T1, immu); emit(g, XOR(T0, a, T1)); break;
	}
	put(g, rt, T0);
}

enum kind {
	K_NATIVE,
	K_OTHER,	/* continues at the next instruction */
	K_LOAD,		/* execI drains pending loads */
	K_STORE,	/* may invalidate translated code */
	K_END,		/* may change control flow or stop the frame */
};

static enum kind classify(u32 code)
{
	u32 rs = code >> 21 & 31, rt = code >> 16 & 31;

	if (rv32rec_is_native(code))
		return K_NATIVE;
	switch (code >> 26) {
	case 0x00:
		switch (code & 0x3f) {
		case 0x10: case 0x11: case 0x12: case 0x13:	/* MFHI-MTLO */
		case 0x18: case 0x19: case 0x1a: case 0x1b:	/* MULT-DIVU */
			return K_OTHER;
		}
		return K_END;
	case 0x12:	/* COP2 */
		if ((rs == 0 || rs == 2) && rt)
			return K_LOAD;
		return K_OTHER;
	case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
	case 0x26:
		return rt ? K_LOAD : K_OTHER;
	case 0x28: case 0x29: case 0x2a: case 0x2b: case 0x2e: case 0x3a:
		return K_STORE;
	case 0x32:	/* LWC2 */
		return K_OTHER;
	}
	return K_END;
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
	u32 op = code >> 26;

	if ((code >> 21 & 31) == r || (code >> 16 & 31) == r
	    || (code >> 11 & 31) == r)
		return 1;
	switch (op) {
	case 0x00:
		/* SYSCALL and BREAK enter the exception handler. */
		return (code & 0x3e) == 0x0c;
	case 0x01:
		return r == 31 && (code >> 20 & 1);
	case 0x03:
		return r == 31;
	case 0x10: case 0x3b:	/* COP0, HLE */
		return 1;
	}
	return 0;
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

static int store_index(u32 code)
{
	switch (code >> 26) {
	case 0x28: return 0;
	case 0x29: return 1;
	case 0x2b: return 2;
	}
	return -1;
}

/* Calls fn(regs, a1, a2). */
static void call(struct gen *g, uintptr_t fn)
{
	emit(g, ADDI(A0, S0, 0));
	li(g, T1, fn);
	emit(g, JALR(RA, T1, 0));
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
}

static struct slow *slow_add(struct gen *g, uintptr_t fn, unsigned n)
{
	struct slow *sl = &g->slow[g->nslow++];

	sl->site[0] = sl->site[1] = NULL;
	sl->fn = fn;
	sl->n = n;
	sl->store = sl->exit = 0;
	return sl;
}

/* Loads code into a0 directly from mapped memory, or through its helper
   with n instructions still to add. */
static void emit_load(struct gen *g, u32 code, unsigned n)
{
	int k = load_index(code);
	struct slow *sl = slow_add(g, g->env->load[k], n);

	mem_addr(g, code);
	/* As the interpreter, LH, LHU and LW ignore the low address bits. */
	if (k >= 2)
		emit(g, ANDI(A1, A1, k == 4 ? -4 : -2));
	lut_addr(g, sl, 0, 0);
	switch (k) {
	case 0: emit(g, LB(A0, T0, 0)); break;
	case 1: emit(g, LBU(A0, T0, 0)); break;
	case 2: emit(g, LH(A0, T0, 0)); break;
	case 3: emit(g, LHU(A0, T0, 0)); break;
	case 4: emit(g, LW(A0, T0, 0)); break;
	}
	sl->cont = g->p;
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
	mem_addr(g, code);
	if (get(g, code >> 16 & 31, A2) == X0)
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

/* Returns why execI() of code ends a block, for statistics. */
static int end_reason(u32 code)
{
	u32 target;

	switch (code >> 26) {
	case 0x00:
		switch (code & 0x3f) {
		case 0x08: return RET(JR, 0);
		case 0x09: return RET(JALR, 0);
		case 0x0c: case 0x0d: return RET(SYSCALL, 0);
		}
		break;
	case 0x10:
		return RET(COP0, 0);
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

enum { SLOT_NATIVE, SLOT_LOAD, SLOT_STORE, SLOT_CALL, SLOT_NONE };

/* Returns how the delay slot runs. ALU overflow replays the branch. */
static int slot_kind(const struct rv32rec_env *env, u32 code)
{
	if (rv32rec_is_native(code))
		return SLOT_NATIVE;
	if (!env->precise && load_index(code) >= 0)
		return SLOT_LOAD;
	if (!env->precise && store_index(code) >= 0)
		return SLOT_STORE;
	if (code >> 26 == 0)
		switch (code & 0x3f) {
		case 0x10: case 0x11: case 0x12: case 0x13:	/* MFHI-MTLO */
		case 0x18: case 0x19: case 0x1a: case 0x1b:	/* MULT-DIVU */
			return SLOT_CALL;
		}
	return SLOT_NONE;
}

/* Returns nonzero when an overflow in slot cannot restart at the branch:
   the branch reads the link register that it writes first. */
static int replay_clobbers(u32 code, u32 slot)
{
	u32 rs = code >> 21 & 31;

	if (slot >> 26 != 0x08 && !(slot >> 26 == 0 && (slot & 0x3d) == 0x20))
		return 0;
	if (code >> 26 == 0 && (code & 0x3f) == 0x09)
		return rs && rs == (code >> 11 & 31);
	return code >> 26 == 0x01 && (code >> 16 & 0x1e) == 0x10 && rs == 31;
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

/* Runs the delay slot at pc. Returns the cycles still to add: helpers
   see the cycle count at their instruction, as in the interpreter. A
   load leaves its value in a0; a store leaves the exit flag in a0. */
static unsigned emit_slot(struct gen *g, u32 pc, u32 slot, int kind,
	unsigned pending)
{
	switch (kind) {
	case SLOT_NATIVE:
		/* The delay slot only uses t0-t2. An overflow there restarts
		   at the branch. */
		g->replay_pc = pc - 4;
		g->replay_pending = pending - 1;
		emit_native(g, slot);
		return pending + 1;
	case SLOT_LOAD:
		emit_load(g, slot, pending + 1);
		return pending + 1;
	case SLOT_STORE:
		emit_store(g, slot, pending + 1, 1, 0);
		return pending + 1;
	}
	/* execI() adds the cycles of its instruction. */
	flush_cycles(g, pending);
	li(g, T0, pc);
	emit(g, SW(T0, S0, OFF(pc)));
	emit(g, ADDI(A1, S3, 0));
	call(g, g->env->exec_one);
	exec_done(g);
	return 0;
}

/* After a store in a delay slot, exits when the store asks to. The next
   pc is target, next or s2 ? target : next as the branch goes. */
static void slot_store_exit(struct gen *g, int always, u32 target, u32 next,
	int reg, int ret)
{
	u8 *ok = g->p, *nt = NULL;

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
	emit(g, LBU(T0, S0, OFF(dloadSel)));
	emit(g, XORI(T0, T0, 1));
	emit(g, ADD(T1, S0, T0));
	emit(g, ADDI(T2, X0, rt));
	emit(g, SB(T2, T1, OFF(dloadReg)));
	emit(g, SLLI(T0, T0, 2));
	emit(g, ADD(T1, S0, T0));
	emit(g, SW(A0, T1, OFF(dloadVal)));
}

/* Continues at pc after a delay slot load in a0 to a nonzero register.
   The value is written at once if the instruction at pc is in the block
   and does not read it, and no event is due. Otherwise the load stays
   pending and the block exits. Returns the jump to pc for patching, or
   NULL. */
static u8 *slot_load_next(struct gen *g, const struct block *b, u32 slot,
	u32 pc)
{
	u32 rt = slot >> 16 & 31;
	int i = block_index(b, pc);
	u8 *ok, *j;

	if (i < 0 || pc == g->env->bios_check || uses_reg(b->src[i], rt)) {
		slot_load_pending(g, rt);
		exit_pc(g, pc, RET(BRANCH, 1));
		return NULL;
	}
	if (g->seen < (unsigned)i + 1)
		g->seen = i + 1;
	ok = g->p;
	emit(g, BLT(S3, S4, 0));
	slot_load_pending(g, rt);
	exit_pc(g, pc, RET(DUE, 1));
	patch(ok, g->p);
	put(g, rt, A0);
	j = g->p;
	emit(g, JAL(X0, 0));
	return j;
}

/* Translates the branch at index i and its delay slot. The condition and
   link use the registers before the delay slot. Event checks follow the
   delay slot, as in the interpreter. */
static void emit_branch(struct gen *g, struct block *b, unsigned i,
	u32 code, u32 slot, unsigned pending)
{
	u32 op = code >> 26, rs = code >> 21 & 31, rt = code >> 16 & 31;
	u32 pc = b->pc + 4 * i, target, next = pc + 8;
	int always = branch_always(code), kind = slot_kind(g->env, slot);
	int to, load, x = X0, y = X0;
	u8 *nt = NULL, *j;

	branch_target(code, pc, &target);
	if (!always) {
		x = get(g, rs, A1);
		if (op == 0x04 || op == 0x05)
			y = get(g, rt, A2);
		/* Helpers keep s2. */
		if (kind != SLOT_NATIVE)
			branch_cond(g, code, x, y);
	}
	if (op == 0x03 || (op == 0x01 && (rt & 0x1e) == 0x10)) {
		li(g, T0, next);
		put(g, 31, T0);
	}
	pending = emit_slot(g, pc + 4, slot, kind, pending + 1);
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
	u8 *miss[6], *seg;
	unsigned n = 0;

	ret = (code & 0x3f) == 0x08 ? RET(JUMP, 1) : RET(JUMPL, 1);
	if (get(g, code >> 21 & 31, S2) == X0)
		emit(g, ADDI(S2, X0, 0));
	emit(g, ANDI(S2, S2, -4));
	if ((code & 0x3f) == 0x09 && rd) {
		li(g, T0, pc + 8);
		put(g, rd, T0);
	}
	pending = emit_slot(g, pc + 4, slot, kind, pending + 1);
	flush_cycles(g, pending);
	/* Keep the JR return reason for the BIOS hook after a store exit. */
	if (kind == SLOT_STORE)
		slot_store_exit(g, 1, 0, 0, 1, ret);
	emit(g, SW(S2, S0, OFF(pc)));
	if (kind == SLOT_LOAD && slot >> 16 & 31) {
		slot_load_pending(g, slot >> 16 & 31);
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
	emit(g, JALR(X0, T1, 0));
	while (n)
		patch(miss[--n], g->p);
	exit_now(g, ret);
}

size_t rv32rec_translate(void *out, size_t room,
	const struct rv32rec_env *env, u32 pc,
	const u32 *src, unsigned count, unsigned *words, unsigned *covered,
	struct rv32rec_exit *exits, unsigned *nexits)
{
	static struct block b;
	u8 *end = (u8 *)out + room;
	static struct trap traps[RV32REC_BLOCK_INSNS];
	static struct slow slows[RV32REC_BLOCK_INSNS];
	struct gen g = { out, out, env, exits, 0, traps, 0, slows, 0, 0, 0, 0 };
	unsigned i = 0, pending = 0, n, f;
	enum kind k;
	int store, prev, ended, to;
	u32 target, rt;
	u8 *br;

	if (count > RV32REC_BLOCK_INSNS)
		count = RV32REC_BLOCK_INSNS;
	patch_failed = 0;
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
	head(&g, pc);
	while (i < count && end - g.p >= RV32REC_INSN_ROOM + EXIT_BYTES * b.nfix
	       + TRAP_BYTES * g.ntrap + SLOW_BYTES * g.nslow) {
		if (b.is_target[i]) {
			flush_cycles(&g, pending);
			pending = 0;
			b.label[i] = g.p;
		}
		k = classify(src[i]);
		if (k == K_NATIVE) {
			g.replay_pc = pc + 4 * i;
			g.replay_pending = pending;
			emit_native(&g, src[i++]);
			pending++;
			continue;
		}
		rt = src[i] >> 16 & 31;
		/* The delay slot does not see the old value, so the load
		   result is written at once. */
		if (!env->precise && (n = load_index(src[i]) + 1)
		    && i + 1 < count && (!rt || !uses_reg(src[i + 1], rt))) {
			emit_load(&g, src[i], ++pending);
			if (rt)
				put(&g, rt, A0);
			if (g.seen < i + 2)
				g.seen = i + 2;
			i++;
			continue;
		}
		if (!env->precise && store_index(src[i]) >= 0) {
			emit_store(&g, src[i], ++pending, 0, pc + 4 * (i + 1));
			i++;
			continue;
		}
		if (i + 1 < count && branch_target(src[i], pc + 4 * i, &target)
		    && slot_kind(env, src[i + 1]) != SLOT_NONE
		    && !replay_clobbers(src[i], src[i + 1])) {
			emit_branch(&g, &b, i, src[i], src[i + 1], pending);
			pending = 0;
			i += 2;
			if (branch_always(src[i - 2]))
				goto done;
			continue;
		}
		if (i + 1 < count && !env->precise && src[i] >> 26 == 0
		    && (src[i] & 0x3e) == 0x08
		    && slot_kind(env, src[i + 1]) != SLOT_NONE
		    && !replay_clobbers(src[i], src[i + 1])) {
			emit_jump_reg(&g, &b, i, src[i], src[i + 1], pending);
			i += 2;
			goto done;
		}

		flush_cycles(&g, pending);
		pending = 0;
		li(&g, T0, pc + 4 * i);
		emit(&g, SW(T0, S0, OFF(pc)));
		emit(&g, ADDI(A1, S3, 0));
		call(&g, env->exec_one);
		exec_done(&g);

		/* execI() runs until no load is pending: after a load, it
		   also runs the delay slot and the next instruction. A delay
		   slot that writes the same register ends it earlier; the pc
		   check below catches that. */
		n = 1;
		store = k == K_STORE;
		prev = 0;
		/* Set when an instruction, not the block size, ends the block. */
		ended = k == K_END;
		while (k == K_LOAD || prev) {
			if (i + n >= count) {
				k = K_END;
				break;
			}
			prev = k == K_LOAD;
			k = classify(src[i + n++]);
			store |= k == K_STORE;
			if (k == K_END) {
				ended = 1;
				break;
			}
		}
		i += n;
		if (k == K_END) {
			exit_now(&g, ended ? end_reason(src[i - 1]) : RET(END, 0));
			if (i > count)
				i = count;
			goto done;
		}

		/* Exceptions and other changes of flow leave another pc. */
		emit(&g, LW(T0, S0, OFF(pc)));
		li(&g, T1, pc + 4 * i);
		exit_if_ne(&g, RET(PC, 0));
		/* An exception runs psxBranchTest(), which can stop the frame. */
		emit(&g, LBU(T0, S0, OFF(stop)));
		emit(&g, ADDI(T1, X0, 0));
		exit_if_ne(&g, RET(STOP, 0));
		if (store) {
			li(&g, T1, env->dirty);
			emit(&g, LBU(T0, T1, 0));
			emit(&g, ADDI(T1, X0, 0));
			exit_if_ne(&g, RET(DIRTY, 0));
		}
	}

	/* A block cut by its size continues without a branch test. */
	flush_cycles(&g, pending);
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
		patch(g.trap[f].site, g.p);
		flush_cycles(&g, g.trap[f].pending);
		exit_pc(&g, g.trap[f].pc, RET(EXC, 0));
	}
	for (f = 0; f < g.nslow; f++) {
		struct slow *sl = &g.slow[f];

		patch(sl->site[0], g.p);
		if (sl->site[1])
			patch(sl->site[1], g.p);
		li(&g, T0, sl->n);
		emit(&g, ADD(sl->store ? A3 : A2, S3, T0));
		call(&g, sl->fn);
		/* The helper may move the next event. */
		li(&g, T1, env->budget);
		emit(&g, LW(S4, T1, 0));
		if (sl->exit) {
			br = g.p;
			emit(&g, BEQ(A0, X0, 0));
			flush_cycles(&g, sl->n);
			exit_pc(&g, sl->next, RET(DIRTY, 0));
			patch(br, g.p);
		}
		br = g.p;
		emit(&g, JAL(X0, 0));
		patch(br, sl->cont);
	}
	*words = i;
	*covered = i > g.seen ? i : g.seen;
	*nexits = g.nexits;
	return patch_failed ? 0 : g.p - (u8 *)out;
}
