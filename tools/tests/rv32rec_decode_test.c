/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "rv32rec_decode.h"

#define G(n)	(1ull << (n))
#define HI	RV32_HI
#define LO	RV32_LO
#define ALL	(RV32_GPRS | RV32_HI | RV32_LO)
#define E(x)	RV32_E_##x

/* The generator's decisions before the table, kept as the reference for
   kind and legacy_uses. */
static int ref_native(uint32_t code)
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

static int ref_classify(uint32_t code)
{
	uint32_t rs = code >> 21 & 31, rt = code >> 16 & 31;

	if (ref_native(code))
		return RV32_K_NATIVE;
	switch (code >> 26) {
	case 0x00:
		switch (code & 0x3f) {
		case 0x10: case 0x11: case 0x12: case 0x13:
		case 0x18: case 0x19: case 0x1a: case 0x1b:
			return RV32_K_OTHER;
		}
		return RV32_K_END;
	case 0x12:
		if ((rs == 0 || rs == 2) && rt)
			return RV32_K_LOAD;
		return RV32_K_OTHER;
	case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
	case 0x26:
		return rt ? RV32_K_LOAD : RV32_K_OTHER;
	case 0x28: case 0x29: case 0x2a: case 0x2b: case 0x2e: case 0x3a:
		return RV32_K_STORE;
	case 0x32:
		return RV32_K_OTHER;
	}
	return RV32_K_END;
}

static int ref_uses_reg(uint32_t code, uint32_t r)
{
	uint32_t op = code >> 26;

	if ((code >> 21 & 31) == r || (code >> 16 & 31) == r
	    || (code >> 11 & 31) == r)
		return 1;
	switch (op) {
	case 0x00:
		return (code & 0x3e) == 0x0c;
	case 0x01:
		return r == 31 && (code >> 20 & 1);
	case 0x03:
		return r == 31;
	case 0x10: case 0x3b:
		return 1;
	}
	return 0;
}

static void check_legacy(uint32_t code)
{
	struct rv32_op op;

	rv32rec_decode(code, &op);
	assert(op.kind == ref_classify(code));
	for (uint32_t r = 0; r < 32; r++)
		assert((op.legacy_uses >> r & 1) == (uint32_t)ref_uses_reg(code, r));
}

static uint32_t enc(unsigned op, unsigned rs, unsigned rt, unsigned rd, unsigned low)
{
	return op << 26 | rs << 21 | rt << 16 | rd << 11 | low;
}

/* Independent expectations from the R3000A instruction semantics as the
   interpreter implements them */
