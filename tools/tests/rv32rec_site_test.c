/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Checks the site and exit metadata of translated blocks. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rv32rec.h"
#include "rv32rec_rvc.h"
#include "rv32rec_site.h"

#define P	0x80010000u
#define RET(reason, branch)	((RV32REC_X_##reason) << 1 | (branch))

/* t0-t4; none is a fixed register */
enum { T0 = 8, T1, T2, T3, T4 };

static uint32_t r_op(unsigned rs, unsigned rt, unsigned rd, unsigned f)
{
	return rs << 21 | rt << 16 | rd << 11 | f;
}

static uint32_t i_op(unsigned op, unsigned rs, unsigned rt, unsigned imm)
{
	return op << 26 | rs << 21 | rt << 16 | (imm & 0xffff);
}

#define ADDU(d, s, t)	r_op(s, t, d, 0x21)
#define ADD(d, s, t)	r_op(s, t, d, 0x20)
#define MFLO(d)		r_op(0, 0, d, 0x12)
#define JR(s)		r_op(s, 0, 0, 0x08)
#define ADDI(t, s, i)	i_op(0x08, s, t, i)
#define LW(t, s)	i_op(0x23, s, t, 0)
#define SW(t, s)	i_op(0x2b, s, t, 0)
#define BEQ(s, t, o)	i_op(0x04, s, t, o)
#define JAL(a)		(0x0c000000 | ((a) >> 2 & 0x3ffffff))
#define MFC0(t, d)	(0x40000000 | (t) << 16 | (d) << 11)
#define RTPS		0x4a180001
#define LWC2(t, s)	i_op(0x32, s, t, 0)
#define SWC2(t, s)	i_op(0x3a, s, t, 0)
#define SWL(t, s, o)	i_op(0x2a, s, t, o)
#define SWR(t, s, o)	i_op(0x2e, s, t, o)

static struct rv32_meta meta;
static struct rv32rec_env env;
extern int rv32rec_tail_far, rv32rec_relax_long;
extern unsigned rv32rec_relax_passes, rv32rec_relax_final, rv32rec_relax_marks;
extern unsigned rv32rec_relax_changed;
extern int rv32rec_relax_slow;
int rv32rec_relax_try(void *out, uint32_t w, int mark, long off);
size_t rv32rec_emit_try(void *out, uint32_t w);
static const char *name;

static void fail(const char *what)
{
	fprintf(stderr, "%s: %s\n", name, what);
	exit(1);
}

#define CHECK(c)	do { if (!(c)) fail(#c); } while (0)

