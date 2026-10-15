/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* RV32 recompiler. Translates blocks of guest RAM code and runs other
   code with the interpreter. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/include/compiler_features.h"
#include "../core/libpcsxcore/r3000a.h"
#include "../core/libpcsxcore/psxcounters.h"
#include "../core/libpcsxcore/psxmem.h"
#include "../core/libpcsxcore/psxinterpreter.h"
#include "../core/libpcsxcore/new_dynarec/new_dynarec.h"
#include "rv32rec.h"

#if defined(__riscv) && __riscv_xlen == 32
#define HAVE_JIT 1
#else
#define HAVE_JIT 0
#endif

/* State that the core expects from a recompiler build. */
psxRegisters psxRegs;
Rcnt rcnts[4];
struct ndrc_globals ndrc_g;

#define RAM_WORDS	(0x200000 / 4)
/* Blocks stay inside one page, so invalidating a page drops every block
   with code in it. */
#define PAGE_WORDS	1024
#define PAGES		(RAM_WORDS / PAGE_WORDS)
#define CODE_SIZE	(2 * 1024 * 1024)
#define LINKS		16384
#define NO_LINK		0xffffffffu

/* A link slot with a constant guest target, listed under the target page.
   A link whose source block is gone is dropped on the next walk. */
struct link {
	u8 *slot;
	u32 from;		/* source block body address */
	u32 from_word;
	u32 target;
	u32 next;
	u8 check;		/* enters the target at its event check */
	u8 linked;
};

static struct {
	u8 *code, *code_start, *code_ptr, *code_end;
	u32 code_addr;		/* code as seen by generated code */
	rv32rec_enter enter;
	/* RAM word -> block body address, 0 if none; read by generated code */
	u32 *blocks;
	u32 *code_bits;		/* RAM words read by translated blocks */
	u8 page_code[PAGES];
	struct link *links;
	u32 link_head[PAGES];
	u32 link_free, link_used;
	struct rv32rec_env env;
	int enabled, failed;
	u32 full_flushes;	/* flushes because the code cache was full */
	u32 block_count, guest_words, covered_words;	/* since the last flush */
#ifdef RV32REC_STATS
	struct {
		u32 frames, enters, compiles, flushes, pages;
		u32 links, unlinks, link_full, publishes;
		u32 exits, reason[RV32REC_X_COUNT];
		s64 publish_us;
	} stats;
#endif
} rec;

#ifdef RV32REC_STATS
#define STAT(name, n)	(rec.stats.name += (n))
#else
#define STAT(name, n)	((void)0)
#endif

/* Set by invalidation; generated code exits after a store when set. */
static u8 rec_dirty;

/* Saves no block list. On load, skips the optional block list that ARM
   recompiler builds write, so the following sections stay aligned. */
void ndrc_freeze(void *f, int mode)
{
	char header[8];
	int32_t size;
	int bytes;

	if (mode != 0)
		return;
	bytes = SaveFuncs.read(f, header, sizeof(header));
	if (bytes != sizeof(header) || memcmp(header, "ariblks", sizeof(header))) {
		if (bytes > 0)
			SaveFuncs.seek(f, -bytes, SEEK_CUR);
		return;
	}
	if (SaveFuncs.read(f, &size, sizeof(size)) == sizeof(size) && size > 0)
		SaveFuncs.seek(f, size, SEEK_CUR);
}

/* Returns nonzero and the RAM word index for a cached or uncached RAM
   address, including mirrors. */
static int ram_word(u32 addr, u32 *word)
{
	switch (addr >> 29) {
	case 0: case 4: case 5:
		break;
	default:
		return 0;
	}
	addr &= 0x1fffffff;
	if (addr >= 0x800000)
		return 0;
	*word = (addr & 0x1fffff) >> 2;
	return 1;
}

static u32 block_pc(const u8 *body)
{
	return *(const u32 *)(body - RV32REC_BODY);
}

static u32 code_addr(const u8 *p)
{
	return rec.code_addr + (u32)(p - rec.code);
}

