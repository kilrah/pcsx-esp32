/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Checks the site and exit metadata of translated blocks. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rv32rec.h"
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
	CHECK(st->dirty == 0);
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
   hold no code offsets). A short block is translated once. */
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
	la = rv32rec_translate(a, sizeof(a), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, ea, &na, NULL);
	CHECK(la && rv32rec_relax_passes > passes && rv32rec_relax_passes - passes <= 2);
	ma = meta;
	memset(&meta, 0, sizeof(meta));
	rv32rec_relax_long = 1;
	lb = rv32rec_translate(b, sizeof(b), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, eb, &nb, NULL);
	rv32rec_relax_long = 0;
	CHECK(lb > la && na == nb);
	CHECK(ma.nsite == meta.nsite && ma.nleave == meta.nleave);
	CHECK(!memcmp(ma.site, meta.site, meta.nsite * sizeof(*meta.site)));
	CHECK(!memcmp(ma.leave, meta.leave, meta.nleave * sizeof(*meta.leave)));
	passes = rv32rec_relax_passes;
	translate("tail near", src, 8);
	CHECK(rv32rec_relax_passes == passes && rv32rec_relax_final == final);

	/* Branches without marks out of range: the second emission is the
	   final one, the same as every branch long from the start. */
	name = "tail no marks";
	rv32rec_relax_marks = 8;
	passes = rv32rec_relax_passes;
	memset(&meta, 0, sizeof(meta));
	la = rv32rec_translate(a, sizeof(a), &env, P, src, RV32REC_BLOCK_INSNS, &words,
		&covered, ea, &na, NULL);
	rv32rec_relax_marks = 1024;
	CHECK(la == lb && !memcmp(a, b, la) && na == nb);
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

/* With compression, the tail's jumps back to 40 loads are farther than
   c.j reaches; they are jal from the first emission, so the block is
   emitted once. */
static void jump_back_check(void)
{
	static uint8_t a[65536] __attribute__((aligned(16)));
	static struct rv32rec_exit ea[RV32REC_MAX_EXITS];
	uint32_t src[40];
	unsigned words, covered, na, passes = rv32rec_relax_passes;
	size_t la;

	for (unsigned i = 0; i < 40; i++)
		src[i] = LW(T0 + i % 5, T0 + (i + 2) % 5);
	name = "jump back";
	env.rvc = 1;
	memset(&meta, 0, sizeof(meta));
	la = rv32rec_translate(a, sizeof(a), &env, P, src, 40, &words, &covered, ea, &na, NULL);
	env.rvc = 0;
	CHECK(la > 2048 && words > 32 && rv32rec_relax_passes == passes);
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

int main(void)
{
	const struct rv32_site *st;
	const struct rv32_leave *l;

	env.dirty = 0x40000100;
	for (unsigned k = 0; k < 5; k++)
		env.load[k] = 0x40000200 + 16 * k;
	for (unsigned k = 0; k < 3; k++)
		env.store[k] = 0x40000300 + 16 * k;
	for (unsigned k = 0; k < 4; k++)
		env.cop2[k] = 0x40000400 + 16 * k;
	env.hilo[0] = 0x40000500;
	env.hilo[1] = 0x40000510;
	env.gte = 0x40000520;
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

	/* MFLO in a delay slot: the stall helper runs in the slot. */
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
	room_choice_check();
	jump_back_check();
	relax_range_check();
	step_check();
	step_room_check();
	/* The room bounds hold with every branch in its longest form. */
	rv32rec_relax_long = 1;
	room_check();
	step_room_check();
	rv32rec_relax_long = 0;
	plan_check();
	return 0;
}