static void translate(const char *n, const uint32_t *src, unsigned count)
{
	static uint8_t out[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	unsigned words, covered, nexits;

	name = n;
	memset(&meta, 0, sizeof(meta));
	if (!rv32rec_translate(out, sizeof(out), &env, P, src, count, &words,
	    &covered, exits, &nexits, NULL))
		fail("translate");
}

static const struct rv32_site *site(int kind, uint32_t pc)
{
	for (unsigned i = 0; i < meta.nsite; i++)
		if (meta.site[i].kind == kind && meta.site[i].st.pc == pc)
			return &meta.site[i].st;
	fail("missing site");
	return NULL;
}

/* Returns a non-head exit with ret and pc kind. */
static const struct rv32_leave *leave(int ret, int pc, uint32_t target)
{
	for (unsigned i = 1; i < meta.nleave; i++) {
		const struct rv32_leave *l = &meta.leave[i];

		if (l->ret == ret && l->pc == pc
		    && (pc != RV32_PC_CONST || l->target == target))
			return l;
	}
	fail("missing exit");
	return NULL;
}

/* Checks that the block ends with the request exit for pc. */
static void request(int ret, uint32_t pc)
{
	const struct rv32_leave *l = leave(ret, RV32_PC_CONST, pc);
	unsigned n;

	CHECK(l->fixed == RV32_FX_HOST && !l->dload && !l->link);
	for (unsigned i = 0; i < meta.nleave; i++)
		CHECK(meta.leave[i].ret >> 1 < RV32REC_X_EXEC || &meta.leave[i] == l);
	n = 0;
	for (unsigned i = 0; i < meta.nsite; i++)
		n += meta.site[i].kind == RV32_SITE_EXEC;
	CHECK(n == 1);
}

static int cached(const struct rv32_site *st, int r)
{
	for (unsigned k = 0; k < RV32REC_POOL; k++)
		if (st->cached[k] == r)
			return 1;
	return 0;
}

static void check_site(const struct rv32_site *st, unsigned pending,
	int phase, int bd)
{
	CHECK(st->pending == pending);
	CHECK(st->phase == phase);
	CHECK(st->bd == bd);
	CHECK(st->fixed == RV32_FX_HOST);
	/* A dirty pool register holds a guest GPR */
	CHECK(st->dirty < 1u << RV32REC_POOL);
	for (unsigned k = 0; k < RV32REC_POOL; k++)
		CHECK(!(st->dirty >> k & 1) || (st->cached[k] > 0 && st->cached[k] < 32));
}

/* Blocks of loads and stores with pending loads and many cached
   registers, translated into every room from small to large: the code
   stays within the room. */
static void room_check(void)
{
	static uint8_t out[16384 + 1024] __attribute__((aligned(16)));
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	uint32_t src[128];
	unsigned words, covered, nexits, n = 0;
	size_t len;

	name = "room";
	for (unsigned k = 0; n + 4 < 120; k++) {
		unsigned a = 8 + k % 8, b = 8 + (k + 3) % 8, c = 24 + k % 2;

		src[n++] = ADDU(a, a, b);
		src[n++] = LW(a, b);	/* pending: the store uses it */
		src[n++] = SW(c, a);
		src[n++] = ADDU(b, a, c);
	}
	/* GTE commands and transfers, some in delay slots */
	src[n++] = RTPS;
	src[n++] = BEQ(T1, T2, -2);
	src[n++] = RTPS;
	src[n++] = LWC2(1, T0);
	src[n++] = BEQ(T1, T2, -4);
	src[n++] = SWC2(1, T1);
	src[n++] = BEQ(T1, T2, -6);
	src[n++] = LWC2(2, T1);
	src[n++] = SWL(T0, T1, 1);
	src[n++] = BEQ(T1, T2, -8);
	src[n++] = SWR(T2, T0, 2);
	for (unsigned room = 64; room <= 16384; room += 4) {
		memset(out, 0xa5, sizeof(out));
		len = rv32rec_translate(out, room, &env, P, src, n, &words,
			&covered, exits, &nexits, NULL);
		CHECK(len <= room);
		for (unsigned i = room; i < sizeof(out); i++)
			CHECK(out[i] == 0xa5);
	}
}

/* Fused branches with native and store slots, targets without labels,
   and room cuts that omit forward targets. Check output bounds and
   branch targets with RVC on/off, long forms and few relaxation marks. */
static void fused_room_check(void)
{
	static uint8_t out[16384 + 1024] __attribute__((aligned(16)));
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	uint32_t src[RV32REC_BLOCK_INSNS];
	unsigned words, covered, nexits, n = 0, passes;
	size_t len;

	name = "fused room";
	for (unsigned k = 0; n + 5 <= RV32REC_BLOCK_INSNS - 2; k++) {
		src[n++] = LW(T0, T1);
		src[n++] = ADDU(T2, T2, T3);
		if (k % 4 == 3)		/* back to the block start */
			src[n] = i_op(0x05, T2, T3, -(int)(n + 1));
		else if (k % 4 == 2)	/* to the delay slot of the unit before */
			src[n] = BEQ(T2, T3, -5);
		else if (k % 4 == 1)	/* to the last word of the unit before */
			src[n] = BEQ(T2, T3, -4);
		else
			src[n] = BEQ(T2, T3, 2);
		n++;
		src[n++] = k % 2 ? SW(T4, T1) : ADDU(T4, T4, T3);
		src[n++] = ADDU(T4, T4, T2);
	}
	src[n++] = 0x1000ffff;	/* b . */
	src[n++] = 0;
	for (int rvc = 0; rvc < 2; rvc++)
	for (int mode = 0; mode < 3; mode++) {
		env.rvc = rvc;
		rv32rec_relax_long = mode == 1;
		rv32rec_relax_marks = mode == 2 ? 8 : 1024;
		passes = rv32rec_relax_passes;
		len = rv32rec_translate(out, 16384, &env, P, src, n, &words,
			&covered, exits, &nexits, NULL);
		/* The tail reservations cut the block before its end. */
		CHECK(len && words >= 64 && words < n);
		/* Without RVC the slow paths are out of reach of the 32-bit
		   branches; few marks (mode 2) still relax. With RVC whether a
		   branch needs relaxing depends on the code size. */
		CHECK(mode == 1 || rvc || rv32rec_relax_passes > passes);
		for (unsigned room = 64; room <= 16384; room += 4) {
			memset(out, 0xa5, sizeof(out));
			len = rv32rec_translate(out, room, &env, P, src, n, &words,
				&covered, exits, &nexits, NULL);
			CHECK(len <= room);
			for (unsigned i = room; i < sizeof(out); i++)
				CHECK(out[i] == 0xa5);
		}
	}
	env.rvc = 0;
	rv32rec_relax_long = 0;
	rv32rec_relax_marks = 1024;
}

/* A branch out of the block at its start, then loads with slow paths in
   the tail: the due exit goes before the slow paths, within reach of the
   branch's first form, so the block is emitted once. */
static void due_first_check(void)
{
	static uint8_t out[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	uint32_t src[96];
	unsigned n = 0, words, covered, nexits, passes = rv32rec_relax_passes;

	src[n++] = BEQ(T2, T3, 0x200);
	src[n++] = 0;
	/* 93 words: the last load's slow path stays within a branch's reach */
	for (; n < 93; n++)
		src[n] = n % 3 ? ADDU(T4, T4, T3) : LW(T0 + n % 5, T0 + (n + 2) % 5);
	name = "due first";
	memset(&meta, 0, sizeof(meta));
	CHECK(rv32rec_translate(out, sizeof(out), &env, P, src, n, &words,
		&covered, exits, &nexits, NULL));
	/* The whole block, with the slow path of its last load */
	CHECK(words == n && site(RV32_SITE_SLOW, P + 4 * 90));
	CHECK(rv32rec_relax_passes == passes);
}

/* The step API writes nothing when it rejects the room or count, and
   stays within the room it accepts. */
static void step_room_check(void)
{
	static uint8_t out[8192] __attribute__((aligned(16)));
	const uint32_t src[] = { BEQ(T1, T2, 0x10), SW(T0, T3) };
	const uint32_t gte[] = { BEQ(T1, T2, 0x10), RTPS };
	const uint32_t swc2[] = { BEQ(T1, T2, 0x10), SWC2(3, T0) };
	const uint32_t swl[] = { BEQ(T1, T2, 0x10), SWL(T3, T0, 3) };
	unsigned words, covered;
	size_t len;

	name = "step room";
	for (unsigned room = 0; room <= 4096; room += 4) {
		memset(out, 0xa5, sizeof(out));
		len = rv32rec_translate_step(out, room, &env, P, gte, 2, &words, &covered);
		CHECK(len <= room && (len || room >= 1536 || out[0] == 0xa5));
		for (unsigned i = len ? room : 0; i < sizeof(out); i++)
			CHECK(out[i] == 0xa5);
		memset(out, 0xa5, sizeof(out));
		len = rv32rec_translate_step(out, room, &env, P, swc2, 2, &words, &covered);
		CHECK(len <= room && (len || room >= 1536 || out[0] == 0xa5));
		for (unsigned i = len ? room : 0; i < sizeof(out); i++)
			CHECK(out[i] == 0xa5);
		memset(out, 0xa5, sizeof(out));
		len = rv32rec_translate_step(out, room, &env, P, swl, 2, &words, &covered);
		CHECK(len <= room && (len || room >= 1536 || out[0] == 0xa5));
		for (unsigned i = len ? room : 0; i < sizeof(out); i++)
			CHECK(out[i] == 0xa5);
	}
	for (unsigned room = 0; room <= 4096; room += 4) {
		memset(out, 0xa5, sizeof(out));
		len = rv32rec_translate_step(out, room, &env, P, src,
			room == 4096 ? 0 : 2, &words, &covered);
		CHECK(len <= room && (len || room >= 1536 || out[0] == 0xa5));
		for (unsigned i = len ? room : 0; i < sizeof(out); i++)
			CHECK(out[i] == 0xa5);
	}
}

/* Step blocks leave without link slots, also after a branch. */
static void step_check(void)
{
	static uint8_t out[65536] __attribute__((aligned(16)));
	const uint32_t branch[] = { BEQ(T1, T2, 0x10), ADDU(T0, T1, T2) };
	const uint32_t jal[] = { JAL(P + 0x100), 0 };
	const uint32_t *srcs[] = { branch, jal };
	unsigned words, covered;

	for (unsigned s = 0; s < 2; s++) {
		name = "step";
		memset(&meta, 0, sizeof(meta));
		CHECK(rv32rec_translate_step(out, sizeof(out), &env, P, srcs[s], 2,
			&words, &covered));
		CHECK(words == 2 && covered == 2 && meta.nleave >= 2);
		/* The runtime load is committed before the slot. */
		for (unsigned i = 0; i < meta.nleave; i++)
			CHECK(!meta.leave[i].link && !meta.leave[i].ddyn);
	}
	/* An overflow: its site has the runtime load, its exit no longer. */
	{
		const uint32_t add[] = { ADD(T0, T1, T2) };
		const struct rv32_leave *l;

		memset(&meta, 0, sizeof(meta));
		CHECK(rv32rec_translate_step(out, sizeof(out), &env, P, add, 1,
			&words, &covered));
		CHECK(site(RV32_SITE_TRAP, P)->ddyn);
		l = leave(RET(OV, 0), RV32_PC_CONST, P);
		CHECK(!l->ddyn);
		l = leave(RET(CUT, 0), RV32_PC_CONST, P + 4);
		CHECK(l->ddyn);
	}
	/* A store: its site and its exits keep the runtime load. */
	{
		const uint32_t store[] = { SW(T0, T3) };

		memset(&meta, 0, sizeof(meta));
		CHECK(rv32rec_translate_step(out, sizeof(out), &env, P, store, 1,
			&words, &covered));
		CHECK(site(RV32_SITE_SLOW, P)->ddyn);
		for (unsigned i = 1; i < meta.nleave; i++)
			CHECK(meta.leave[i].ddyn && !meta.leave[i].link);
	}
}

/* Plan facts (design.txt 2): constant addresses, sp offsets from the block
   entry, the load delay (the next instruction sees the old value; a write
   there cancels the load) and joins, which drop every fact. */
static void plan_check(void)
{
	enum { SP = 29, RA = 31, A0 = 4, V0 = 2 };
	const uint32_t src[] = {
		i_op(0x0f, 0, T0, 0x8001),	/* 0 lui */
		i_op(0x0d, T0, T0, 0x234),	/* 1 t0 = 0x80010234 */
		i_op(0x23, T0, V0, 4),		/* 2 lw: constant 0x80010238 */
		i_op(0x09, SP, SP, -32),	/* 3 */
		i_op(0x2b, SP, RA, 28),		/* 4 sw: sp - 4 */
		i_op(0x23, A0, T0, 0),		/* 5 other; t0 is loaded at 7 */
		i_op(0x23, T0, T1, 8),		/* 6 the old t0: constant 0x8001023c */
		i_op(0x23, T0, T2, 0),		/* 7 the loaded t0: other */
		i_op(0x23, A0, T3, 0),		/* 8 other; cancelled at 9 */
		i_op(0x09, 0, T3, 0x55),	/* 9 t3 = 0x55 */
		i_op(0x23, T3, T4, 0),		/* 10 constant 0x55 */
		i_op(0x05, A0, 0, 1),		/* 11 bne to 13 */
		0,				/* 12 */
		i_op(0x23, T3, 13, 0),		/* 13 join: other */
		i_op(0x23, SP, 14, 0),		/* 14 join: other */
		0x1000ffff, 0,			/* b . */
	};
	static const struct { uint8_t def, ver, mem, store; uint32_t addr; } want[] = {
		{T0, 1, 0, 0, 0}, {T0, 2, 0, 0, 0}, {V0, 1, 1, 0, 0x80010238}, {SP, 1, 0, 0, 0},
		{0, 0, 2, 1, 0xfffffffc}, {T0, 3, 3, 0, 0}, {T1, 1, 1, 0, 0x8001023c},
		{T2, 1, 3, 0, 0}, {T3, 1, 3, 0, 0}, {T3, 1, 0, 0, 0}, {T4, 1, 1, 0, 0x55},
		{0, 0, 0, 0, 0}, {0, 0, 0, 0, 0}, {13, 1, 3, 0, 0}, {14, 1, 3, 0, 0},
	};
	const unsigned count = sizeof(src) / sizeof(*src);
	struct rv32_fact f[32];

	translate("plan facts", src, count);
	CHECK(rv32rec_plan_facts(f, 32) == count);
	for (unsigned i = 0; i < sizeof(want) / sizeof(*want); i++)
		if (f[i].def != want[i].def || f[i].ver != want[i].ver || f[i].mem != want[i].mem
		    || f[i].store != want[i].store || (want[i].mem && f[i].addr != want[i].addr)) {
			fprintf(stderr, "fact %u: def %u ver %u mem %u store %u addr %08x\n", i,
				f[i].def, f[i].ver, f[i].mem, f[i].store, (unsigned)f[i].addr);
			fail("plan facts");
		}
	CHECK(f[2].width == 4 && f[4].width == 4);
}

/* Any address: the site test does not run code. */
static uint32_t gte_handler(uint32_t code)
{
	return 0x40001000 + 4 * (code & 0x3f);
}

/* A block with branches out of range of their first form is translated
   again with longer forms for them: no block-wide long forms, and the same
   records as a translation with every branch in its longest form (records
   hold no code offsets). A short block is translated once. Here TAIL_N
   loads, which relax once; with more loads the second emission can raise
   more branches (their long forms move the tails) and is then the final
   one. */
#define TAIL_N	32
static void tail_check(void)
{
	static uint8_t a[65536] __attribute__((aligned(16)));
	static uint8_t b[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit ea[RV32REC_MAX_EXITS], eb[RV32REC_MAX_EXITS];
	static struct rv32_meta ma;
	uint32_t src[RV32REC_BLOCK_INSNS];
	unsigned words, covered, na, nb, final = rv32rec_relax_final;
	size_t la, lb;

	/* Loads, each with its LUT path in the tail */
	for (unsigned i = 0; i < RV32REC_BLOCK_INSNS; i++)
		src[i] = LW(T0 + i % 5, T0 + (i + 2) % 5);
	unsigned passes = rv32rec_relax_passes;

	name = "tail relax";
	memset(&meta, 0, sizeof(meta));
	la = rv32rec_translate(a, sizeof(a), &env, P, src, TAIL_N, &words,
		&covered, ea, &na, NULL);
	CHECK(la && rv32rec_relax_passes > passes && rv32rec_relax_passes - passes <= 2
		&& rv32rec_relax_final == final);
	ma = meta;
	memset(&meta, 0, sizeof(meta));
	rv32rec_relax_long = 1;
	lb = rv32rec_translate(b, sizeof(b), &env, P, src, TAIL_N, &words,
		&covered, eb, &nb, NULL);
	rv32rec_relax_long = 0;
	CHECK(lb > la && na == nb);
	CHECK(ma.nsite == meta.nsite && ma.nleave == meta.nleave);
	CHECK(!memcmp(ma.site, meta.site, meta.nsite * sizeof(*meta.site)));
	CHECK(!memcmp(ma.leave, meta.leave, meta.nleave * sizeof(*meta.leave)));
	passes = rv32rec_relax_passes;
	translate("tail near", src, 8);
	CHECK(rv32rec_relax_passes == passes && rv32rec_relax_final == final);

	/* The whole block with every branch in its longest form */
	memset(&meta, 0, sizeof(meta));
	rv32rec_relax_long = 1;
	lb = rv32rec_translate(b, sizeof(b), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, eb, &nb, NULL);
	rv32rec_relax_long = 0;
	ma = meta;

	/* Branches without marks out of range: the second emission is the
	   final one, the same as every branch long from the start. */
	name = "tail no marks";
	rv32rec_relax_marks = 8;
	passes = rv32rec_relax_passes;
	memset(&meta, 0, sizeof(meta));
	la = rv32rec_translate(a, sizeof(a), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, ea, &na, NULL);
	rv32rec_relax_marks = 1024;
	CHECK(la && la == lb && !memcmp(a, b, la) && na == nb);
	CHECK(rv32rec_relax_passes == passes + 1 && rv32rec_relax_final == final + 1);
	CHECK(ma.nsite == meta.nsite && ma.nleave == meta.nleave);

	/* Marks one form at a time: the marked emission still has branches
	   out of range, so the third emission is the final one. */
	name = "tail cap";
	rv32rec_relax_slow = 1;
	final = rv32rec_relax_final;
	passes = rv32rec_relax_passes;
	memset(&meta, 0, sizeof(meta));
	la = rv32rec_translate(a, sizeof(a), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, ea, &na, NULL);
	rv32rec_relax_slow = 0;
	CHECK(la == lb && !memcmp(a, b, la));
	CHECK(rv32rec_relax_passes == passes + 2 && rv32rec_relax_final == final + 1);

	/* Too little room for the marked emission: its block ends earlier,
	   so the final emission follows; it fits the room. */
	name = "tail room";
	final = rv32rec_relax_final;
	passes = rv32rec_relax_passes;
	memset(&meta, 0, sizeof(meta));
	lb = rv32rec_translate(b, la - 64, &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, eb, &nb, NULL);
	CHECK(lb && lb <= la - 64 && words < RV32REC_BLOCK_INSNS);
	CHECK(rv32rec_relax_final == final + 1 && rv32rec_relax_passes - passes == 2);

	/* With RVC: branches without marks out of range, as above */
	name = "tail no marks rvc";
	env.rvc = 1;
	memset(&meta, 0, sizeof(meta));
	rv32rec_relax_long = 1;
	lb = rv32rec_translate(b, sizeof(b), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, eb, &nb, NULL);
	rv32rec_relax_long = 0;
	rv32rec_relax_marks = 8;
	final = rv32rec_relax_final;
	passes = rv32rec_relax_passes;
	la = rv32rec_translate(a, sizeof(a), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, ea, &na, NULL);
	rv32rec_relax_marks = 1024;
	env.rvc = 0;
	CHECK(la && la == lb && !memcmp(a, b, la) && na == nb);
	CHECK(rv32rec_relax_passes == passes + 1 && rv32rec_relax_final == final + 1);
}

/* Rooms where the marked emission ends the block earlier than the first:
   the marks do not fit its branches, so the final emission follows, and it
   fits the room. Some room in the scan must give such a change. */
static void room_choice_check(void)
{
	static uint8_t a[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit ea[RV32REC_MAX_EXITS];
	uint32_t src[64];
	unsigned words, covered, na, seen = 0;

	for (unsigned i = 0; i < 64; i++)
		src[i] = LW(T0 + i % 5, T0 + (i + 2) % 5);
	name = "room choice";
	for (size_t room = 8192; room <= 20480; room += 64) {
		unsigned changed = rv32rec_relax_changed, final = rv32rec_relax_final;
		unsigned passes = rv32rec_relax_passes;
		size_t la;

		memset(&meta, 0, sizeof(meta));
		la = rv32rec_translate(a, room, &env, P, src, 64, &words, &covered, ea, &na, NULL);
		CHECK(la <= room && rv32rec_relax_passes - passes <= 2);
		if (rv32rec_relax_changed == changed)
			continue;
		seen++;
		CHECK(la && rv32rec_relax_final == final + 1 && rv32rec_relax_passes - passes == 2);
	}
	CHECK(seen);
}

/* With compression, the tail's jumps back to 24 loads are farther than
   c.j reaches; they are jal from the first emission, so the block (with
   its tail within a branch's reach) is emitted once. */
static void jump_back_check(void)
{
	static uint8_t a[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit ea[RV32REC_MAX_EXITS];
	uint32_t src[24];
	unsigned words, covered, na, passes = rv32rec_relax_passes;
	size_t la;

	for (unsigned i = 0; i < 24; i++)
		src[i] = LW(T0 + i % 5, T0 + (i + 2) % 5);
	name = "jump back";
	env.rvc = 1;
	memset(&meta, 0, sizeof(meta));
	la = rv32rec_translate(a, sizeof(a), &env, P, src, 24, &words, &covered, ea, &na, NULL);
	env.rvc = 0;
	CHECK(la > 2048 && la < 4096 && words >= 23 && rv32rec_relax_passes == passes);
}

/* Each form reaches exactly its range from its own pc, and one halfword
   more asks for the next form: c.beqz [-256, 254], c.j [-2048, 2046], a
   branch [-4096, 4094], jal [-1048576, 1048574]; the long branch form
   reaches as far as jal from its second word. */
static void relax_range_check(void)
{
	static uint8_t buf[5 << 20] __attribute__((aligned(4)));
	static const struct { uint32_t w; int mark; long lo, hi; int next; } c[] = {
		{ 0x00040063, 0, -256, 254, 1 },	/* beq s0, zero: c.beqz */
		{ 0x0000006f, 0, -2048, 2046, 1 },	/* jal zero: c.j */
		{ 0x00040063, 1, -4096, 4094, 2 },	/* beq s0, zero */
		{ 0x00b50063, 1, -4096, 4094, 2 },	/* beq a0, a1 */
		{ 0x0000006f, 1, -1048576, 1048574, 3 },	/* jal zero */
		{ 0x00040063, 2, -1048576 + 4, 1048574 + 4, 3 },	/* bne over jal */
	};

	name = "relax range";
	for (unsigned i = 0; i < sizeof(c) / sizeof(*c); i++)
		for (unsigned a = 0; a < 4; a += 2) {
			uint8_t *at = buf + (5 << 19) + a;

			CHECK(rv32rec_relax_try(at, c[i].w, c[i].mark, c[i].lo) == c[i].mark);
			CHECK(rv32rec_relax_try(at, c[i].w, c[i].mark, c[i].hi) == c[i].mark);
			CHECK(rv32rec_relax_try(at, c[i].w, c[i].mark, c[i].lo - 2) == c[i].next);
			CHECK(rv32rec_relax_try(at, c[i].w, c[i].mark, c[i].hi + 2) == c[i].next);
		}

	/* Distances whose low bits fit a shorter form ask for the form that
	   reaches them. */
	static const struct { uint32_t w; int mark; long off; int want; } wrap[] = {
		{ 0x00040063, 0, 8192, 2 },	/* c.beqz: offset bits 0 */
		{ 0x00040063, 0, -8192, 2 },
		{ 0x00040063, 0, 8194, 2 },
		{ 0x00040063, 0, 4096 + 2, 2 },
		{ 0x00040063, 0, 512, 1 },
		{ 0x0000006f, 0, 4096, 1 },	/* c.j: offset bits 0 */
		{ 0x0000006f, 0, 2097152, 1 },
		{ 0x0000006f, 0, -2097152 - 2, 1 },
		{ 0x00040063, 1, 8192, 2 },	/* beq: offset bits 0 */
		{ 0x00040063, 1, -8192 - 2, 2 },
		{ 0x0000006f, 1, 2097152, 3 },	/* jal: offset bits 0 */
		{ 0x0000006f, 1, -2097152, 3 },
		{ 0x00040063, 2, 2097152 + 4, 3 },	/* bne over jal */
	};

	for (unsigned i = 0; i < sizeof(wrap) / sizeof(*wrap); i++)
		CHECK(rv32rec_relax_try(buf + (5 << 19), wrap[i].w, wrap[i].mark, wrap[i].off)
			== wrap[i].want);
}

/* A register move as add rd, zero, rs (rv32rec_gen.c move_form()), or w */
static uint32_t move_form(uint32_t w)
{
	uint32_t op = w & 0x7f, rd = w >> 7 & 31, f3 = w >> 12 & 7;
	uint32_t rs1 = w >> 15 & 31, rs2 = w >> 20 & 31, f7 = w >> 25, rs = 0;

	if (!rd || (f3 != 0 && f3 != 4 && f3 != 6))
		return w;
	if (op == 0x13 && !(w >> 20))
		rs = rs1;
	else if (op == 0x33 && (!f7 || (f7 == 0x20 && !f3)))
		rs = !rs2 ? rs1 : !rs1 && !f7 ? rs2 : 0;
	return rs ? rs << 20 | rd << 7 | 0x33 : w;
}

/* emit() writes the general compressor's 16-bit form of a word when it
   has one, else c.mv for a register move, else the word: ALU, shift,
   load, store and LUI words over their register fields and immediate
   edges. */
static void emit_form_check(void)
{
	static const uint32_t ops[] = { 0x13, 0x33, 0x03, 0x23, 0x37, 0x73 };
	static const int32_t imms[] = { 0, 1, 2, 4, 31, 32, -32, -33, 63, 64, 124,
		128, 252, 255, 256, 508, 512, 1020, 1024, -1, -16, -512, -2048, 2047 };
	static const uint32_t f7s[] = { 0, 0x20, 0x01, 0x30, 0x04 };
	uint8_t out[8];
	unsigned long n = 0;

	name = "emit form";
	for (unsigned o = 0; o < sizeof(ops) / sizeof(*ops); o++)
		for (uint32_t f3 = 0; f3 < 8; f3++)
			for (uint32_t rd = 0; rd < 32; rd++)
				for (uint32_t rs1 = 0; rs1 < 32; rs1++)
					for (unsigned k = 0; k < 32 + sizeof(imms) / sizeof(*imms); k++) {
						uint32_t w, hi;
						uint16_t c;
						size_t len;

						/* register rs2 with each funct7, or an immediate */
						if (k < 32)
							hi = f7s[k % 5] << 25 | k << 20;
						else
							hi = (uint32_t)imms[k - 32] << 20;
						/* For a store, the rd field holds offset bits. */
						if (ops[o] == 0x37)
							w = (uint32_t)imms[k % (sizeof(imms) / sizeof(*imms))] << 12
								| rd << 7;
						else
							w = hi | rs1 << 15 | f3 << 12 | rd << 7;
						w |= ops[o];
						if (ops[o] == 0x73 && (rd || rs1 || f3))
							continue;
						c = rv32rec_rvc_compress(w);
						if (!c)
							c = rv32rec_rvc_compress(move_form(w));
						len = rv32rec_emit_try(out, w);
						if (c)
							CHECK(len == 2 && (out[0] | out[1] << 8) == c);
						else
							CHECK(len == 4 && (out[0] | out[1] << 8 | out[2] << 16
								| (uint32_t)out[3] << 24) == w);
						n++;
					}
	CHECK(n > 1000000);
}

/* patch() of the 16-bit forms keeps the branch and its register: c.beqz
   and c.bnez for each of x8-x15 and c.j, at every offset in reach, at both
   halfword positions. */
static void relax_short_check(void)
{
	static uint8_t buf[8192] __attribute__((aligned(4)));

	name = "relax short";
	for (unsigned a = 0; a < 4; a += 2) {
		uint8_t *at = buf + 4096 + a;

		for (uint32_t f3 = 0; f3 < 2; f3++)
			for (uint32_t r = 8; r < 16; r++)
				for (long off = -256; off < 256; off += 2) {
					uint32_t i = (uint32_t)off & 0x1fff;

					CHECK(rv32rec_relax_try(at, f3 << 12 | r << 15 | 0x63, 0, off) == 0);
					CHECK(rv32rec_rvc_expand(*(uint16_t *)at)
						== ((i >> 12 & 1) << 31 | (i >> 5 & 63) << 25 | r << 15
						| f3 << 12 | (i >> 1 & 15) << 8 | (i >> 11 & 1) << 7 | 0x63));
				}
		for (long off = -2048; off < 2048; off += 2) {
			uint32_t i = (uint32_t)off & 0x1fffff;

			CHECK(rv32rec_relax_try(at, 0x6f, 0, off) == 0);
			CHECK(rv32rec_rvc_expand(*(uint16_t *)at)
				== ((i >> 20 & 1) << 31 | (i >> 1 & 0x3ff) << 21 | (i >> 11 & 1) << 20
				| (i >> 12 & 0xff) << 12 | 0x6f));
		}
	}
}

/* T1 with the long tail forms: two guarded loads, then stores that put
   the guard's tail paths out of branch range */
static void t1_long_check(void)
{
	static uint8_t a[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit ea[RV32REC_MAX_EXITS];
	static uint32_t src[122];
	unsigned words, covered, na;

	src[0] = i_op(0x23, T0 + 4, T0, 0);
	src[1] = i_op(0x23, T0 + 4, T1, 4);
	for (unsigned i = 2; i < 120; i++)
		src[i] = i_op(0x2b, T0 + 6, T0, 4 * i);
	src[120] = 0x1000ffff;
	src[121] = 0;
	name = "t1 long";
	env.t1 = 1;
	env.t1_fail = 0x58006000;
	for (int far = 0; far < 2; far++)
		for (int rvc = 0; rvc < 2; rvc++) {
			rv32rec_tail_far = far;
			env.rvc = rvc;
			memset(&meta, 0, sizeof(meta));
			CHECK(rv32rec_translate(a, sizeof(a), &env, P, src, 122, &words, &covered,
				ea, &na, NULL) && words == 122);
		}
	rv32rec_tail_far = 0;
	env.rvc = 0;
	env.t1 = 0;
}

/* A built store slow path with T1 facts live: two hp slots saved, four
   guest registers reloaded, a pending load, the dirty exit, far calls,
   RVC off; it fits RV32REC_SLOW_MAX and writes nothing past its size. The
   same path 4 bytes on in a room of its size has the same bytes; with 4
   bytes less, nothing is built or written past the room. */
static void t1_store_build_check(void)
{
	/* cont is 32 bytes before the stub: inside the array */
	static uint8_t backing[128] __attribute__((aligned(4)));
	static uint8_t out[RV32REC_SLOW_MAX + 64] __attribute__((aligned(4)));
	uint8_t *stub = backing + 32, *d = stub + RV32REC_STUB_BYTES;
	uint64_t cache = 0;
	const int8_t tags[8] = { 32 + 4, 32 + 5, -1, -1, 8, 9, 10, 11 };
	uint32_t ram = (P - 0x80000000u) >> 2, next = P + 8;
	size_t n;

	name = "t1 store build";
	memset(stub, 0, 64);
	memset(out, 0xa5, sizeof(out));
	for (unsigned k = 0; k < 8; k++)
		cache |= (uint64_t)(tags[k] + 1) << (6 * k);
	d[0] = 1 | 2 << 4;		/* RV32_CALL_STORE, SW */
	d[1] = 1 << 6 | 1 << 7;		/* all tags, next */
	d[2] = 28 | 1 << 5;		/* value in t3, exit */
	d[3] = 5;			/* load pending to a1 */
	d[4] = 255;
	d[5] = 0;			/* no dirty register */
	d[6] = 0xf0;			/* back to the stub - 32 */
	d[7] = 0xff;
	d[8] = ram;			/* pc in RAM */
	d[9] = ram >> 8;
	d[10] = ram >> 16;
	for (unsigned k = 0; k < 6; k++)
		d[11 + k] = cache >> (8 * k);
	memcpy(d + 17, &next, 4);
	env.rvc = 0;
	/* T1 may be off when the path is built: the same code, two slots
	   saved to the stack and loaded back. */
	for (int t1 = 1; t1 >= 0; t1--) {
		static uint8_t first[RV32REC_SLOW_MAX];
		unsigned saves = 0, loads = 0;

		env.t1 = t1;
		memset(out, 0xa5, sizeof(out));
		n = rv32rec_slow_build(out, sizeof(out), &env, stub);
		CHECK(n && n <= RV32REC_SLOW_MAX);
		for (size_t k = n; k < sizeof(out); k++)
			CHECK(out[k] == 0xa5);
		for (size_t k = 0; k + 4 <= n; k += 4) {
			uint32_t w;

			memcpy(&w, out + k, 4);
			/* sw x, 44 + 4j(sp) and lw x, 44 + 4j(sp): the slow path slots */
			saves += (w & 0x000fffff & ~0xf80u) == 0x00012023
				&& ((w >> 25) << 5 | (w >> 7 & 31)) - 44 < 20;
			loads += (w & 0x000fffff & ~0xf80u) == 0x00012003 && (w >> 20) - 44 < 20;
		}
		CHECK(saves == 2 && loads == 2);
		if (t1)
			memcpy(first, out, n);
		else
			CHECK(!memcmp(first, out, n));
		memset(out, 0xa5, sizeof(out));
		CHECK(rv32rec_slow_build(out + 4, n, &env, stub) == n);
		CHECK(!memcmp(out + 4, first, n) && out[n + 4] == 0xa5);
		memset(out, 0xa5, sizeof(out));
		CHECK(!rv32rec_slow_build(out, n - 4, &env, stub));
		for (size_t k = n - 4; k < sizeof(out); k++)
			CHECK(out[k] == 0xa5);
	}
	env.t1 = 0;
}

/* Descriptor length from its fields: prefix 5, busy 2, dirty 1, cont 2,
   pc 3 (aligned KSEG0 RAM) or 4, tags (a slot mask and 6 bits per used
   slot, or all 8 slots in 6 bytes), addr 4, next 4 when not pc + 4; even */
static unsigned desc_size(const struct rv32rec_desc *f)
{
	unsigned used = 0, n;

	for (unsigned k = 0; k < RV32REC_POOL; k++)
		used += f->st.cached[k] >= 0;
	n = 5 + 2 * f->st.busy + 3 + (f->st.pc - 0x80000000u < 0x200000 && !(f->st.pc & 3) ? 3 : 4)
		+ (used > 5 ? 6 : 1 + (6 * used + 7) / 8) + 4 * f->addr_known
		+ 4 * (f->exit && f->next != f->st.pc + 4);
	return n + (n & 1);
}

static uint32_t desc_seed = 0x9e3779b9;

static uint32_t desc_rand(void)
{
	desc_seed ^= desc_seed << 13;
	desc_seed ^= desc_seed >> 17;
	desc_seed ^= desc_seed << 5;
	return desc_seed;
}

/* One descriptor: written at its length, read back to the same fields,
   the same bytes over any old contents, the prefix the shared routine
   reads in place; with one byte less, nothing written */
static void desc_one(const struct rv32rec_desc *f)
{
	/* cont may point 64 KiB either way of the stub */
	static uint8_t abuf[2 * 65536 + 64], bbuf[2 * 65536 + 64];
	uint8_t *a = abuf + 65536, *b = bbuf + 65536;
	struct rv32rec_desc r;
	unsigned n = desc_size(f);
	const uint8_t *d = a + RV32REC_STUB_BYTES;

	memset(a, 0xa5, 64);
	memset(b, 0x5a, 64);
	CHECK(n <= 28 && rv32rec_desc_try(a, n, f, &r) == n);
	CHECK(rv32rec_desc_try(b, 64 - RV32REC_STUB_BYTES, f, &r) == n);
	CHECK(!memcmp(a + RV32REC_STUB_BYTES, b + RV32REC_STUB_BYTES, n));
	CHECK(a[RV32REC_STUB_BYTES + n] == 0xa5 && b[RV32REC_STUB_BYTES + n] == 0x5a);
	CHECK(r.call == f->call && r.fk == f->fk && r.sk == f->sk && r.value == f->value
		&& r.exit == f->exit && r.addr_known == f->addr_known && r.back == f->back);
	CHECK(!f->addr_known || r.addr == f->addr);
	CHECK(r.next == (f->exit ? f->next : 0));
	CHECK(r.st.pc == f->st.pc && r.st.pending == f->st.pending && r.st.dload == f->st.dload
		&& r.st.dword == f->st.dword && r.st.ddyn == f->st.ddyn && r.st.busy == f->st.busy
		&& r.st.dirty == (f->st.dirty & 0xff));
	CHECK(!memcmp(r.st.cached, f->st.cached, sizeof(r.st.cached)));
	if (f->st.busy)
		CHECK(r.st.busy_n == f->st.busy_n && r.st.busy_lat == f->st.busy_lat
			&& r.st.busy_chk == f->st.busy_chk && d[5] == f->st.busy_n
			&& d[6] == (f->st.busy_lat | f->st.busy_chk << 7));
	CHECK((d[3] >> 6 & 1) == f->st.busy && d[4] == f->st.pending);
	memset(a, 0xa5, 64);
	CHECK(!rv32rec_desc_try(a, n - 1, f, &r));
	for (unsigned k = 0; k < 64; k++)
		CHECK(a[k] == 0xa5);
}

/* Slow path descriptors: every call and helper, the pc, next, tag and
   cont limits, then random fields; and what the fail path reads from
   a stub (rv32rec_slow_site(), rv32rec_slow_spill()) */
static void desc_check(void)
{
	static const uint8_t calls[][2] = { { 0, 5 }, { 1, 3 }, { 2, 2 }, { 5, 2 }, { 6, 2 } };
	static const uint32_t pcs[] = { 0x80000000, 0x801ffffc, 0x80200000, 0x80010002,
		0x00010000, 0xa0010000, 0xbfc00180, 0xfffffffc };
	static const int8_t tags[] = { -1, 0, 31, 32, 62 };
	struct rv32rec_desc f;

	name = "descriptor";
	for (unsigned c = 0; c < 5; c++)
		for (unsigned fk = 0; fk < calls[c][1]; fk++)
			for (unsigned sk = 0; sk <= (calls[c][0] < 2 ? calls[c][1] : 0); sk++) {
				memset(&f, 0, sizeof(f));
				memset(f.st.cached, -1, sizeof(f.st.cached));
				f.call = calls[c][0];
				f.fk = fk;
				f.sk = sk;
				f.value = (fk * 7 + sk) & 31;
				f.st.pc = P;
				desc_one(&f);
			}
	for (unsigned i = 0; i < sizeof(pcs) / sizeof(pcs[0]); i++)
		for (unsigned nx = 0; nx < 3; nx++) {
			memset(&f, 0, sizeof(f));
			memset(f.st.cached, -1, sizeof(f.st.cached));
			f.call = 1;
			f.exit = 1;
			f.st.pc = pcs[i];
			f.next = nx == 0 ? pcs[i] + 4 : nx == 1 ? pcs[i] + 8 : 0;
			desc_one(&f);
		}
	for (unsigned t = 0; t < sizeof(tags); t++)
		for (unsigned m = 0; m < 256; m++) {
			memset(&f, 0, sizeof(f));
			for (unsigned k = 0; k < RV32REC_POOL; k++)
				f.st.cached[k] = m >> k & 1 ? tags[(t + k) % sizeof(tags)] : -1;
			f.st.pc = P;
			f.st.dirty = m;
			f.back = m & 1 ? -32768 : 32767;
			desc_one(&f);
		}
	for (unsigned i = 0; i < 200000; i++) {
		uint32_t r = desc_rand(), q = desc_rand();
		unsigned c = r % 5;

		memset(&f, 0, sizeof(f));
		f.call = calls[c][0];
		f.fk = (r >> 3) % calls[c][1];
		f.sk = calls[c][0] < 2 ? (r >> 6) % (calls[c][1] + 1) : 0;
		f.value = r >> 9 & 31;
		f.exit = r >> 14 & 1;
		f.addr_known = r >> 15 & 1;
		f.back = (int16_t)(q >> 16);
		f.addr = desc_rand();
		f.st.pc = r >> 16 & 1 ? 0x80000000u | (q & 0x1ffffc) : desc_rand();
		f.next = r >> 17 & 1 ? f.st.pc + 4 : desc_rand();
		f.st.pending = q & 255;
		f.st.dload = q >> 8 & 31;
		f.st.dword = q >> 13 & 1;
		f.st.ddyn = q >> 14 & 1;
		f.st.busy = r >> 18 & 1;
		if (f.st.busy) {
			f.st.busy_n = desc_rand() & 255;
			f.st.busy_lat = desc_rand() & 127;
			f.st.busy_chk = r >> 19 & 1;
		}
		f.st.dirty = desc_rand() & 255;
		q = desc_rand();
		for (unsigned k = 0; k < RV32REC_POOL; k++)
			f.st.cached[k] = q >> (4 * k) & 1 ? -1 : (int8_t)(q >> (4 * k + 1) & 7) * 9 % 63;
		desc_one(&f);
	}

	/* The fail path: a dirty and a clean guest register and a T1 tag;
	   only the dirty one is spilled, from the build frame */
	{
		static uint8_t sbuf[2 * 65536 + 64];
		uint8_t *stub = sbuf + 65536;
		struct rv32rec_desc r;
		uint32_t frame[16], gpr[34], pc, pending, dload, dword;

		memset(&f, 0, sizeof(f));
		memset(f.st.cached, -1, sizeof(f.st.cached));
		f.call = 0;
		f.st.cached[1] = 9;
		f.st.cached[3] = 12;
		f.st.cached[6] = 32 + 3;
		f.st.dirty = 1 << 1;
		f.st.pc = 0x801ffffc;
		f.st.pending = 255;
		f.st.dload = 7;
		f.st.dword = 1;
		f.st.busy = 1;
		f.st.busy_n = 200;
		f.st.busy_lat = 127;
		f.st.busy_chk = 1;
		CHECK(rv32rec_desc_try(stub, 64 - RV32REC_STUB_BYTES, &f, &r) == desc_size(&f));
		rv32rec_slow_site(stub, &pc, &pending, &dload, &dword);
		CHECK(pc == 0x801ffffc && pending == 255 && dload == 7 && dword == 1);
		for (unsigned k = 0; k < 16; k++)
			frame[k] = 0x1000 + k;
		memset(gpr, 0, sizeof(gpr));
		rv32rec_slow_spill(stub, frame, gpr);
		for (unsigned k = 0; k < 34; k++)
			/* slot 1 is t4 (x13), build_saved[12] */
			CHECK(gpr[k] == (k == 9 ? frame[12] : 0));
	}
}

/* The largest T1 blocks: a guard on every other load or store of a full
   window (a guarded store takes two slow entries), all layouts */
static void t1_max_block_check(void)
{
	static uint8_t a[1 << 20] __attribute__((aligned(16)));
	static struct rv32rec_exit ea[RV32REC_MAX_EXITS];
	static uint32_t src[RV32REC_BLOCK_INSNS];
	unsigned words, covered, na;

	name = "t1 max block";
	env.t1 = 1;
	env.t1_fail = 0x58006000;
	env.ram = 0x60000000;
	for (unsigned pat = 0; pat < 4; pat++) {
		uint32_t op = pat < 2 ? 0x23 : 0x2b;

		for (unsigned i = 0; i < RV32REC_BLOCK_INSNS; i++)
			src[i] = pat & 1 ? (i % 2 ? i_op(op, T0, T0, 4) : i_op(op, T0, T1, 0))
				: i % 3 == 0 ? i_op(op, T0, T1, 0) : i % 3 == 1 ? i_op(op, T0, T2, 4)
				: i_op(0x09, T0, T0, 8);
		for (int far = 0; far < 2; far++)
			for (int rvc = 0; rvc < 2; rvc++)
				for (int lazy = 0; lazy < 2; lazy++) {
					rv32rec_tail_far = far;
					env.rvc = rvc;
					env.lazy = lazy;
					memset(&meta, 0, sizeof(meta));
					CHECK(rv32rec_translate(a, sizeof(a), &env, P, src,
						RV32REC_BLOCK_INSNS, &words, &covered, ea, &na, NULL)
						&& words >= RV32REC_BLOCK_INSNS - 2);
				}
	}
	rv32rec_tail_far = 0;
	env.rvc = env.lazy = 0;
	env.t1 = 0;
	env.ram = 0x60000000;
}

/* JR ra with each slot kind after 0, 4 or 8 words, at 0, 1 and 2 code cache
   ways, RVC off and on, normal relaxation, a full mark table and all long
   forms: for every room from 64 to 2048 bytes the output stays inside it. */
static void jrc_room_check(void)
{
    static uint8_t out[2048 + 1024] __attribute__((aligned(16)));
    static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
    const uint32_t slots[] = {0, ADDU(T0, T1, T2), SW(T0, T1), LW(T0, T1),
        RTPS, SWL(T0, T1, 1), SWC2(1, T1), ADD(T0, T1, T2)};
    uint32_t src[20];
    unsigned complete = 0;

    env.jrc_site = 0x58008000;
    for (unsigned ways = 0; ways <= 2; ways++)
    for (unsigned rvc = 0; rvc < 2; rvc++)
    for (unsigned mode = 0; mode < 3; mode++)
    for (unsigned pre = 0; pre <= 8; pre += 4)
    for (unsigned slot = 0; slot < sizeof(slots) / sizeof(slots[0]); slot++) {
        unsigned n = 0;

        env.jrc_ways = ways;
        env.rvc = rvc;
        rv32rec_relax_long = mode == 2;
        rv32rec_relax_marks = mode == 1 ? 8 : 1024;
        for (; n < pre; n++)
            src[n] = n % 2 ? LW(31, T1) : ADDU(T0, T1, T2);
        src[n++] = JR(31);
        src[n++] = slots[slot];
        for (unsigned room = 64; room <= 2048; room += 4) {
            unsigned words, covered, nexits;
            size_t len;

            memset(out, 0xa5, sizeof(out));
            memset(&meta, 0, sizeof(meta));
            len = rv32rec_translate(out, room, &env, P, src, n, &words, &covered,
                exits, &nexits, NULL);
            CHECK(len <= room);
            for (unsigned k = room; k < sizeof(out); k++)
                CHECK(out[k] == 0xa5);
            complete += words == n;
        }
    }
    CHECK(complete);
    rv32rec_relax_long = 0;
    rv32rec_relax_marks = 1024;
    env.jrc_ways = 0;
    env.rvc = 0;
}

/* Bounded emission: env addresses moved by the low bits in eb_add (two-instruction
   li), the BIOS check pc, stalls, RVC and the emission mode (0 normal, 1 8-mark
   table, 2 all long forms) */
static uint32_t eb_add, eb_bios;
static unsigned eb_stalls, eb_rvc, eb_mode;
static uint32_t eb_seed = 0x2545f491;
/* Rooms where a retried emission kept fewer words */
static unsigned eb_short;

static uint32_t eb_rand(void)
{
    eb_seed ^= eb_seed << 13;
    eb_seed ^= eb_seed >> 17;
    eb_seed ^= eb_seed << 5;
    return eb_seed;
}

static void eb_env(const struct rv32rec_env *base)
{
    static uint8_t cycles[64];

    for (unsigned k = 0; k < 64; k++)
        cycles[k] = k % 3 ? 2 + k * 7 % 40 : 0;
    env = *base;
    env.dirty += eb_add;
    for (unsigned k = 0; k < 5; k++)
        env.load[k] += eb_add;
    for (unsigned k = 0; k < 3; k++)
        env.store[k] += eb_add;
    for (unsigned k = 0; k < 4; k++)
        env.cop2[k] += eb_add;
    env.stall_add += eb_add;
    env.cop2_mem[0] += eb_add;
    env.cop2_mem[1] += eb_add;
    env.store_partial[0] += eb_add;
    env.store_partial[1] += eb_add;
    env.page_code += eb_add;
    env.ram += eb_add;
    env.budget += eb_add;
    env.fault += eb_add;
    env.pend += eb_add;
    env.blocks += eb_add;
    env.stall = 0x40000600 + eb_add;
    env.stall_cmd = 0x40000610 + eb_add;
    for (unsigned k = 0; k < 2; k++) {
        env.stall_at[k] = 0x40000620 + 16 * k + eb_add;
        env.stall_cmd_at[k] = 0x40000640 + 16 * k + eb_add;
    }
    env.gte_cycles = cycles;
    env.bios_check = eb_bios;
    env.stalls = eb_stalls;
    env.rvc = eb_rvc;
    rv32rec_relax_long = eb_mode == 2;
    rv32rec_relax_marks = eb_mode == 1 ? 8 : 1024;
}

/* Translates src at every room from 64 to 1024 bytes: nothing is written past
   the room. Returns the rooms that took all words. */
static unsigned eb_case(const struct rv32rec_env *base, const uint32_t *src, unsigned n)
{
    static uint8_t out[1024 + 1024] __attribute__((aligned(16)));
    static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
    unsigned complete = 0;

    eb_env(base);
    for (unsigned room = 64; room <= 1024; room += 4) {
        unsigned words = 0, covered, nexits, retries = rv32rec_emit_drops;
        size_t len;

        memset(out, 0xa5, sizeof(out));
        memset(&meta, 0, sizeof(meta));
        len = rv32rec_translate(out, room, &env, P, src, n, &words, &covered,
            exits, &nexits, NULL);
        CHECK(len <= room);
        for (unsigned k = room; k < sizeof(out); k++)
            CHECK(out[k] == 0xa5);
        CHECK(words <= n);
        complete += len && words == n;
        eb_short += rv32rec_emit_drops > retries && len && words < n;
    }
    return complete;
}

/* A branch, its slot and a short tail after pre words. pre_kind 0: ADDU to
   r8 and up (cached registers), 1: loads (pending). */
static unsigned eb_src(uint32_t *src, unsigned pre, unsigned pre_kind, uint32_t br,
    uint32_t slot)
{
    unsigned n = 0;

    for (unsigned k = 0; k < pre; k++)
        src[n++] = pre_kind ? LW(8 + k, 29) : ADDU(8 + k, 16, 17);
    src[n++] = br;
    src[n++] = slot;
    src[n++] = ADDU(T0, T1, T2);
    src[n++] = JR(31);
    src[n++] = 0;
    return n;
}

/* Emission bounded by the output end, for any env, words and mode:
   - fixed cases: blocks 0x500004a0 and BIOS check 0x800300c0 with JALR and
     SWL; SWL 32767(t1) after 0, 4 and 8 cached registers; BEQ with LWL
     0x800(sp) and JALR with SWL 0x800(sp) after 8 cached registers;
   - each branch kind with each slot kind, RVC off and on, all modes, after 0
     or 8 cached registers, env addresses moved by 0xffc;
   - seeded random cases: env low bits, BIOS pc, stalls, RVC, mode, prefix,
     branch and a memory slot with a random offset and base.
   Emissions past the end are dropped and retried with fewer words. */
static void emit_bound_check(void)
{
    const struct rv32rec_env base = env;
    const uint32_t brs[] = {JR(31), r_op(9, 0, 31, 0x09), BEQ(8, 9, 3), i_op(0x05, 8, 9, 3),
        BEQ(8, 9, (uint16_t)-40), 0x08000000 | (P + 0x400) >> 2, JAL(P + 0x400),
        i_op(0x01, 8, 0, 3)};
    const uint32_t slots[] = {0, ADDU(T0, T1, T2), SW(T0, T1), LW(T0, T1), RTPS,
        SWL(T0, T1, 1), SWR(T0, T1, 1), SWC2(1, T1), LWC2(1, T1), ADD(T0, T1, T2), MFLO(8),
        i_op(0x22, T1, T0, 1)};
    static const uint8_t mops[] = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x28, 0x29,
        0x2a, 0x2b, 0x2e, 0x32, 0x3a};
    const uint32_t jalr = r_op(9, 0, 31, 0x09);
    uint32_t src[24];
    unsigned n, complete = 0, retries = rv32rec_emit_drops;

    eb_stalls = 0;
    eb_rvc = 0;
    eb_mode = 2;
    eb_add = 0;
    eb_bios = 0x800300c0;
    {
        struct rv32rec_env b = base;

        b.blocks = 0x500004a0;
        n = eb_src(src, 0, 0, jalr, SWL(T0, T1, 1));
        complete += eb_case(&b, src, n);
        for (unsigned pre = 0; pre <= 8; pre += 4) {
            n = eb_src(src, pre, 0, jalr, i_op(0x2a, T1, T0, 0x7fff));
            complete += eb_case(&b, src, n);
        }
    }
    eb_add = 0x4a0;
    eb_mode = 0;
    n = eb_src(src, 8, 0, BEQ(8, 9, 3), i_op(0x22, 29, T0, 0x800));
    complete += eb_case(&base, src, n);
    eb_mode = 2;
    n = eb_src(src, 8, 0, jalr, i_op(0x2a, 29, T0, 0x800));
    complete += eb_case(&base, src, n);
    CHECK(rv32rec_emit_drops > retries && eb_short);

    eb_add = 0xffc;
    eb_bios = 0x80030ac0;
    for (unsigned b = 0; b < sizeof(brs) / sizeof(brs[0]); b++)
    for (eb_rvc = 0; eb_rvc < 2; eb_rvc++)
    for (eb_mode = 0; eb_mode < 3; eb_mode++)
    for (unsigned pre = 0; pre <= 8; pre += 8)
    for (unsigned slot = 0; slot < sizeof(slots) / sizeof(slots[0]); slot++) {
        n = eb_src(src, pre, 0, brs[b], slots[slot]);
        complete += eb_case(&base, src, n);
    }

    for (unsigned k = 0; k < 300; k++) {
        unsigned op = mops[eb_rand() % sizeof(mops)], rt = op >= 0x30 ? 1 : T0;
        uint32_t imm = eb_rand() & 0xffff;

        if (op == 0x21 || op == 0x25 || op == 0x29)
            imm &= ~1u;
        eb_add = eb_rand() & 0xffc;
        eb_bios = eb_rand() & 1 ? ~0u : 0x80000000 | (eb_rand() & 0x1ffffc);
        eb_stalls = eb_rand() & 1;
        eb_rvc = eb_rand() & 1;
        eb_mode = eb_rand() % 3;
        n = eb_src(src, eb_rand() % 9, eb_rand() & 1, brs[eb_rand() % 8],
            i_op(op, (const uint8_t[]){T1, 0, 29}[eb_rand() % 3], rt, imm));
        complete += eb_case(&base, src, n);
    }
    CHECK(complete);
    env = base;
    rv32rec_relax_long = 0;
    rv32rec_relax_marks = 1024;
}

static uint32_t slot_word(const uint8_t *p)
{
	uint32_t w;

	memcpy(&w, p, 4);
	return w;
}

static void check_halfword_slots(void)
{
	static const uint32_t targets[] = {0x30000100, 0x2ff00002, 0x30100000, 0x48001000};
	uint8_t bytes[20] __attribute__((aligned(4)));

	for (unsigned half = 0; half < 2; half++)
	for (unsigned k = 0; k < sizeof(targets) / sizeof(*targets); k++) {
		uint8_t *slot = bytes + 4 + 2 * half;
		uint32_t addr = 0x30000000 + 2 * half, w, v, dest;
		int32_t off = targets[k] - addr;

		memset(bytes, 0xa5, sizeof(bytes));
		rv32rec_link(slot, addr, targets[k]);
		w = slot_word(slot);
		if (off >= -(1 << 20) && off < (1 << 20)) {
			v = ((w >> 31) << 20) | ((w >> 12 & 255) << 12)
				| ((w >> 20 & 1) << 11) | ((w >> 21 & 1023) << 1);
			dest = addr + ((int32_t)(v << 11) >> 11);
			CHECK((w & 127) == 0x6f && dest == targets[k]);
		} else {
			dest = (w & 0xfffff000) + ((int32_t)slot_word(slot + 4) >> 20);
			CHECK((w & 127) == 0x37 && dest == targets[k]);
		}
		rv32rec_unlink(slot);
		CHECK(slot_word(slot) == 0x13 && slot_word(slot + 4) == 0x13);
		CHECK(slot[-1] == 0xa5 && slot[8] == 0xa5);
		rv32rec_step_gate(slot, 8, 0);
		CHECK(slot_word(slot) == 0x0100006f);
		rv32rec_step_gate(slot, 8, 1);
		CHECK(slot_word(slot) == 0x13 && slot_word(slot + 4) == 0x13);
		CHECK(slot[-1] == 0xa5 && slot[8] == 0xa5);
	}
}

/* rv32rec_link_rvc(): c.j and c.nop, then a nop, within c.j's reach
   (-2048..2046), else rv32rec_link(); at both halfword offsets. */
static void check_link_rvc(void)
{
	static const int32_t offs[] = {-2050, -2048, 2046, 2048};
	uint8_t bytes[20] __attribute__((aligned(4)));

	for (unsigned half = 0; half < 2; half++)
	for (unsigned k = 0; k < sizeof(offs) / sizeof(*offs); k++) {
		uint8_t *slot = bytes + 4 + 2 * half;
		uint32_t addr = 0x30000000 + 2 * half, target = addr + offs[k], w, v, dest;
		int near = offs[k] >= -2048 && offs[k] < 2048;

		memset(bytes, 0xa5, sizeof(bytes));
		rv32rec_link_rvc(slot, addr, target);
		w = slot_word(slot);
		if (near) {
			CHECK((w & 3) != 3 && w >> 16 == 0x0001);
			w = rv32rec_rvc_expand(w & 0xffff);
		}
		v = ((w >> 31) << 20) | ((w >> 12 & 255) << 12)
			| ((w >> 20 & 1) << 11) | ((w >> 21 & 1023) << 1);
		dest = addr + ((int32_t)(v << 11) >> 11);
		CHECK((w & 0xfff) == 0x06f && dest == target);
		CHECK(near || (slot_word(slot) & 3) == 3);
		CHECK(slot_word(slot + 4) == 0x13);
		CHECK(slot[-1] == 0xa5 && slot[8] == 0xa5);
		rv32rec_unlink(slot);
		CHECK(slot_word(slot) == 0x13 && slot_word(slot + 4) == 0x13);
		CHECK(slot[-1] == 0xa5 && slot[8] == 0xa5);
	}
}

int main(void)
{
	check_halfword_slots();
	check_link_rvc();
	const struct rv32_site *st;
	const struct rv32_leave *l;

	env.dirty = 0x40000100;
	for (unsigned k = 0; k < 5; k++)
		env.load[k] = 0x40000200 + 16 * k;
	for (unsigned k = 0; k < 3; k++)
		env.store[k] = 0x40000300 + 16 * k;
	for (unsigned k = 0; k < 4; k++)
		env.cop2[k] = 0x40000400 + 16 * k;
	env.stall_add = 0x40000500;
	env.gte_handler = gte_handler;
	env.cop2_mem[0] = 0x40000530;
	env.cop2_mem[1] = 0x40000540;
	env.store_partial[0] = 0x40000550;
	env.store_partial[1] = 0x40000560;
	env.page_code = 0x58000000;
	env.ram = 0x60000000;
	env.budget = 0x58001000;
	env.fault = 0x58002000;
	env.pend = 0x58003000;
	env.blocks = 0x50000000;
	env.bios_check = ~0u;
	env.cu2 = 1;
	rv32rec_meta = &meta;

	/* cpu0-clock-c1 Rule B: a back edge with a newer GTE command than its
	   header assumed makes the block go again; the second emission's
	   metadata has no entry left from the first. */
	{
		const uint32_t src[] = { 0x48800000 | T0 << 16, ADDU(T2, T3, T4), RTPS,
			BEQ(T1, T2, 0xfffd), ADDU(T3, T3, T4), ADDU(T2, T2, T4) };

		static const uint8_t cyc[64] = { [0x01] = 15, [0x06] = 8 };

		env.gte_cycles = cyc;
		env.stalls = 1;
		env.step = 0x1c000;
		env.stall = env.stall_cmd = 0x40000510;
		translate("back edge retry", src, 6);
		env.stalls = 0;
		env.step = 0;
		env.stall = env.stall_cmd = 0;
		env.gte_cycles = NULL;
		for (unsigned i = 0; i < meta.nsite; i++)
			for (unsigned j = i + 1; j < meta.nsite; j++)
				CHECK(memcmp(&meta.site[i], &meta.site[j], sizeof(meta.site[i])));
		for (unsigned i = 0; i < meta.nleave; i++)
			for (unsigned j = i + 1; j < meta.nleave; j++)
				CHECK(memcmp(&meta.leave[i], &meta.leave[j], sizeof(meta.leave[i])));
	}

	/* A slow load counts the instructions before it and runs during its
	   own; the address register is cached there. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), LW(T0, T1), ADDU(T3, T3, T4) };

		translate("load", src, 3);
		st = site(RV32_SITE_SLOW, P + 4);
		check_site(st, 1, RV32_PH_DURING, 0);
		CHECK(cached(st, T1));
		l = leave(RET(CUT, 0), RV32_PC_CONST, P + 12);
		CHECK(l->link && l->fixed == RV32_FX_HOST && !l->dload);
		l = &meta.leave[0];
		CHECK(l->pc == RV32_PC_CONST && l->target == P && l->ret == RET(DUE, 1));
		CHECK(l->fixed == RV32_FX_HOST);
	}

	/* A delay slot load: bd is set, and both exits leave it pending. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), BEQ(T1, T2, 0x10), LW(T0, T3) };

		translate("slot load", src, 3);
		st = site(RV32_SITE_SLOW, P + 8);
		check_site(st, 2, RV32_PH_DURING, 1);
		l = leave(RET(BRANCH, 1), RV32_PC_CONST, P + 8 + 0x40);
		CHECK(l->dload == T0 && l->fixed == RV32_FX_HOST);
		l = leave(RET(BRANCH, 1), RV32_PC_CONST, P + 12);
		CHECK(l->dload == T0);
	}

	/* A load at a backedge remains pending when an event is due. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), BEQ(T1, T2, -2), LW(T0, T3) };

		translate("slot load due", src, 3);
		l = leave(RET(DUE, 1), RV32_PC_CONST, P);
		CHECK(l->dload == T0 && l->fixed == RV32_FX_HOST && !l->link);
	}

	/* A HI/LO stall uses the same slow-site cycle and cache contract. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), MFLO(T0) };

		env.stalls = 1;
		translate("hilo slow", src, 2);
		env.stalls = 0;
		st = site(RV32_SITE_SLOW, P + 4);
		check_site(st, 1, RV32_PH_DURING, 0);
		CHECK(cached(st, T2));
	}

	/* Overflow in the delay slot of JAL: the fault is the slot after the
	   link write; the exit has pc at the slot. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), JAL(P + 0x100), ADDI(T0, T1, 1) };

		translate("slot overflow", src, 3);
		st = site(RV32_SITE_TRAP, P + 8);
		check_site(st, 2, RV32_PH_DURING, 1);
		CHECK(cached(st, T1));
		l = leave(RET(OVBD, 0), RV32_PC_CONST, P + 8);
		CHECK(!l->dload && l->fixed == RV32_FX_HOST);
	}

	/* Overflow outside a delay slot */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), ADD(T0, T1, T2) };

		translate("overflow", src, 2);
		st = site(RV32_SITE_TRAP, P + 4);
		check_site(st, 1, RV32_PH_DURING, 0);
		leave(RET(OV, 0), RV32_PC_CONST, P + 4);
	}

	/* GTE commands in the body and in a delay slot run in the helper:
	   no request. */
	{
		const uint32_t src[] = { RTPS, ADDU(T2, T3, T4), BEQ(T1, T2, 0x10), RTPS };

		translate("gte", src, 4);
		for (unsigned i = 0; i < meta.nsite; i++)
			CHECK(meta.site[i].kind != RV32_SITE_EXEC);
		for (unsigned i = 0; i < meta.nleave; i++)
			CHECK(meta.leave[i].ret >> 1 < RV32REC_X_EXEC);
		leave(RET(BRANCH, 1), RV32_PC_CONST, P + 12 + 0x40);
	}

	/* LWC2 and SWC2 take the slow path, SWC2 in a delay slot too: no
	   request; the SWC2 outside the slot exits with pc after it. */
	{
		const uint32_t src[] = { LWC2(1, T0), SWC2(1, T1), BEQ(T1, T2, 0x10), SWC2(2, T3) };

		translate("cop2 mem", src, 4);
		check_site(site(RV32_SITE_SLOW, P), 0, RV32_PH_DURING, 0);
		check_site(site(RV32_SITE_SLOW, P + 4), 1, RV32_PH_DURING, 0);
		check_site(site(RV32_SITE_SLOW, P + 12), 3, RV32_PH_DURING, 1);
		for (unsigned i = 0; i < meta.nsite; i++)
			CHECK(meta.site[i].kind != RV32_SITE_EXEC);
		leave(RET(DIRTY, 0), RV32_PC_CONST, P + 8);
		leave(RET(DIRTY, 1), RV32_PC_BRANCH, P + 12 + 0x40);
	}

	/* SWL and SWR take the slow path, in a delay slot too: no request;
	   the store outside the slot exits with pc after it. */
	{
		const uint32_t src[] = { SWL(T0, T1, 1), SWR(T2, T1, 2), BEQ(T1, T2, 0x10), SWL(T2, T3, 3) };

		translate("swl swr", src, 4);
		check_site(site(RV32_SITE_SLOW, P), 0, RV32_PH_DURING, 0);
		check_site(site(RV32_SITE_SLOW, P + 4), 1, RV32_PH_DURING, 0);
		check_site(site(RV32_SITE_SLOW, P + 12), 3, RV32_PH_DURING, 1);
		for (unsigned i = 0; i < meta.nsite; i++)
			CHECK(meta.site[i].kind != RV32_SITE_EXEC);
		leave(RET(DIRTY, 0), RV32_PC_CONST, P + 4);
		leave(RET(DIRTY, 0), RV32_PC_CONST, P + 8);
		leave(RET(DIRTY, 1), RV32_PC_BRANCH, P + 12 + 0x40);
	}

	/* The first output: the exit of a request at pc, else 0 */
	{
		static uint8_t out[65536] __attribute__((aligned(16)));
		static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
		const uint32_t srcs[][2] = {
			{ MFC0(T0, 12), 0 }, { ADDU(T0, T1, T2), MFC0(T0, 12) },
			{ BEQ(T1, T2, 0x10), MFC0(T0, 12) }, { LW(T0, T1), ADDU(T1, T0, T2) },
		};
		const int want[] = { RET(COP0, 0), 0, RET(SLOT, 0), 0 };
		unsigned words, covered, nexits;
		int first;

		name = "first";
		for (unsigned k = 0; k < 4; k++) {
			first = -1;
			CHECK(rv32rec_translate(out, sizeof(out), &env, P, srcs[k], 2, &words,
				&covered, exits, &nexits, &first));
			CHECK(first == want[k]);
		}
	}

	/* A branch whose delay slot needs the interpreter is not run: the
	   exit asks the dispatcher to run the branch. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), BEQ(T1, T2, 0x10), MFC0(T0, 12) };

		translate("slot request", src, 3);
		st = site(RV32_SITE_EXEC, P + 4);
		check_site(st, 1, RV32_PH_BEFORE, 0);
		request(RET(SLOT, 0), P + 4);
	}

	/* MFLO in a delay slot: the stall routine runs in the slot. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), BEQ(T1, T2, 0x10), MFLO(T0) };

		env.stalls = 1;
		translate("slot mflo", src, 3);
		env.stalls = 0;
		st = site(RV32_SITE_SLOW, P + 8);
		check_site(st, 2, RV32_PH_DURING, 1);
		for (unsigned i = 0; i < meta.nsite; i++)
			CHECK(meta.site[i].kind != RV32_SITE_EXEC);
	}

	/* Instructions that end the block */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), MFC0(T0, 12) };

		translate("cop0", src, 2);
		st = site(RV32_SITE_EXEC, P + 4);
		check_site(st, 1, RV32_PH_BEFORE, 0);
		request(RET(COP0, 0), P + 4);
	}
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), 0xec000001 };

		translate("hle", src, 2);
		request(RET(HLE, 0), P + 4);
		env.precise = 1;
		translate("hle precise", src, 2);
		env.precise = 0;
		request(RET(END, 0), P + 4);
	}
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), 0x0000000c };

		translate("syscall", src, 2);
		request(RET(SYSCALL, 0), P + 4);
		env.precise = 1;
		translate("syscall precise", src, 2);
		env.precise = 0;
		request(RET(END, 0), P + 4);
	}
	/* BREAK runs in exec_one(), not the SYSCALL path. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), 0x0012340d };

		translate("break", src, 2);
		request(RET(END, 0), P + 4);
	}

	/* Loads pending in generated code: a store site keeps the pending
	   load; a request exit publishes the ready and the delayed one. */
	{
		const uint32_t src[] = { LW(T0, T2), SW(T0, T3), ADDU(T4, T0, T0),
			ADDU(T4, T4, T4), ADDU(T4, T4, T4) };

		translate("pending store", src, 5);
		st = site(RV32_SITE_SLOW, P + 4);
		CHECK(st->dload == T0);
		st = site(RV32_SITE_SLOW, P);
		CHECK(st->dload == 0);
	}
	{
		const uint32_t src[] = { LW(T0, T2), LW(T1, T0), 0x0000000c };
		const struct rv32_leave *l;

		translate("pending request", src, 3);
		l = leave(RET(SYSCALL, 0), RV32_PC_CONST, P + 8);
		CHECK(l->dready == T0 && l->dload == T1);
		/* The BEFORE site itself has no load: the exit has them. */
		st = site(RV32_SITE_EXEC, P + 8);
		CHECK(st->phase == RV32_PH_BEFORE && st->dload == 0);
	}

	/* A load that the interpreter runs ends the block; the dispatcher
	   continues after it. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), LW(T0, T1), ADDU(T3, T3, T4) };

		env.precise = 1;
		translate("drain", src, 3);
		env.precise = 0;
		st = site(RV32_SITE_EXEC, P + 4);
		check_site(st, 1, RV32_PH_BEFORE, 0);
		request(RET(EXEC, 0), P + 4);
	}

	/* JR with a load in its delay slot leaves the load pending. */
	{
		const uint32_t src[] = { JR(T1), LW(T0, T2) };

		translate("jr load", src, 2);
		st = site(RV32_SITE_SLOW, P + 4);
		check_site(st, 1, RV32_PH_DURING, 1);
		l = leave(RET(JUMP, 1), RV32_PC_SET, 0);
		CHECK(l->dload == T0 && l->fixed == RV32_FX_HOST);
	}
	{
		const uint32_t src[] = { JR(T1), ADDU(T0, T1, T2) };
		unsigned edges = 0;

		translate("jr", src, 2);
		for (unsigned i = 0; i < meta.nleave; i++) {
			l = &meta.leave[i];
			if (l->ret != RET(JUMP, 1))
				continue;
			CHECK(l->pc == RV32_PC_SET && !l->dload);
			CHECK(l->fixed == RV32_FX_HOST && l->link <= 1);
			edges |= 1u << l->link;
		}
		CHECK(edges == 3); /* dispatcher miss and linked hit */
	}

	/* A delay slot store exits with the pc that the branch chose. */
	{
		const uint32_t src[] = { BEQ(T1, T2, 0x10), SW(T0, T3) };

		translate("slot store", src, 2);
		st = site(RV32_SITE_SLOW, P + 4);
		check_site(st, 1, RV32_PH_DURING, 1);
		l = leave(RET(DIRTY, 1), RV32_PC_BRANCH, 0);
		CHECK(l->target == P + 4 + 0x40 && l->next == P + 8);
	}

	/* A JR delay slot store leaves through the saved dynamic target. */
	{
		const uint32_t src[] = { JR(T1), SW(T0, T3) };

		translate("jr store", src, 2);
		st = site(RV32_SITE_SLOW, P + 4);
		check_site(st, 1, RV32_PH_DURING, 1);
		l = leave(RET(JUMP, 1), RV32_PC_S2, 0);
		CHECK(l->fixed == RV32_FX_HOST && !l->dload && !l->link);
	}

	/* A store outside a delay slot exits with the next pc. */
	{
		const uint32_t src[] = { ADDU(T2, T3, T4), SW(T0, T3), ADDU(T3, T3, T4) };

		translate("store", src, 3);
		st = site(RV32_SITE_SLOW, P + 4);
		check_site(st, 1, RV32_PH_DURING, 0);
		leave(RET(DIRTY, 0), RV32_PC_CONST, P + 8);
	}
	room_check();
	tail_check();
	due_first_check();
	fused_room_check();
	room_choice_check();
	jump_back_check();
	relax_range_check();
	relax_short_check();
	jrc_room_check();
	emit_bound_check();
	emit_form_check();
	step_check();
	step_room_check();
	/* The room bounds hold with every branch in its longest form. */
	rv32rec_relax_long = 1;
	room_check();
	step_room_check();
	rv32rec_relax_long = 0;
	plan_check();
	t1_long_check();
	t1_store_build_check();
	desc_check();
	t1_max_block_check();
	return 0;
}