/* Returns the block for guest pc, or NULL. */
static u8 *find_block(u32 pc)
{
	u32 word;
	u8 *body;

	if ((pc & 3) || !ram_word(pc, &word) || !rec.blocks[word])
		return NULL;
	body = rec.code + (rec.blocks[word] - rec.code_addr);
	return block_pc(body) == pc ? body : NULL;
}

static void publish_slot(u8 *slot)
{
#ifdef RV32REC_STATS
	s64 t = rv32rec_now_us();
#endif
	/* The dispatcher drops all code after a failure. */
	if (!rv32rec_exec_publish(slot, RV32REC_SLOT))
		rec.failed = 1;
	STAT(publishes, 1);
	STAT(publish_us, rv32rec_now_us() - t);
}

static void link_set(struct link *l, u8 *body)
{
	u8 *dest = l->check ? body - (RV32REC_BODY - RV32REC_CHECK) : body;

	rv32rec_link(l->slot, code_addr(l->slot), code_addr(dest));
	publish_slot(l->slot);
	l->linked = 1;
	STAT(links, 1);
}

static void link_clear(struct link *l)
{
	rv32rec_unlink(l->slot);
	publish_slot(l->slot);
	l->linked = 0;
	STAT(unlinks, 1);
}

/* Walks the links into a page and drops those from dead blocks. Links
   pending for pc are set to body; with body NULL, all are cleared. */
static void walk_links(u32 page, u32 pc, u8 *body)
{
	u32 *next = &rec.link_head[page], i;
	struct link *l;

	while ((i = *next) != NO_LINK) {
		l = &rec.links[i];
		if (rec.blocks[l->from_word] != l->from) {
			*next = l->next;
			l->next = rec.link_free;
			rec.link_free = i;
			continue;
		}
		if (!body) {
			if (l->linked)
				link_clear(l);
		} else if (!l->linked && l->target == pc)
			link_set(l, body);
		next = &l->next;
	}
}

/* Clears the links to a block that another block at the same RAM word
   replaces. Its own links are then dropped as dead. */
static void unlink_block(u32 page, u32 pc)
{
	u32 i;

	for (i = rec.link_head[page]; i != NO_LINK; i = rec.links[i].next)
		if (rec.links[i].linked && rec.links[i].target == pc)
			link_clear(&rec.links[i]);
}

static void add_link(u8 *slot, u32 from, u32 from_word, u32 target, int check)
{
	struct link *l;
	u32 word, i;
	u8 *body;

	if ((target & 3) || !ram_word(target, &word))
		return;
	if (rec.link_free != NO_LINK) {
		i = rec.link_free;
		rec.link_free = rec.links[i].next;
	} else if (rec.link_used < LINKS)
		i = rec.link_used++;
	else {
		STAT(link_full, 1);
		return;
	}
	l = &rec.links[i];
	l->slot = slot;
	l->from = from;
	l->from_word = from_word;
	l->target = target;
	l->check = check;
	l->linked = 0;
	l->next = rec.link_head[word / PAGE_WORDS];
	rec.link_head[word / PAGE_WORDS] = i;
	body = find_block(target);
	if (body)
		link_set(l, body);
}

static void flush_all(void)
{
	if (!rec.enabled)
		return;
	rec.code_ptr = rec.code_start;
	memset(rec.blocks, 0, RAM_WORDS * sizeof(*rec.blocks));
	memset(rec.code_bits, 0, RAM_WORDS / 8);
	memset(rec.page_code, 0, sizeof(rec.page_code));
	memset(rec.link_head, 0xff, sizeof(rec.link_head));
	rec.link_free = NO_LINK;
	rec.link_used = 0;
	rec.block_count = rec.guest_words = rec.covered_words = 0;
	rec_dirty = 1;
	/* Linked code may still be running; its next branch exits. */
	psxRegs.next_interupt = psxRegs.cycle;
	STAT(flushes, 1);
}

