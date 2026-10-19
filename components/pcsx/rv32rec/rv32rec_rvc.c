/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* RV32C + Zcb: rv32rec_rvc_compress() for the generator, rv32rec_rvc_expand() for it and the
   host simulators. */

#include <stdint.h>

#include "rv32rec_rvc.h"

static uint32_t bits(uint32_t v, unsigned hi, unsigned lo)
{
	return v >> lo & ((1u << (hi - lo + 1)) - 1);
}

static uint32_t r_type(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op)
{
	return f7 << 25 | rs2 << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static uint32_t i_type(int32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op)
{
	return (uint32_t)(imm & 0xfff) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static uint32_t s_type(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op)
{
	uint32_t i = (uint32_t)imm & 0xfff;

	return (i >> 5) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12 | (i & 31) << 7 | op;
}

static uint32_t b_type(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3)
{
	uint32_t i = (uint32_t)imm & 0x1fff;

	return (i >> 12 & 1) << 31 | (i >> 5 & 63) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
		| (i >> 1 & 15) << 8 | (i >> 11 & 1) << 7 | 0x63;
}

static uint32_t j_type(int32_t imm, uint32_t rd)
{
	uint32_t i = (uint32_t)imm & 0x1fffff;

	return (i >> 20 & 1) << 31 | (i >> 1 & 0x3ff) << 21 | (i >> 11 & 1) << 20
		| (i >> 12 & 0xff) << 12 | rd << 7 | 0x6f;
}

static int32_t sext(uint32_t v, unsigned n)
{
	uint32_t m = 1u << (n - 1);

	return (int32_t)((v ^ m) - m);
}

uint32_t rv32rec_rvc_expand(uint16_t c)
{
	uint32_t q = c & 3, f3 = bits(c, 15, 13);
	uint32_t rdp = 8 + bits(c, 4, 2), rs1p = 8 + bits(c, 9, 7);	/* x8-x15 */
	uint32_t rd = bits(c, 11, 7), rs2 = bits(c, 6, 2);
	int32_t imm;

	switch (q << 3 | f3) {
	case 0 << 3 | 0:	/* c.addi4spn */
		imm = bits(c, 10, 7) << 6 | bits(c, 12, 11) << 4 | bits(c, 5, 5) << 3 | bits(c, 6, 6) << 2;
		return imm ? i_type(imm, 2, 0, rdp, 0x13) : 0;
	case 0 << 3 | 2:	/* c.lw */
		imm = bits(c, 5, 5) << 6 | bits(c, 12, 10) << 3 | bits(c, 6, 6) << 2;
		return i_type(imm, rs1p, 2, rdp, 0x03);
	case 0 << 3 | 3:	/* c.flw */
		imm = bits(c, 5, 5) << 6 | bits(c, 12, 10) << 3 | bits(c, 6, 6) << 2;
		return i_type(imm, rs1p, 2, rdp, 0x07);
	case 0 << 3 | 4:	/* Zcb loads and stores */
		switch (bits(c, 12, 10)) {
		case 0:	/* c.lbu */
			return i_type(bits(c, 5, 5) << 1 | bits(c, 6, 6), rs1p, 4, rdp, 0x03);
		case 1:	/* c.lhu, c.lh */
			return i_type(bits(c, 5, 5) << 1, rs1p, bits(c, 6, 6) ? 1 : 5, rdp, 0x03);
		case 2:	/* c.sb */
			return s_type(bits(c, 5, 5) << 1 | bits(c, 6, 6), rdp, rs1p, 0, 0x23);
		case 3:	/* c.sh */
			return bits(c, 6, 6) ? 0 : s_type(bits(c, 5, 5) << 1, rdp, rs1p, 1, 0x23);
		}
		return 0;
	case 0 << 3 | 6:	/* c.sw */
		imm = bits(c, 5, 5) << 6 | bits(c, 12, 10) << 3 | bits(c, 6, 6) << 2;
		return s_type(imm, rdp, rs1p, 2, 0x23);
	case 0 << 3 | 7:	/* c.fsw */
		imm = bits(c, 5, 5) << 6 | bits(c, 12, 10) << 3 | bits(c, 6, 6) << 2;
		return s_type(imm, rdp, rs1p, 2, 0x27);
	case 1 << 3 | 0:	/* c.addi, c.nop */
		return i_type(sext(bits(c, 12, 12) << 5 | rs2, 6), rd, 0, rd, 0x13);
	case 1 << 3 | 1:	/* c.jal (RV32) */
	case 1 << 3 | 5:	/* c.j */
		imm = bits(c, 12, 12) << 11 | bits(c, 8, 8) << 10 | bits(c, 10, 9) << 8 | bits(c, 6, 6) << 7
			| bits(c, 7, 7) << 6 | bits(c, 2, 2) << 5 | bits(c, 11, 11) << 4 | bits(c, 5, 3) << 1;
		return j_type(sext(imm, 12), f3 == 1 ? 1 : 0);
	case 1 << 3 | 2:	/* c.li */
		return i_type(sext(bits(c, 12, 12) << 5 | rs2, 6), 0, 0, rd, 0x13);
	case 1 << 3 | 3:
		if (rd == 2) {	/* c.addi16sp */
			imm = bits(c, 12, 12) << 9 | bits(c, 4, 3) << 7 | bits(c, 5, 5) << 6 | bits(c, 2, 2) << 5
				| bits(c, 6, 6) << 4;
			return imm ? i_type(sext(imm, 10), 2, 0, 2, 0x13) : 0;
		}
		/* c.lui */
		imm = sext(bits(c, 12, 12) << 5 | rs2, 6);
		return imm ? (uint32_t)imm << 12 | rd << 7 | 0x37 : 0;
	case 1 << 3 | 4:
		switch (bits(c, 11, 10)) {
		case 0:	/* c.srli */
			return bits(c, 12, 12) ? 0 : i_type(rs2, rs1p, 5, rs1p, 0x13);
		case 1:	/* c.srai */
			return bits(c, 12, 12) ? 0 : i_type(0x400 | rs2, rs1p, 5, rs1p, 0x13);
		case 2:	/* c.andi */
			return i_type(sext(bits(c, 12, 12) << 5 | rs2, 6), rs1p, 7, rs1p, 0x13);
		}
		if (!bits(c, 12, 12)) {
			switch (bits(c, 6, 5)) {
			case 0: return r_type(0x20, rdp, rs1p, 0, rs1p, 0x33);	/* c.sub */
			case 1: return r_type(0, rdp, rs1p, 4, rs1p, 0x33);	/* c.xor */
			case 2: return r_type(0, rdp, rs1p, 6, rs1p, 0x33);	/* c.or */
			case 3: return r_type(0, rdp, rs1p, 7, rs1p, 0x33);	/* c.and */
			}
		}
		switch (bits(c, 6, 5)) {
		case 2:	/* c.mul (Zcb) */
			return r_type(1, rdp, rs1p, 0, rs1p, 0x33);
		case 3:	/* Zcb unary forms */
			switch (bits(c, 4, 2)) {
			case 0: return i_type(255, rs1p, 7, rs1p, 0x13);	/* c.zext.b */
			case 1: return r_type(0x30, 4, rs1p, 1, rs1p, 0x13);	/* c.sext.b */
			case 2: return r_type(0x04, 0, rs1p, 4, rs1p, 0x33);	/* c.zext.h (pack, RV32) */
			case 3: return r_type(0x30, 5, rs1p, 1, rs1p, 0x13);	/* c.sext.h */
			case 5: return i_type(-1, rs1p, 4, rs1p, 0x13);	/* c.not */
			}
		}
		return 0;
	case 1 << 3 | 6:	/* c.beqz */
	case 1 << 3 | 7:	/* c.bnez */
		imm = bits(c, 12, 12) << 8 | bits(c, 6, 5) << 6 | bits(c, 2, 2) << 5 | bits(c, 11, 10) << 3
			| bits(c, 4, 3) << 1;
		return b_type(sext(imm, 9), 0, rs1p, f3 == 6 ? 0 : 1);
	case 2 << 3 | 0:	/* c.slli */
		return bits(c, 12, 12) ? 0 : i_type(rs2, rd, 1, rd, 0x13);
	case 2 << 3 | 2:	/* c.lwsp */
		imm = bits(c, 3, 2) << 6 | bits(c, 12, 12) << 5 | bits(c, 6, 4) << 2;
		return rd ? i_type(imm, 2, 2, rd, 0x03) : 0;
	case 2 << 3 | 3:	/* c.flwsp */
		imm = bits(c, 3, 2) << 6 | bits(c, 12, 12) << 5 | bits(c, 6, 4) << 2;
		return i_type(imm, 2, 2, rd, 0x07);
	case 2 << 3 | 4:
		if (!bits(c, 12, 12)) {
			if (!rs2)	/* c.jr */
				return rd ? i_type(0, rd, 0, 0, 0x67) : 0;
			return r_type(0, rs2, 0, 0, rd, 0x33);	/* c.mv */
		}
		if (!rs2 && !rd)	/* c.ebreak */
			return 0x00100073;
		if (!rs2)	/* c.jalr */
			return i_type(0, rd, 0, 1, 0x67);
		return r_type(0, rs2, rd, 0, rd, 0x33);	/* c.add */
	case 2 << 3 | 6:	/* c.swsp */
		imm = bits(c, 8, 7) << 6 | bits(c, 12, 9) << 2;
		return s_type(imm, rs2, 2, 2, 0x23);
	case 2 << 3 | 7:	/* c.fswsp */
		imm = bits(c, 8, 7) << 6 | bits(c, 12, 9) << 2;
		return s_type(imm, rs2, 2, 2, 0x27);
	}
	return 0;
}

static int prime(uint32_t r)
{
	return r >= 8 && r < 16;
}

/* Where two forms exist, the one rv32rec_rvc_expand() maps back to w is chosen. */
uint16_t rv32rec_rvc_compress(uint32_t w)
{
	uint32_t op = w & 127, rd = w >> 7 & 31, f3 = w >> 12 & 7, rs1 = w >> 15 & 31;
	uint32_t rs2 = w >> 20 & 31, f7 = w >> 25;
	int32_t i = (int32_t)w >> 20;
	uint16_t c = 0;

	switch (op) {
	case 0x13:
		if (f3 == 0) {
			if (rd == 0 && rs1 == 0 && i == 0)
				c = 0x0001;	/* c.nop */
			else if (rd && rs1 == 0 && i >= -32 && i < 32)	/* c.li */
				c = (uint16_t)(2u << 13 | (i >> 5 & 1) << 12 | rd << 7 | (i & 31) << 2 | 1);
			else if (rd && rd == rs1 && i && i >= -32 && i < 32)	/* c.addi */
				c = (uint16_t)((i >> 5 & 1) << 12 | rd << 7 | (i & 31) << 2 | 1);
			else if (rd == 2 && rs1 == 2 && i && !(i & 15) && i >= -512 && i < 512)	/* c.addi16sp */
				c = (uint16_t)(3u << 13 | (i >> 9 & 1) << 12 | 2 << 7 | (i >> 4 & 1) << 6
					| (i >> 6 & 1) << 5 | (i >> 7 & 3) << 3 | (i >> 5 & 1) << 2 | 1);
			else if (prime(rd) && rs1 == 2 && i > 0 && !(i & 3) && i < 1024)	/* c.addi4spn */
				c = (uint16_t)((i >> 4 & 3) << 11 | (i >> 6 & 15) << 7 | (i >> 2 & 1) << 6
					| (i >> 3 & 1) << 5 | (rd - 8) << 2);
		} else if (f3 == 1 && f7 == 0 && rd && rd == rs1 && rs2)	/* c.slli */
			c = (uint16_t)(rd << 7 | rs2 << 2 | 2);
		else if (f3 == 1 && f7 == 0x30 && prime(rd) && rd == rs1 && (rs2 == 4 || rs2 == 5))	/* c.sext.b/h */
			c = (uint16_t)(0x9c61 | (rd - 8) << 7 | (rs2 == 4 ? 1 : 3) << 2);
		else if (f3 == 5 && (f7 == 0 || f7 == 0x20) && prime(rd) && rd == rs1 && rs2)	/* c.srli/srai */
			c = (uint16_t)(4u << 13 | (f7 ? 1 : 0) << 10 | (rd - 8) << 7 | rs2 << 2 | 1);
		else if (f3 == 7 && prime(rd) && rd == rs1) {
			if (i == 255)	/* c.zext.b */
				c = (uint16_t)(0x9c61 | (rd - 8) << 7);
			else if (i >= -32 && i < 32)	/* c.andi */
				c = (uint16_t)(4u << 13 | (i >> 5 & 1) << 12 | 2 << 10 | (rd - 8) << 7 | (i & 31) << 2 | 1);
		} else if (f3 == 4 && i == -1 && prime(rd) && rd == rs1)	/* c.not */
			c = (uint16_t)(0x9c61 | (rd - 8) << 7 | 5 << 2);
		break;
	case 0x33:
		if (f3 == 0 && f7 == 0 && rd && rs2) {
			if (rs1 == 0)	/* c.mv */
				c = (uint16_t)(4u << 13 | rd << 7 | rs2 << 2 | 2);
			else if (rd == rs1)	/* c.add */
				c = (uint16_t)(4u << 13 | 1 << 12 | rd << 7 | rs2 << 2 | 2);
			else if (rd == rs2 && rs1)	/* c.add with the operands swapped */
				c = 0;
		}
		if (!c && prime(rd) && rd == rs1 && prime(rs2)) {
			uint32_t f = 0, ok = 1;

			if (f7 == 0x20 && f3 == 0) f = 0;
			else if (f7 == 0 && f3 == 4) f = 1;
			else if (f7 == 0 && f3 == 6) f = 2;
			else if (f7 == 0 && f3 == 7) f = 3;
			else if (f7 == 1 && f3 == 0) f = 6;	/* c.mul */
			else ok = 0;
			if (ok)
				c = (uint16_t)(0x8c01 | (f >= 4 ? 1 : 0) << 12 | (rd - 8) << 7 | (f & 3) << 5 | (rs2 - 8) << 2);
		}
		if (!c && f7 == 4 && f3 == 4 && rs2 == 0 && prime(rd) && rd == rs1)	/* c.zext.h */
			c = (uint16_t)(0x9c61 | (rd - 8) << 7 | 2 << 2);
		break;
	case 0x37:
		if (rd && rd != 2) {
			int32_t u = (int32_t)w >> 12;

			if (u && u >= -32 && u < 32)
				c = (uint16_t)(3u << 13 | (u >> 5 & 1) << 12 | rd << 7 | (u & 31) << 2 | 1);
		}
		break;
	case 0x03:
		if (f3 == 2 && rs1 == 2 && rd && i >= 0 && i < 256 && !(i & 3))	/* c.lwsp */
			c = (uint16_t)(2u << 13 | (i >> 5 & 1) << 12 | rd << 7 | (i >> 2 & 7) << 4 | (i >> 6 & 3) << 2 | 2);
		else if (f3 == 2 && prime(rd) && prime(rs1) && i >= 0 && i < 128 && !(i & 3))	/* c.lw */
			c = (uint16_t)(2u << 13 | (i >> 3 & 7) << 10 | (rs1 - 8) << 7 | (i >> 2 & 1) << 6
				| (i >> 6 & 1) << 5 | (rd - 8) << 2);
		else if (f3 == 4 && prime(rd) && prime(rs1) && i >= 0 && i < 4)	/* c.lbu */
			c = (uint16_t)(4u << 13 | (rs1 - 8) << 7 | (i & 1) << 6 | (i >> 1 & 1) << 5 | (rd - 8) << 2);
		else if ((f3 == 5 || f3 == 1) && prime(rd) && prime(rs1) && (i == 0 || i == 2))	/* c.lhu/c.lh */
			c = (uint16_t)(4u << 13 | 1 << 10 | (rs1 - 8) << 7 | (f3 == 1) << 6 | (i >> 1) << 5 | (rd - 8) << 2);
		break;
	case 0x23: {
		int32_t s = (int32_t)(w >> 25 << 5 | (w >> 7 & 31));

		s = (int32_t)((uint32_t)s << 20) >> 20;
		if (f3 == 2 && rs1 == 2 && s >= 0 && s < 256 && !(s & 3))	/* c.swsp */
			c = (uint16_t)(6u << 13 | (s >> 2 & 15) << 9 | (s >> 6 & 3) << 7 | rs2 << 2 | 2);
		else if (f3 == 2 && prime(rs2) && prime(rs1) && s >= 0 && s < 128 && !(s & 3))	/* c.sw */
			c = (uint16_t)(6u << 13 | (s >> 3 & 7) << 10 | (rs1 - 8) << 7 | (s >> 2 & 1) << 6
				| (s >> 6 & 1) << 5 | (rs2 - 8) << 2);
		else if (f3 == 0 && prime(rs2) && prime(rs1) && s >= 0 && s < 4)	/* c.sb */
			c = (uint16_t)(4u << 13 | 2 << 10 | (rs1 - 8) << 7 | (s & 1) << 6 | (s >> 1 & 1) << 5 | (rs2 - 8) << 2);
		else if (f3 == 1 && prime(rs2) && prime(rs1) && (s == 0 || s == 2))	/* c.sh */
			c = (uint16_t)(4u << 13 | 3 << 10 | (rs1 - 8) << 7 | (s >> 1) << 5 | (rs2 - 8) << 2);
		break;
	}
	case 0x63:
		if ((f3 == 0 || f3 == 1) && rs2 == 0 && prime(rs1)) {
			int32_t o = (int32_t)((w >> 31 << 12) | (w >> 7 & 1) << 11 | (w >> 25 & 63) << 5 | (w >> 8 & 15) << 1);

			o = (int32_t)((uint32_t)o << 19) >> 19;
			if (o >= -256 && o < 256)
				c = (uint16_t)((f3 ? 7u : 6u) << 13 | (o >> 8 & 1) << 12 | (o >> 3 & 3) << 10 | (rs1 - 8) << 7
					| (o >> 6 & 3) << 5 | (o >> 1 & 3) << 3 | (o >> 5 & 1) << 2 | 1);
		}
		break;
	case 0x6f:
		if (rd == 0 || rd == 1) {
			int32_t o = (int32_t)((w >> 31 << 20) | (w >> 12 & 0xff) << 12 | (w >> 20 & 1) << 11 | (w >> 21 & 0x3ff) << 1);

			o = (int32_t)((uint32_t)o << 11) >> 11;
			if (o >= -2048 && o < 2048)
				c = (uint16_t)((rd ? 1u : 5u) << 13 | (o >> 11 & 1) << 12 | (o >> 4 & 1) << 11 | (o >> 8 & 3) << 9
					| (o >> 10 & 1) << 8 | (o >> 6 & 1) << 7 | (o >> 7 & 1) << 6 | (o >> 1 & 7) << 3
					| (o >> 5 & 1) << 2 | 1);
		}
		break;
	case 0x67:
		if (f3 == 0 && i == 0 && rs1 && (rd == 0 || rd == 1))	/* c.jr / c.jalr */
			c = (uint16_t)(4u << 13 | rd << 12 | rs1 << 7 | 2);
		break;
	case 0x73:
		if (w == 0x00100073)
			c = 0x9002;	/* c.ebreak */
		break;
	}
	return c && rv32rec_rvc_expand(c) == w ? c : 0;
}