static const struct {
	uint32_t code;
	uint64_t reads, writes;
	unsigned effect, width;
} cases[] = {
	/* SPECIAL with rs = 1, rt = 2, rd = 3 */
	{ 0x00221800, G(2), G(3), 0, 0 },			/* SLL */
	{ 0x00221802, G(2), G(3), 0, 0 },			/* SRL */
	{ 0x00221803, G(2), G(3), 0, 0 },			/* SRA */
	{ 0x00221804, G(1) | G(2), G(3), 0, 0 },		/* SLLV */
	{ 0x00221806, G(1) | G(2), G(3), 0, 0 },		/* SRLV */
	{ 0x00221807, G(1) | G(2), G(3), 0, 0 },		/* SRAV */
	{ 0x00200008, G(1), 0, E(BRANCH) | E(JTEST), 0 },	/* JR at */
	{ 0x0020f809, G(1), G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* JALR ra, at */
	{ 0x00201809, G(1), G(3), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* JALR v1, at */
	{ 0x00200809, G(1), G(1), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* JALR at, at */
	{ 0x03e0f809, G(31), G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* JALR ra, ra */
	{ 0x00200009, G(1), 0, E(BRANCH) | E(DFLUSH), 0 },	/* JALR zero, at */
	{ 0x0000000c, 0, 0, E(EXC), 0 },			/* SYSCALL */
	{ 0x0000000d, 0, 0, E(EXC), 0 },			/* BREAK */
	{ 0x0012340c, 0, 0, E(EXC), 0 },			/* SYSCALL with code */
	{ 0x0012340d, 0, 0, E(EXC), 0 },			/* BREAK with code */
	{ 0x00001810, HI, G(3), E(MULDIV), 0 },			/* MFHI */
	{ 0x00200011, G(1), HI, 0, 0 },				/* MTHI */
	{ 0x00001812, LO, G(3), E(MULDIV), 0 },			/* MFLO */
	{ 0x00200013, G(1), LO, 0, 0 },				/* MTLO */
	{ 0x00220018, G(1) | G(2), HI | LO, E(MULDIV), 0 },	/* MULT */
	{ 0x00220019, G(1) | G(2), HI | LO, E(MULDIV), 0 },	/* MULTU */
	{ 0x0022001a, G(1) | G(2), HI | LO, E(MULDIV), 0 },	/* DIV */
	{ 0x0022001b, G(1) | G(2), HI | LO, E(MULDIV), 0 },	/* DIVU */
	{ 0x00221820, G(1) | G(2), G(3), E(TRAP), 0 },		/* ADD */
	{ 0x00221821, G(1) | G(2), G(3), 0, 0 },		/* ADDU */
	{ 0x00221822, G(1) | G(2), G(3), E(TRAP), 0 },		/* SUB */
	{ 0x00221823, G(1) | G(2), G(3), 0, 0 },		/* SUBU */
	{ 0x00221824, G(1) | G(2), G(3), 0, 0 },		/* AND */
	{ 0x00221825, G(1) | G(2), G(3), 0, 0 },		/* OR */
	{ 0x00221826, G(1) | G(2), G(3), 0, 0 },		/* XOR */
	{ 0x00221827, G(1) | G(2), G(3), 0, 0 },		/* NOR */
	{ 0x0022182a, G(1) | G(2), G(3), 0, 0 },		/* SLT */
	{ 0x0022182b, G(1) | G(2), G(3), 0, 0 },		/* SLTU */
	{ 0x00001021, 0, G(2), 0, 0 },				/* ADDU v0, zero, zero */
	{ 0x00220821, G(1) | G(2), G(1), 0, 0 },		/* ADDU at, at, v0 */
	{ 0x00000000, 0, 0, 0, 0 },				/* NOP: writes r0 */
	{ 0x00221801, 0, 0, E(RESERVED), 0 },			/* funct 01 */
	{ 0x00221805, 0, 0, E(RESERVED), 0 },			/* funct 05 */
	{ 0x0022180e, 0, 0, E(RESERVED), 0 },			/* funct 0e */
	{ 0x0022180f, 0, 0, E(RESERVED), 0 },			/* funct 0f */
	{ 0x00221814, 0, 0, E(RESERVED), 0 },			/* funct 14 */
	{ 0x0022182c, 0, 0, E(RESERVED), 0 },			/* funct 2c */
	/* Ignored fields */
	{ 0x03e21800, G(2), G(3), 0, 0 },			/* SLL with rs */
	{ 0x0022f808, G(1), 0, E(BRANCH) | E(JTEST), 0 },	/* JR with rt, rd */
	{ 0x0022f818, G(1) | G(2), HI | LO, E(MULDIV), 0 },	/* MULT with rd */
	{ 0x00221810, HI, G(3), E(MULDIV), 0 },			/* MFHI with rs, rt */
	/* REGIMM with rs = 1: only rt 0x10 and 0x11 link */
	{ 0x04200001, G(1), 0, E(BRANCH), 0 },			/* BLTZ */
	{ 0x04210001, G(1), 0, E(BRANCH), 0 },			/* BGEZ */
	{ 0x04300001, G(1), G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* BLTZAL */
	{ 0x04310001, G(1), G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* BGEZAL */
	{ 0x04100001, 0, G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* BLTZAL zero */
	{ 0x04110001, 0, G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* BGEZAL zero */
	{ 0x07f00001, G(31), G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* BLTZAL ra */
	{ 0x04320001, G(1), 0, E(BRANCH), 0 },			/* rt 0x12: BLTZ */
	{ 0x04330001, G(1), 0, E(BRANCH), 0 },			/* rt 0x13: BGEZ */
	{ 0x04230001, G(1), 0, E(BRANCH), 0 },			/* rt 0x03: BGEZ */
	/* Jumps and branches */
	{ 0x08000010, 0, 0, E(BRANCH), 0 },			/* J */
	{ 0x0c000010, 0, G(31), E(BRANCH) | E(LINK) | E(DFLUSH), 0 },	/* JAL */
	{ 0x10220001, G(1) | G(2), 0, E(BRANCH), 0 },		/* BEQ */
	{ 0x14220001, G(1) | G(2), 0, E(BRANCH), 0 },		/* BNE */
	{ 0x18200001, G(1), 0, E(BRANCH), 0 },			/* BLEZ */
	{ 0x1c200001, G(1), 0, E(BRANCH), 0 },			/* BGTZ */
	/* Immediate ALU, rs = 1, rt = 2 */
	{ 0x20220001, G(1), G(2), E(TRAP), 0 },			/* ADDI */
	{ 0x24220001, G(1), G(2), 0, 0 },			/* ADDIU */
	{ 0x28220001, G(1), G(2), 0, 0 },			/* SLTI */
	{ 0x2c220001, G(1), G(2), 0, 0 },			/* SLTIU */
	{ 0x30220001, G(1), G(2), 0, 0 },			/* ANDI */
	{ 0x34220001, G(1), G(2), 0, 0 },			/* ORI */
	{ 0x38220001, G(1), G(2), 0, 0 },			/* XORI */
	{ 0x3c020001, 0, G(2), 0, 0 },				/* LUI */
	/* COP0, rt = 2 */
	{ 0x40026000, 0, G(2), E(COP0) | E(DELAY), 0 },		/* MFC0 SR */
	{ 0x40021800, 0, G(2), E(COP0) | E(DELAY), 0 },		/* MFC0 BPC */
	{ 0x40023800, 0, G(2), E(COP0) | E(DELAY), 0 },		/* MFC0 DCIC */
	{ 0x4002f800, 0, G(2), E(COP0) | E(DELAY), 0 },		/* MFC0 r31 */
	{ 0x40020000, 0, G(2), E(COP0) | E(DELAY) | E(RESERVED), 0 },	/* MFC0 r0 */
	{ 0x40025000, 0, G(2), E(COP0) | E(DELAY) | E(RESERVED), 0 },	/* MFC0 r10 */
	{ 0x40826000, G(2), 0, E(COP0) | E(MAYEXC) | E(STEP) | E(MAP) | E(SETCU), 0 },	/* MTC0 SR */
	{ 0x40826800, G(2), 0, E(COP0) | E(MAYEXC), 0 },	/* MTC0 Cause */
	{ 0x40821800, G(2), 0, E(COP0) | E(DEBUG), 0 },		/* MTC0 BPC */
	{ 0x40822800, G(2), 0, E(COP0) | E(DEBUG), 0 },		/* MTC0 BDA */
	{ 0x40823800, G(2), 0, E(COP0) | E(DEBUG), 0 },		/* MTC0 DCIC */
	{ 0x40824800, G(2), 0, E(COP0) | E(DEBUG), 0 },		/* MTC0 BDAM */
	{ 0x40825800, G(2), 0, E(COP0) | E(DEBUG), 0 },		/* MTC0 BPCM */
	{ 0x40820000, G(2), 0, E(COP0), 0 },			/* MTC0 r0 */
	{ 0x40426000, 0, 0, E(RESERVED), 0 },			/* CFC0 */
	{ 0x40c26000, 0, 0, E(RESERVED), 0 },			/* CTC0 */
	{ 0x42000010, 0, 0, E(COP0) | E(MAYEXC), 0 },		/* RFE */
	{ 0x42000001, 0, 0, E(RESERVED), 0 },			/* TLBR */
	{ 0x42000003, 0, 0, E(UNHANDLED), 0 },			/* funct 03 */
	{ 0x41000001, 0, 0, E(UNHANDLED), 0 },			/* BC0F */
	{ 0x41810001, 0, 0, E(UNHANDLED), 0 },			/* rs 0x0c */
	/* COP1 and COP3 depend on SR.CU */
	{ 0x44020000, 0, 0, E(CU) | E(UNHANDLED), 0 },		/* COP1 */
	{ 0x4c020000, 0, 0, E(CU) | E(UNHANDLED), 0 },		/* COP3 */
	{ 0x46000000, 0, 0, E(CU) | E(UNHANDLED), 0 },		/* COP1 rs 0x10 */
	{ 0x4e000000, 0, 0, E(CU) | E(UNHANDLED), 0 },		/* COP3 rs 0x10 */
	/* COP2, rt = 2 */
	{ 0x48024800, 0, G(2), E(CU) | E(COP2) | E(DELAY), 0 },	/* MFC2 */
	{ 0x48424800, 0, G(2), E(CU) | E(COP2) | E(DELAY), 0 },	/* CFC2 */
	{ 0x48824800, G(2), 0, E(CU) | E(COP2), 0 },		/* MTC2 */
	{ 0x48c24800, G(2), 0, E(CU) | E(COP2), 0 },		/* CTC2 */
	{ 0x4a000006, 0, 0, E(CU) | E(COP2), 0 },		/* GTE NCLIP */
	{ 0x4a000000, 0, 0, E(CU) | E(COP2), 0 },		/* GTE funct 00 */
	{ 0x49000000, 0, 0, E(CU) | E(COP2) | E(UNHANDLED), 0 },		/* BC2 */
	{ 0x48224800, 0, 0, E(CU) | E(COP2) | E(UNHANDLED), 0 },		/* rs 0x01 */
	{ 0x48624800, 0, 0, E(CU) | E(COP2) | E(UNHANDLED), 0 },		/* rs 0x03 */
	/* Loads and stores, rs = 1, rt = 2 */
	{ 0x80220000, G(1), G(2), E(LOAD) | E(DELAY) | E(PRECISE), 1 },	/* LB */
	{ 0x84220000, G(1), G(2), E(LOAD) | E(DELAY) | E(PRECISE), 2 },	/* LH */
	{ 0x88220000, G(1) | G(2), G(2), E(LOAD) | E(DELAY) | E(PARTIAL) | E(PRECISE), 4 },	/* LWL */
	{ 0x8c220000, G(1), G(2), E(LOAD) | E(DELAY) | E(PRECISE), 4 },	/* LW */
	{ 0x90220000, G(1), G(2), E(LOAD) | E(DELAY) | E(PRECISE), 1 },	/* LBU */
	{ 0x94220000, G(1), G(2), E(LOAD) | E(DELAY) | E(PRECISE), 2 },	/* LHU */
	{ 0x98220000, G(1) | G(2), G(2), E(LOAD) | E(DELAY) | E(PARTIAL) | E(PRECISE), 4 },	/* LWR */
	{ 0x8c200000, G(1), 0, E(LOAD) | E(DELAY) | E(PRECISE), 4 },	/* LW zero */
	{ 0x8c210000, G(1), G(1), E(LOAD) | E(DELAY) | E(PRECISE), 4 },	/* LW at, 0(at) */
	{ 0x88200000, G(1), 0, E(LOAD) | E(DELAY) | E(PARTIAL) | E(PRECISE), 4 },	/* LWL zero */
	{ 0x98200000, G(1), 0, E(LOAD) | E(DELAY) | E(PARTIAL) | E(PRECISE), 4 },	/* LWR zero */
	{ 0xa0220000, G(1) | G(2), 0, E(STORE) | E(PRECISE), 1 },	/* SB */
	{ 0xa4220000, G(1) | G(2), 0, E(STORE) | E(PRECISE), 2 },	/* SH */
	{ 0xa8220000, G(1) | G(2), 0, E(STORE) | E(PARTIAL) | E(PRECISE), 4 },	/* SWL */
	{ 0xac220000, G(1) | G(2), 0, E(STORE) | E(PRECISE), 4 },	/* SW */
	{ 0xb8220000, G(1) | G(2), 0, E(STORE) | E(PARTIAL) | E(PRECISE), 4 },	/* SWR */
	{ 0xc0220000, G(1), 0, E(CHECK) | E(MAYEXC), 4 },	/* LWC0 */
	{ 0xc4220000, G(1), 0, E(CHECK) | E(MAYEXC), 4 },	/* LWC1 */
	{ 0xc8220000, G(1), 0, E(LOAD) | E(COP2) | E(PRECISE), 4 },	/* LWC2 */
	{ 0xc8200000, G(1), 0, E(LOAD) | E(COP2) | E(PRECISE), 4 },	/* LWC2 rt 0 */
	{ 0xcc220000, G(1), 0, E(CHECK) | E(MAYEXC), 4 },	/* LWC3 */
	{ 0xe0220000, G(1), 0, E(CHECK) | E(MAYEXC), 4 },	/* SWC0 */
	{ 0xe4220000, G(1), 0, E(CHECK) | E(MAYEXC), 4 },	/* SWC1 */
	{ 0xe8220000, G(1), 0, E(STORE) | E(COP2) | E(PRECISE), 4 },	/* SWC2 */
	{ 0xe8200000, G(1), 0, E(STORE) | E(COP2) | E(PRECISE), 4 },	/* SWC2 rt 0 */
	/* HLE ops; index codes past the table are SWCx */
	{ 0xec000006, ALL, ALL, E(HLE) | E(DFLUSH), 0 },	/* HLE op */
	{ 0xec000000 + RV32_HLE_COUNT - 1, ALL, ALL, E(HLE) | E(DFLUSH), 0 },	/* last op */
	{ 0xec000000 + RV32_HLE_COUNT, 0, 0, E(CHECK) | E(MAYEXC), 4 },	/* past the table */
	{ 0xefffffff, G(31), 0, E(CHECK) | E(MAYEXC), 4 },	/* largest index */
	/* Reserved opcodes */
	{ 0x50000000, 0, 0, E(RESERVED), 0 },			/* 0x14 */
	{ 0x9c220000, 0, 0, E(RESERVED), 0 },			/* 0x27 */
	{ 0xb0220000, 0, 0, E(RESERVED), 0 },			/* 0x2c */
	{ 0xbc220000, 0, 0, E(RESERVED), 0 },			/* 0x2f */
	{ 0xd0220000, 0, 0, E(RESERVED), 0 },			/* 0x34 */
	{ 0xf0220000, 0, 0, E(RESERVED), 0 },			/* 0x3c */
	{ 0xfc220000, 0, 0, E(RESERVED), 0 },			/* 0x3f */
};

int main(void)
{
	static const unsigned fields[] = { 0, 1, 2, 16, 17, 31 };
	uint32_t seed = 1;

	/* Every opcode and funct with field values, then random words */
	for (unsigned op = 0; op < 64; op++)
		for (unsigned low = 0; low < 64; low++)
			for (unsigned a = 0; a < 6; a++)
				for (unsigned b = 0; b < 6; b++)
					for (unsigned c = 0; c < 6; c++)
						check_legacy(enc(op, fields[a], fields[b], fields[c], low));
	for (unsigned i = 0; i < 4000000; i++) {
		seed = seed * 1103515245 + 12345;
		check_legacy(seed ^ (seed << 13));
	}

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct rv32_op op;

		rv32rec_decode(cases[i].code, &op);
		if (op.reads != cases[i].reads || op.writes != cases[i].writes
		    || op.effect != cases[i].effect || op.width != cases[i].width) {
			fprintf(stderr, "%08x: reads %llx writes %llx effect %x width %u\n",
				cases[i].code, (unsigned long long)op.reads,
				(unsigned long long)op.writes, op.effect, op.width);
			abort();
		}
	}
	return 0;
}