static void invalidate_page(u32 page)
{
	memset(&rec.blocks[page * PAGE_WORDS], 0, PAGE_WORDS * sizeof(*rec.blocks));
	memset(&rec.code_bits[page * PAGE_WORDS / 32], 0, PAGE_WORDS / 8);
	rec.page_code[page] = 0;
	walk_links(page, 0, NULL);
	rec_dirty = 1;
	STAT(pages, 1);
}

/* Schedules an IRQ/Cause check at the next branch when needed. */
static void irq_check(psxRegisters *regs)
{
	int pending;

	pending = !!(psxHu32_(regs, 0x1070) & psxHu32_(regs, 0x1074));
	if ((pending && (regs->CP0.n.SR & 0x401) == 0x401)
	    || pending != !!(regs->CP0.n.Cause & 0x400)
	    /* The dispatcher drops code built for the old HLE vsync check. */
	    || regs->biosBranchCheck != rec.env.bios_check)
		regs->next_interupt = regs->cycle;
}

/* Instructions until an event is due, at least 0. */
static s32 budget(const psxRegisters *regs)
{
	s32 d = regs->next_interupt - regs->cycle;
	u32 step = regs->subCycleStep;
	u64 need;

	if (d <= 0)
		return 0;
	/* The smallest n with subCycle + n * step >= d << 16 */
	need = ((u64)d << 16) - regs->subCycle;
	if (need < 0x80000000u)
		return ((u32)need + step - 1) / step;
	need = (need + step - 1) / step;
	return need < 0x7fffffff ? (s32)need : 0x7fffffff;
}

/* Set by memory helpers for generated code. */
static s32 rec_budget;

/* Adds n instructions to the cycle count, as addCycle() does; negative n
   removes them again. */
static void add_insns(psxRegisters *regs, s32 n)
{
	s64 t = regs->subCycle + (s64)n * regs->subCycleStep;

	regs->cycle += (u32)(t >> 16);
	regs->subCycle = t & 0xffff;
}

/* Runs fallback instructions after adding n pending ones. */
static s32 exec_one(psxRegisters *regs, u32 n)
{
	add_insns(regs, n);
	execI(regs);
	irq_check(regs);
	rec_budget = budget(regs);
	return rec_budget;
}

/* Memory access for generated code, as in the interpreter without
   precise exceptions. Only I/O can raise an interrupt. */
static int is_ram(u32 addr)
{
	return (addr & 0x1fffffff) < 0x800000;
}

/* Generated code calls these with the n instructions it has not added
   yet, so I/O sees the cycle of the access. */
static void mem_done(psxRegisters *regs, u32 addr, u32 n, u32 cycle, u32 next)
{
	if (!is_ram(addr))
		irq_check(regs);
	add_insns(regs, -(s32)n);
	if (regs->cycle != cycle || regs->next_interupt != next)
		rec_budget = budget(regs);
}

#define LOAD_HELPER(name, expr) \
static u32 name(psxRegisters *regs, u32 addr, u32 n) \
{ \
	u32 cycle = regs->cycle, next = regs->next_interupt, v; \
 \
	add_insns(regs, n); \
	v = expr; \
	mem_done(regs, addr, n, cycle, next); \
	return v; \
}

LOAD_HELPER(load_lb, (s8)psxMemRead8(regs, addr))
LOAD_HELPER(load_lbu, psxMemRead8(regs, addr))
LOAD_HELPER(load_lh, (s16)psxMemRead16(regs, addr & ~1))
LOAD_HELPER(load_lhu, psxMemRead16(regs, addr & ~1))
LOAD_HELPER(load_lw, psxMemRead32(regs, addr & ~3))

/* Stores return nonzero when the block must exit. */
#define STORE_HELPER(name, write) \
static int name(psxRegisters *regs, u32 addr, u32 value, u32 n) \
{ \
	u32 cycle = regs->cycle, next = regs->next_interupt; \
 \
	add_insns(regs, n); \
	write(regs, addr, value); \
	mem_done(regs, addr, n, cycle, next); \
	return rec_dirty | regs->stop; \
}

STORE_HELPER(store_sb, psxMemWrite8)
STORE_HELPER(store_sh, psxMemWrite16)
STORE_HELPER(store_sw, psxMemWrite32)

/* Generated code skips psxBranchTest() until an event is due. */
static int test_due(const psxRegisters *regs)
{
	return (s32)(regs->cycle - regs->next_interupt) >= 0
		|| regs->pc == regs->biosBranchCheck;
}

/* Runs the branch test, then sets next_interupt to the first pending
   event, or to now if one is already due. */
static void branch_test(psxRegisters *regs)
{
	s32 min = PSXCLK, dif;
	u32 irqs, i;

	psxBranchTest(regs);
	for (i = 0, irqs = regs->interrupt; irqs; i++, irqs >>= 1) {
		if (!(irqs & 1))
			continue;
		dif = regs->event_cycles[i] - regs->cycle;
		if (dif < min)
			min = dif > 0 ? dif : 0;
	}
	regs->next_interupt = regs->cycle + min;
}

static void run_block(psxRegisters *regs, u8 *body)
{
	u64 r;
	int ret;

	rec_dirty = 0;
	rec_budget = budget(regs);
	r = rec.enter(regs, body, rec_budget);
	ret = (int)r;
	add_insns(regs, r >> 32);
	STAT(enters, 1);
	STAT(reason[ret >> 1], 1);
	if ((ret & 1) && test_due(regs))
		branch_test(regs);
	if (ret >> 1 == RV32REC_X_EXC)
		exec_one(regs, 0);
	/* As after JR in the interpreter. */
	if (ret >> 1 == RV32REC_X_JUMP && regs->biosFuncsHooked
	    && (regs->pc & 0x1fffff) <= 0xc0)
		psxBiosJumpTest(regs);
}

static void interpret_block(psxRegisters *regs)
{
	regs->branchSeen = 0;
	do
		execI(regs);
	while (!regs->branchSeen && !regs->stop);
}

static u8 *compile(u32 pc, u32 word)
{
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	u32 count = PAGE_WORDS - (word & (PAGE_WORDS - 1));
	unsigned words, covered, nexits, e;
	u8 *out, *body;
	size_t n;
	u32 w;

	if (rec.code_end - rec.code_ptr < 4 * RV32REC_INSN_ROOM) {
		SysPrintf("RV32 recompiler: code cache full, flushing\n");
		flush_all();
		rec.full_flushes++;
	}
	if (count > RV32REC_BLOCK_INSNS)
		count = RV32REC_BLOCK_INSNS;
	out = rec.code_ptr;
	n = rv32rec_translate(out, rec.code_end - out, &rec.env, pc,
		(u32 *)psxRegs.ptrs.psxM + word, count, &words, &covered, exits, &nexits);
	if (!n) {
		SysPrintf("RV32 recompiler: block %08x out of branch range\n", pc);
		return NULL;
	}
	if (!rv32rec_exec_publish(out, n)) {
		SysPrintf("RV32 recompiler: code publication failed\n");
		return NULL;
	}
	/* The next block head stays 4-byte aligned. */
	rec.code_ptr = out + ((n + 3) & ~(size_t)3);
	body = out + RV32REC_BODY;

	for (w = word; w < word + covered; w++)
		rec.code_bits[w / 32] |= 1u << (w % 32);
	rec.page_code[word / PAGE_WORDS] = 1;
	/* A mirror address of the same code */
	if (rec.blocks[word])
		unlink_block(word / PAGE_WORDS,
			block_pc(rec.code + (rec.blocks[word] - rec.code_addr)));
	rec.blocks[word] = code_addr(body);
	for (e = 0; e < nexits; e++)
		add_link(out + exits[e].slot, rec.blocks[word], word,
			exits[e].target, exits[e].check);
	walk_links(word / PAGE_WORDS, pc, body);
	rec.block_count++;
	rec.guest_words += words;
	rec.covered_words += covered;
	STAT(compiles, 1);
	STAT(exits, nexits);
	return body;
}

static void tables_free(void)
{
	free(rec.blocks);
	free(rec.code_bits);
	free(rec.links);
	rec.blocks = NULL;
	rec.code_bits = NULL;
	rec.links = NULL;
}

/* Sets up the code buffer at code, seen at addr by generated code. Host
   tests also call it without RV32 code generation support. */
static attr_unused int code_setup(u8 *code, u32 addr, size_t size)
{
	size_t n;

	rec.blocks = calloc(RAM_WORDS, sizeof(*rec.blocks));
	rec.code_bits = calloc(RAM_WORDS / 32, sizeof(*rec.code_bits));
	rec.links = malloc(LINKS * sizeof(*rec.links));
	if (!rec.blocks || !rec.code_bits || !rec.links) {
		tables_free();
		return 0;
	}
	rec.code = code;
	rec.code_addr = addr;
	rec.code_end = code + size;
	n = rv32rec_stub(code);
	rec.code_start = rec.code_ptr = code + ((n + 3) & ~(size_t)3);
	rec.env.bios_check = psxRegs.biosBranchCheck;
	rec.env.page_code = (uintptr_t)rec.page_code;
	rec.env.blocks = (uintptr_t)rec.blocks;
	return rv32rec_exec_publish(code, n);
}

#if HAVE_JIT

/* Runs a short program, then a changed one, from the code buffer. */
static int exec_test(void)
{
	static const u32 values[2] = { 0x123, 0x456 };
	u32 *code = (u32 *)rec.code;
	int i;

	/* Before the shared entry is written. */
	for (i = 0; i < 2; i++) {
		code[0] = values[i] << 20 | 0x513;	/* addi a0, zero, value */
		code[1] = 0x00008067;			/* ret */
		if (!rv32rec_exec_publish(rec.code, 8))
			return 0;
		if (((u32 (*)(void))rec.code)() != values[i])
			return 0;
	}
	return 1;
}

static u32 test_code[32];
static u32 test_base;

static u32 test_fetch(psxRegisters *regs, const uintptr_t *lut, u32 pc)
{
	return test_code[(pc - test_base) / 4];
}

static u32 test_rand(u32 *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 17;
	*s ^= *s << 5;
	return *s;
}

static u32 test_insn(u32 *s)
{
	static const u8 special[] = {
		0x00, 0x02, 0x03, 0x04, 0x06, 0x07, 0x21, 0x23, 0x24, 0x25,
		0x26, 0x27, 0x2a, 0x2b,
		0x10, 0x11, 0x12, 0x13, 0x18, 0x19, 0x1a, 0x1b,	/* interpreter */
	};
	u32 r = test_rand(s);
	/* Mostly low registers, so instructions depend on each other. */
	u32 rs = r & 8 ? r >> 8 & 31 : r >> 8 & 7;
	u32 rt = r & 16 ? r >> 13 & 31 : r >> 13 & 7;
	u32 rd = r >> 18 & 7;
	u32 imm = r & 32 ? test_rand(s) & 0xffff : (test_rand(s) & 0xfff) - 0x800;

	if (r & 1)
		return rs << 21 | rt << 16 | rd << 11 | (test_rand(s) & 31) << 6
			| special[test_rand(s) % sizeof(special)];
	return (9 + test_rand(s) % 7) << 26 | rs << 21 | rt << 16 | (imm & 0xffff);
}

/* Returns a forward branch at index i to an index in [i + 2, 32]. */
static u32 test_branch(u32 *s, unsigned i)
{
	static const u8 regimm[] = { 0x00, 0x01, 0x10, 0x11 };
	u32 r = test_rand(s), rs = r >> 8 & 7, rt = r >> 13 & 7;
	u32 to = i + 2 + test_rand(s) % (31 - i);
	u32 off = (to - i - 1) & 0xffff;

	switch (r % 4) {
	case 0:
		return (2 + (r >> 4 & 1)) << 26	/* J, JAL */
			| ((test_base + 4 * to) >> 2 & 0x3ffffff);
	case 1:
		return 1 << 26 | rs << 21 | regimm[r >> 16 & 3] << 16 | off;
	}
	return (4 + (r >> 20 & 3)) << 26 | rs << 21 | rt << 16 | off;
}

/* Compares translated code with the interpreter on random programs. */
static int self_test(void)
{
	static psxRegisters a, b;
	u32 *code = test_code, s = 0x2468ace1;
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	u32 end = 0x80010000 + 32 * 4;
	u8 *out;
	unsigned words, covered, nexits, n;
	int t, i, slot;

	test_base = 0x80010000;
	for (t = 0; t < 64; t++) {
		for (i = 0, slot = 0; i < 32; i++) {
			if (!slot && i <= 30 && !(test_rand(&s) & 7)) {
				code[i] = test_branch(&s, i);
				slot = 1;
			} else {
				code[i] = test_insn(&s);
				slot = 0;
			}
		}
		b = psxRegs;
		for (i = 1; i < 34; i++)
			b.GPR.r[i] = test_rand(&s) >> (test_rand(&s) & 31);
		b.GPR.r[0] = 0;
		b.pc = test_base;
		b.cycle = test_rand(&s);
		b.subCycle = test_rand(&s) & 0xffff;
		b.subCycleStep = 0x10000 + test_rand(&s) % 0x30000;
		if (!(t & 3))
			b.subCycleStep &= ~0xffff;
		b.muldivBusyCycle = b.cycle;
		b.dloadReg[0] = b.dloadReg[1] = 0;
		b.ptrs.intFetch = test_fetch;
		/* Branch tests find no event or interrupt. */
		b.CP0.n.SR = 0;
		b.interrupt = 0;
		b.psxNextsCounter = b.cycle;
		b.psxNextCounter = 0x40000000;
		b.next_interupt = b.cycle + 0x40000000;
		b.biosBranchCheck = ~0;
		a = b;

		/* Fallback branches leave the block. */
		for (n = 0; a.pc != end; n++) {
			if (n == 32 || a.pc - test_base >= 32 * 4)
				break;
			/* Exits stay unlinked. */
			out = rec.code_start;
			i = (a.pc - test_base) / 4;
			rv32rec_translate(out, RV32REC_INSN_ROOM * 32, &rec.env, a.pc,
				code + i, 32 - i, &words, &covered, exits, &nexits);
			if (!rv32rec_exec_publish(out, RV32REC_INSN_ROOM * 32))
				return 0;
			add_insns(&a, rec.enter(&a, out + RV32REC_BODY, budget(&a)) >> 32);
		}
		while (b.pc != end)
			execI(&b);

		if (memcmp(&a.GPR, &b.GPR, sizeof(a.GPR)) || a.pc != b.pc
		    || a.cycle != b.cycle || a.subCycle != b.subCycle) {
			SysPrintf("RV32 recompiler: self-test %d failed\n", t);
			for (i = 0; i < 34; i++)
				if (a.GPR.r[i] != b.GPR.r[i])
					SysPrintf("  r%d %08x != %08x\n", i, a.GPR.r[i], b.GPR.r[i]);
			SysPrintf("  pc %08x/%08x cycle %08x/%08x sub %04x/%04x\n",
				a.pc, b.pc, a.cycle, b.cycle, a.subCycle, b.subCycle);
			for (i = 0; i < 32; i++)
				SysPrintf("  %08x\n", code[i]);
			return 0;
		}
	}
	return 1;
}

static void jit_free(void)
{
	if (rec.code)
		rv32rec_exec_free(rec.code);
	tables_free();
	memset(&rec, 0, sizeof(rec));
}

static void jit_init(void)
{
	rec.code = rv32rec_exec_alloc(CODE_SIZE);
	if (!rec.code) {
		SysPrintf("RV32 recompiler: out of memory, using the interpreter\n");
		return;
	}
	if (!exec_test()) {
		SysPrintf("RV32 recompiler: self-test failed, using the interpreter\n");
		jit_free();
		return;
	}
	if (!code_setup(rec.code, (u32)(uintptr_t)rec.code, CODE_SIZE)) {
		SysPrintf("RV32 recompiler: out of memory, using the interpreter\n");
		jit_free();
		return;
	}
	rec.enter = (rv32rec_enter)rec.code;
	if (!self_test()) {
		SysPrintf("RV32 recompiler: self-test failed, using the interpreter\n");
		jit_free();
		return;
	}
	rec.enabled = 1;
	flush_all();
	SysPrintf("RV32 recompiler: %d KiB code cache\n", CODE_SIZE / 1024);
}

#else

static void jit_init(void)
{
	SysPrintf("RV32 recompiler: not an RV32 host, using the interpreter\n");
}

static void jit_free(void)
{
	tables_free();
	memset(&rec, 0, sizeof(rec));
}

#endif

void rv32rec_code_usage(uint32_t *used, uint32_t *size, uint32_t *flushes)
{
	*used = rec.enabled ? rec.code_ptr - rec.code_start : 0;
	*size = rec.enabled ? rec.code_end - rec.code_start : 0;
	*flushes = rec.full_flushes;
}

static void env_setup(void)
{
	rec.env.exec_one = (uintptr_t)exec_one;
	rec.env.dirty = (uintptr_t)&rec_dirty;
	rec.env.load[0] = (uintptr_t)load_lb;
	rec.env.load[1] = (uintptr_t)load_lbu;
	rec.env.load[2] = (uintptr_t)load_lh;
	rec.env.load[3] = (uintptr_t)load_lhu;
	rec.env.load[4] = (uintptr_t)load_lw;
	rec.env.store[0] = (uintptr_t)store_sb;
	rec.env.store[1] = (uintptr_t)store_sh;
	rec.env.store[2] = (uintptr_t)store_sw;
	rec.env.budget = (uintptr_t)&rec_budget;
	rec.env.precise = Config.PreciseExceptions;
}

static int rec_init(void)
{
	int ret = psxInt.Init();

	jit_free();
	env_setup();
	if (ret == 0)
		jit_init();
	return ret;
}

static void rec_reset(void)
{
	flush_all();
	psxInt.Reset();
}

#ifdef RV32REC_STATS
static void stats_frame(void)
{
	if (++rec.stats.frames < 128)
		return;
#ifndef RV32REC_STATS_QUIET
	SysPrintf("RV32 recompiler: %u frames: %u enters, %u compiles, %u exits, "
		"%u links, %u unlinks, %u full, %u publishes %lld us, %u pages, "
		"%u flushes, code %u KiB, %u blocks, %u guest words, %u covered words, "
		"%u link entries\n",
		rec.stats.frames, rec.stats.enters, rec.stats.compiles,
		rec.stats.exits, rec.stats.links, rec.stats.unlinks,
		rec.stats.link_full, rec.stats.publishes,
		(long long)rec.stats.publish_us, rec.stats.pages,
		rec.stats.flushes, (u32)(rec.code_ptr - rec.code_start) / 1024,
		rec.block_count, rec.guest_words, rec.covered_words, rec.link_used);
	SysPrintf("RV32 recompiler: exits branch %u due %u cut %u jr %u jalr %u "
		"jump %u jumpl %u slot %u syscall %u cop0 %u end %u pc %u stop %u "
		"dirty %u exc %u\n",
		rec.stats.reason[RV32REC_X_BRANCH], rec.stats.reason[RV32REC_X_DUE],
		rec.stats.reason[RV32REC_X_CUT], rec.stats.reason[RV32REC_X_JR],
		rec.stats.reason[RV32REC_X_JALR], rec.stats.reason[RV32REC_X_JUMP],
		rec.stats.reason[RV32REC_X_JUMPL], rec.stats.reason[RV32REC_X_SLOT],
		rec.stats.reason[RV32REC_X_SYSCALL], rec.stats.reason[RV32REC_X_COP0],
		rec.stats.reason[RV32REC_X_END], rec.stats.reason[RV32REC_X_PC],
		rec.stats.reason[RV32REC_X_STOP], rec.stats.reason[RV32REC_X_DIRTY],
		rec.stats.reason[RV32REC_X_EXC]);
#endif
	memset(&rec.stats, 0, sizeof(rec.stats));
}
#endif

static void rec_execute(psxRegisters *regs)
{
	u8 *code;
	u32 word;

	if (!rec.enabled) {
		psxInt.Execute(regs);
		return;
	}
	while (!regs->stop) {
		if (rec.failed) {
			SysPrintf("RV32 recompiler: code publication failed\n");
			flush_all();
			rec.enabled = 0;
			psxInt.Execute(regs);
			return;
		}
		if (regs->biosBranchCheck != rec.env.bios_check) {
			rec.env.bios_check = regs->biosBranchCheck;
			flush_all();
		}
		/* Translated code starts without a pending load. */
		if (regs->dloadReg[0] | regs->dloadReg[1]) {
			exec_one(regs, 0);
			continue;
		}
		if ((regs->pc & 3) || !ram_word(regs->pc, &word)) {
			interpret_block(regs);
			continue;
		}
		code = find_block(regs->pc);
		if (!code)
			code = compile(regs->pc, word);
		if (!code) {
			interpret_block(regs);
			continue;
		}
		run_block(regs, code);
	}
#ifdef RV32REC_STATS
	stats_frame();
#endif
}

static void rec_execute_block(psxRegisters *regs, enum blockExecCaller caller)
{
	psxInt.ExecuteBlock(regs, caller);
}

/* Drops blocks in the bytes [addr, addr + size * 4). The range wraps at
   the RAM mirror boundary. */
static void rec_clear(u32 addr, u32 size)
{
	u32 word, n, page, w, left;

	if (!rec.enabled || !size || !ram_word(addr, &word))
		return;
	if (size > RAM_WORDS)
		size = RAM_WORDS;
	n = ((addr & 3) + size * 4 + 3) / 4;
	if (n > RAM_WORDS)
		n = RAM_WORDS;
	while (n) {
		page = word / PAGE_WORDS;
		left = PAGE_WORDS - word % PAGE_WORDS;
		if (left > n)
			left = n;
		if (rec.page_code[page]) {
			for (w = word; w < word + left; w++) {
				if (rec.code_bits[w / 32] & (1u << (w % 32))) {
					invalidate_page(page);
					break;
				}
			}
		}
		n -= left;
		word = (word + left) % RAM_WORDS;
	}
}

static void rec_notify(enum R3000Anote note, void *data)
{
	switch (note) {
	case R3000ACPU_NOTIFY_AFTER_LOAD:
		/* HLE calls pass data around their nested execution. */
		if (data == NULL)
			flush_all();
		/* Events may have changed; test at the next branch. */
		psxRegs.next_interupt = psxRegs.cycle;
		break;
	case R3000ACPU_NOTIFY_AFTER_LOAD_STATE:
		flush_all();
		psxRegs.next_interupt = psxRegs.cycle;
		break;
	default:
		break;
	}
	psxInt.Notify(note, data);
}

static void rec_apply_config(void)
{
	/* Generated code reads subCycleStep, so only the memory path
	   choice drops blocks. */
	if (rec.env.precise != Config.PreciseExceptions) {
		flush_all();
		rec.env.precise = Config.PreciseExceptions;
	}
	psxInt.ApplyConfig();
}

static void rec_shutdown(void)
{
	jit_free();
	psxInt.Shutdown();
}

R3000Acpu psxRec = {
	rec_init,
	rec_reset,
	rec_execute,
	rec_execute_block,
	rec_clear,
	rec_notify,
	rec_apply_config,
	rec_shutdown
};
