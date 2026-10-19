/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* RV32 recompiler. Translates blocks of guest RAM code and runs other
   code with the interpreter. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/include/compiler_features.h"
#include "../core/libpcsxcore/r3000a.h"
#include "../core/libpcsxcore/psxcounters.h"
#include "../core/libpcsxcore/gte.h"
#include "../core/libpcsxcore/psxmem.h"
#include "../core/libpcsxcore/psxinterpreter.h"
#include "../core/libpcsxcore/psxhle.h"
#include "../core/libpcsxcore/psxevents.h"
#include "../core/libpcsxcore/new_dynarec/new_dynarec.h"
#include "rv32rec.h"
#include "rv32rec_decode.h"

_Static_assert(RV32_HLE_COUNT == hleop_count_, "HLE op count");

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
#ifndef RV32REC_CODE_KB
#define RV32REC_CODE_KB	2048
#endif
#define CODE_SIZE	(RV32REC_CODE_KB * 1024)
/* 8 link slots per KiB of code */
#define LINKS		(RV32REC_CODE_KB * 8)
#define NO_LINK		0xffffffffu
/* Step blocks for pcs entered with pending loads, direct-mapped by pc */
#define STEPS		256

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

/* A step block, for a pc entered with pending loads */
struct step {
	u32 pc;
	u8 *body;	/* NULL: pc needs the interpreter */
	u8 valid;
	u8 recent;	/* used after the other entry of its set */
};

static struct {
	u8 *code, *code_start, *code_ptr, *code_end;
	u32 code_addr;		/* code as seen by generated code */
	rv32rec_enter enter;
	/* RAM word -> block body address, 0 if none; read by generated code */
	u32 *blocks;
	u32 *code_bits;		/* RAM words read by translated blocks */
	u8 page_code[PAGES];	/* RV32REC_PAGE_* */
	struct link *links;
	u32 link_head[PAGES];
	u32 link_free, link_used;
	struct rv32rec_env env;
	int enabled, failed;
	u32 full_flushes;	/* flushes because the code cache was full */
	u32 compiles;	/* blocks and step blocks translated */
	u32 block_count, guest_words, covered_words;	/* since the last flush */
	struct step steps[STEPS];
#ifdef RV32REC_STATS
	struct {
		u32 frames, enters, compiles, flushes, pages;
		u32 links, unlinks, link_full, publishes;
		u32 exits, reason[RV32REC_X_COUNT], vectors;
		u32 bare;	/* entries that execute no instruction before a request */
		/* Entries with pending loads: step blocks, the interpreter */
		u32 steps, step_int;
		/* JIT callback loop completions (code/interpreter) and request
		   instructions; entry gates are not counted. */
		u32 cb_code, cb_int, cb_req;
		/* Requests run without entering their block */
		u32 direct[RV32REC_X_COUNT];
		s64 publish_us;
	} stats;
#endif
} rec;

#ifdef RV32REC_STATS
#define STAT(name, n)	(rec.stats.name += (n))
/* Requests run, kept across frames for tests */
static u32 rec_execs, rec_syscalls, rec_hles;
#define RUN(name)	(rec_##name++)
#else
#define STAT(name, n)	((void)0)
#define RUN(name)	((void)0)
#endif

/* Set by invalidation; generated code exits after a store when set. */
static u8 rec_dirty;

/* Generated frames running. Code is not built and the interpreter does
   not run while one is. */
static int rec_depth;

/* Callback ExecuteBlock calls running. Generated code then has no budget,
   so it leaves at every guest branch. */
static int rec_callback;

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

/* Blocks from compile() have a word before the head: the exit of the
   request that the block only makes, or 0. */
#define BLOCK_FIRST	4

static int block_first(const u8 *body)
{
	return *(const int *)(body - RV32REC_BODY - BLOCK_FIRST);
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
	for (unsigned p = 0; p < PAGES; p++)
		rec.page_code[p] &= ~RV32REC_PAGE_CODE;
	memset(rec.link_head, 0xff, sizeof(rec.link_head));
	rec.link_free = NO_LINK;
	rec.link_used = 0;
	rec.block_count = rec.guest_words = rec.covered_words = 0;
	memset(rec.steps, 0, sizeof(rec.steps));
	rec_dirty = 1;
	/* Linked code may still be running; its next branch exits. */
	psxRegs.next_interupt = psxRegs.cycle;
	STAT(flushes, 1);
}

_Static_assert(PSXM_SHIFT >= 12, "a LUT entry spans whole pages");

/* Sets RV32REC_PAGE_NOWRITE from the write LUT: on the pages that some
   alias in KUSEG, KSEG0 or KSEG1 does not write as RAM. */
static void page_write(void)
{
	static const u32 segs[] = { 0, 0x80000000, 0xa0000000 };
	const uintptr_t *lut = psxRegs.ptrs.memWLUT;
	uintptr_t ram = (uintptr_t)psxRegs.ptrs.psxM;
	u32 step = 1u << PSXM_SHIFT, n = step / (PAGE_WORDS * 4);

	for (u32 off = 0; off < 0x200000; off += step) {
		u8 *page = &rec.page_code[off / (PAGE_WORDS * 4)];
		u8 bit = 0;

		for (u32 m = 0; m < 0x800000; m += 0x200000)
			for (unsigned s = 0; s < 3; s++) {
				u32 a = segs[s] + m + off;

				if (!lut || lut[a >> PSXM_SHIFT] != ram + off - a)
					bit = RV32REC_PAGE_NOWRITE;
			}
		for (u32 p = 0; p < n; p++)
			page[p] = (page[p] & RV32REC_PAGE_CODE) | bit;
	}
}

static void invalidate_page(u32 page)
{
	memset(&rec.blocks[page * PAGE_WORDS], 0, PAGE_WORDS * sizeof(*rec.blocks));
	memset(&rec.code_bits[page * PAGE_WORDS / 32], 0, PAGE_WORDS / 8);
	rec.page_code[page] &= ~RV32REC_PAGE_CODE;
	for (unsigned s = 0; s < STEPS; s++) {
		u32 w;

		if (rec.steps[s].valid && ram_word(rec.steps[s].pc, &w)
		    && w / PAGE_WORDS == page)
			rec.steps[s].valid = 0;
	}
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

/* Cap the lookahead to keep the division 32-bit. */
#define BUDGET_CYCLES 0x7fff

/* Instructions to the next event or lookahead limit; at least 0. */
static s32 budget(const psxRegisters *regs)
{
	s32 d = regs->next_interupt - regs->cycle;
	u32 step = regs->subCycleStep;

	if (rec_callback)
		return 0;
	if (d <= 0)
		return 0;
	if (d > BUDGET_CYCLES)
		d = BUDGET_CYCLES;
	/* The smallest n with subCycle + n * step >= d << 16 */
	return (((u32)d << 16) - regs->subCycle + step - 1) / step;
}

/* Set by memory helpers for generated code. */
static s32 rec_budget;

/* Set by an overflow exit in a delay slot */
static struct rv32rec_fault rec_fault;

/* Values of loads pending in generated code; see struct pend. Only
   generated code uses them: every exit moves pending loads to the
   interpreter slots, so they mean nothing outside generated frames. */
static u32 rec_pend[2];

/* Adds n instructions to the cycle count, as addCycle() does; negative n
   removes them again. */
static void add_insns(psxRegisters *regs, s32 n)
{
	s64 t = regs->subCycle + (s64)n * regs->subCycleStep;

	regs->cycle += (u32)(t >> 16);
	regs->subCycle = t & 0xffff;
}

/* Runs the instruction at pc as the interpreter does, without running
   further instructions for a pending load: the dispatcher runs those. */
static void exec_one(psxRegisters *regs)
{
	assert(!rec_depth);
	execIOne(regs);
	irq_check(regs);
}

/* The HLE BIOS exception vector at 0x80 and the handler at 0xc80 up to
   its HLE op, as psxbios.c installs them. */
#define VEC_HANDLER	0xc80
#define VEC_HLE		0xd30
#define VEC_INSNS	(4 + (VEC_HLE - VEC_HANDLER) / 4)

static const u32 vec_code[4] = {
	0x3c1a0000, 0x275a0000 + VEC_HANDLER, 0x03400008, 0,	/* j 0xc80 */
};
static const u32 handler_code[(VEC_HLE - VEC_HANDLER) / 4 + 1] = {
	[0x10 / 4] = 0x8c1a0108,	/* lw k0, 0x108(zero): PCB */
	[0x18 / 4] = 0x8f5a0000,	/* lw k0, 0(k0): TCB */
	[0x20 / 4] = 0x275a0008,	/* addiu k0, k0, 8 */
	[0x24 / 4] = 0xaf5f007c,	/* sw ra, 0x7c(k0) */
	[0x28 / 4] = 0xaf410004,	/* sw at, 4(k0) */
	[0x2c / 4] = 0xaf420008,	/* sw v0, 8(k0) */
	[0x30 / 4] = 0xaf43000c,	/* sw v1, 0xc(k0) */
	[0x60 / 4] = 0x40037000,	/* mfc0 v1, EPC */
	[0x64 / 4] = 0x40026800,	/* mfc0 v0, Cause */
	[0x6c / 4] = 0xaf430080,	/* sw v1, 0x80(k0) */
	[0xb0 / 4] = (0x3bu << 26) | hleop_exception,
};

/* Returns nonzero and the RAM byte offset when size bytes at addr are
   word-aligned RAM without a mirror wrap. */
static int ram_range(u32 addr, u32 size, u32 *off)
{
	u32 first, last;

	if ((addr & 3) || !ram_word(addr, &first)
	    || !ram_word(addr + size - 4, &last) || last != first + (size - 4) / 4)
		return 0;
	*off = first * 4;
	return 1;
}

static int overlap(u32 a, u32 asize, u32 b, u32 bsize)
{
	return a < b + bsize && b < a + asize;
}

/* After a SYSCALL exception for the HLE BIOS critical section calls
   (a0 = 1 or 2), runs the vector and handler code up to the HLE op with
   the guest's effects, then the HLE op. Returns 0 and changes nothing when
   the code differs, debug breakpoints are enabled, an event or the HLE
   vsync check could be due before the HLE op, or the TCB stores could reach that code, the PCB pointers
   or translated code. */
static void exec_hle(psxRegisters *regs, u32 code);

static int run_vector(psxRegisters *regs)
{
	u32 *ram = (u32 *)regs->ptrs.psxM;
	u32 pcb, pcb_off, tcb, tcb_off, check, i;
	s64 t;

	if (!Config.HLE || rec.env.precise || regs->stop
	    || regs->pc != 0x80000080 || regs->cpuInRecursion
	    || regs->dloadReg[0] || regs->dloadReg[1]
	    || (regs->CP0.n.Cause >> 2 & 31) != R3000E_Syscall
	    || (regs->CP0.n.SR & (1u << 16)) || (regs->CP0.n.DCIC & (1u << 23))
	    || regs->GPR.n.a0 - 1 > 1)
		return 0;
	/* Generated code would test events at the jr exit. */
	t = regs->subCycle + (s64)VEC_INSNS * regs->subCycleStep;
	if ((s32)(regs->cycle + (u32)(t >> 16) - regs->next_interupt) >= 0)
		return 0;
	check = regs->biosBranchCheck & 0x1fffffff;
	if (check - 0x80 < 0x10 || check - VEC_HANDLER <= VEC_HLE - VEC_HANDLER)
		return 0;
	for (i = 0; i < 4; i++)
		if (SWAPu32(ram[0x80 / 4 + i]) != vec_code[i])
			return 0;
	for (i = 0; i < sizeof(handler_code) / 4; i++)
		if (SWAPu32(ram[VEC_HANDLER / 4 + i]) != handler_code[i])
			return 0;
	pcb = SWAPu32(ram[0x108 / 4]);
	if (!ram_range(pcb, 4, &pcb_off))
		return 0;
	tcb = SWAPu32(ram[pcb_off / 4]);
	/* Stores reach TCB words 3 to 34. */
	if (!ram_range(tcb + 12, 0x80, &tcb_off)
	    || overlap(tcb_off, 0x80, 0x80, 0x10)
	    || overlap(tcb_off, 0x80, VEC_HANDLER, VEC_HLE + 4 - VEC_HANDLER)
	    || overlap(tcb_off, 0x80, 0x108, 4) || overlap(tcb_off, 0x80, pcb_off, 4)
	    || rec.page_code[tcb_off / 4 / PAGE_WORDS]
	    || rec.page_code[(tcb_off + 0x7c) / 4 / PAGE_WORDS])
		return 0;

	regs->GPR.n.k0 = tcb + 8;
	ram[tcb_off / 4 + 0x7c / 4 - 1] = SWAPu32(regs->GPR.n.ra);
	ram[tcb_off / 4] = SWAPu32(regs->GPR.n.at);
	ram[tcb_off / 4 + 1] = SWAPu32(regs->GPR.n.v0);
	ram[tcb_off / 4 + 2] = SWAPu32(regs->GPR.n.v1);
	regs->GPR.n.v1 = regs->CP0.n.EPC;
	regs->GPR.n.v0 = regs->CP0.n.Cause;
	ram[tcb_off / 4 + 0x80 / 4 - 1] = SWAPu32(regs->GPR.n.v1);
	add_insns(regs, VEC_INSNS);
	regs->pc = VEC_HLE;
	exec_hle(regs, handler_code[(VEC_HLE - VEC_HANDLER) / 4]);
	return 1;
}

/* SYSCALL at pc, with the HLE vector. */
static void exec_syscall(psxRegisters *regs)
{
	exec_one(regs);
	if (run_vector(regs))
		STAT(vectors, 1);
}

/* Runs the HLE op at pc through the core's direct HLE entry. */
static void exec_hle(psxRegisters *regs, u32 code)
{
	assert(!rec_depth);
	execIHle(regs, code);
	irq_check(regs);
}

/* How requests run SYSCALL and HLE ops; tests replace them. */
static void (*request_syscall)(psxRegisters *regs) = exec_syscall;
static void (*request_hle)(psxRegisters *regs, u32 code) = exec_hle;

_Static_assert(RV32REC_X_BRANCH < RV32REC_X_EXEC && RV32REC_X_DUE < RV32REC_X_EXEC
	&& RV32REC_X_CUT < RV32REC_X_EXEC && RV32REC_X_JUMP < RV32REC_X_EXEC
	&& RV32REC_X_JUMPL < RV32REC_X_EXEC && RV32REC_X_DIRTY < RV32REC_X_EXEC
	&& RV32REC_X_OV < RV32REC_X_EXEC && RV32REC_X_OVBD < RV32REC_X_EXEC,
	"exits that are not requests come before RV32REC_X_EXEC");

/* Raises the overflow exception of the instruction at pc after an exit
   with RV32REC_X_OV or, in a delay slot, RV32REC_X_OVBD, as
   intExceptionInsn() and doBranch() do. The code has added the cycles of
   the instruction (and of its branch) and set code, and in a slot
   branching and rec_fault. Generated code has no pending load. */
static void raise_ov(psxRegisters *regs, int slot)
{
	/* A branch test may run nested code that changes rec_fault. */
	u32 target = rec_fault.target;

	/* psxException() uses the global psxRegs. */
	assert(regs == &psxRegs);
	/* The overflow exit has committed its pending load, as dloadFlush()
	   does; other pending loads leave through other exits. */
	assert(!(regs->dloadReg[0] | regs->dloadReg[1]));
	assert(slot ? regs->branching >= R3000A_BRANCH_NOT_TAKEN
		: regs->branching == R3000A_BRANCH_NONE_OR_EXCEPTION);
	/* pc is the faulting instruction, for EPC and the GTE check. */
	if (slot)
		regs->branchSeen = regs->branching;
	psxException(R3000E_Ov << 2 | (regs->code & 0x0c000000) << 2,
		regs->branching, &regs->CP0);
	regs->branching = R3000A_BRANCH_NONE_OR_EXCEPTION;
	psxBranchTest(regs);
	/* doBranch() then sets Target and tests again. */
	if (slot) {
		regs->CP0.n.Target = target;
		psxBranchTest(regs);
	}
	irq_check(regs);
}

/* Runs the instruction at pc for an exit with reason RV32REC_X_EXEC or
   later. */
static void run_request(psxRegisters *regs, int reason)
{
	u32 word, code;

	if (reason == RV32REC_X_SYSCALL) {
		RUN(syscalls);
		request_syscall(regs);
		return;
	}
	/* The HLE op may have been changed since the block was built. */
	if (reason == RV32REC_X_HLE && ram_word(regs->pc, &word)
	    && (code = SWAPu32(((u32 *)regs->ptrs.psxM)[word])) >> 26 == 0x3b) {
		RUN(hles);
		request_hle(regs, code);
		return;
	}
	RUN(execs);
	exec_one(regs);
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

/* SWL and SWR with the writes of doSWL() and doSWR(): value is rt, read
   by the caller. Every write runs, also after one that sets rec_dirty or
   stop. */
static int store_swl(psxRegisters *regs, u32 addr, u32 val, u32 n)
{
	u32 cycle = regs->cycle, next = regs->next_interupt;

	add_insns(regs, n);
	switch (addr & 3) {
	case 0: psxMemWrite8(regs, addr, val >> 24); break;
	case 1: psxMemWrite16(regs, addr & ~3, val >> 16); break;
	case 2:
		psxMemWrite16(regs, addr & ~3, (val >> 8) & 0xffff);
		psxMemWrite8(regs, addr, val >> 24);
		break;
	case 3: psxMemWrite32(regs, addr & ~3, val); break;
	}
	mem_done(regs, addr, n, cycle, next);
	return rec_dirty | regs->stop;
}

static int store_swr(psxRegisters *regs, u32 addr, u32 val, u32 n)
{
	u32 cycle = regs->cycle, next = regs->next_interupt;

	add_insns(regs, n);
	switch (addr & 3) {
	case 0: psxMemWrite32(regs, addr, val); break;
	case 1:
		psxMemWrite8(regs, addr, val & 0xff);
		psxMemWrite16(regs, addr + 1, (val >> 8) & 0xffff);
		break;
	case 2: psxMemWrite16(regs, addr, val & 0xffff); break;
	case 3: psxMemWrite8(regs, addr, val & 0xff); break;
	}
	mem_done(regs, addr, n, cycle, next);
	return rec_dirty | regs->stop;
}

/* COP2 transfers as psxCOP2_stall() does them, without the load delay;
   regs is psxRegs, which gteCheckStall() uses. */
#define COP2_HELPER(name, expr) \
static u32 name(psxRegisters *regs, u32 value, u32 rd, u32 n) \
{ \
	u32 cycle = regs->cycle, next = regs->next_interupt, v; \
 \
	add_insns(regs, n); \
	if (!Config.DisableStalls) \
		gteCheckStall(0); \
	v = expr; \
	add_insns(regs, -(s32)n); \
	if (regs->cycle != cycle || regs->next_interupt != next) \
		rec_budget = budget(regs); \
	return v; \
}

COP2_HELPER(cop2_mfc2, MFC2(&regs->CP2, rd))
COP2_HELPER(cop2_cfc2, regs->CP2C.r[rd])
COP2_HELPER(cop2_mtc2, (MTC2(&regs->CP2, value, rd), 0))
COP2_HELPER(cop2_ctc2, (CTC2(&regs->CP2, value, rd), 0))

/* A GTE command as psxCOP2_stall() runs it, with the handler that
   gteDispatch() selects (gte_select()); regs is psxRegs, which
   gteCheckStall() uses. The stall stays in the cycle count. */
static void cop2_cmd(psxRegisters *regs, u32 code, u32 n, gte_handler *h)
{
	u32 cycle = regs->cycle, next = regs->next_interupt;

	assert(regs == &psxRegs);
	add_insns(regs, n);
	if (!Config.DisableStalls)
		gteCheckStall(code & 0x3f);
	h(&regs->CP2, code);
	add_insns(regs, -(s32)n);
	if (regs->cycle != cycle || regs->next_interupt != next)
		rec_budget = budget(regs);
}

/* LWC2 and SWC2 as gteLWC2_stall() and gteSWC2_stall() run them, with
   the address unaligned as given; regs is psxRegs, which gteCheckStall()
   uses. SWC2 returns nonzero when the block must exit. */
static int cop2_lwc2(psxRegisters *regs, u32 addr, u32 rt, u32 n)
{
	u32 cycle = regs->cycle, next = regs->next_interupt;

	assert(regs == &psxRegs);
	add_insns(regs, n);
	if (!Config.DisableStalls)
		gteCheckStall(0);
	MTC2(&regs->CP2, psxMemRead32(regs, addr), rt);
	mem_done(regs, addr, n, cycle, next);
	return 0;
}

static int cop2_swc2(psxRegisters *regs, u32 addr, u32 rt, u32 n)
{
	u32 cycle = regs->cycle, next = regs->next_interupt;

	assert(regs == &psxRegs);
	add_insns(regs, n);
	if (!Config.DisableStalls)
		gteCheckStall(0);
	psxMemWrite32(regs, addr, MFC2(&regs->CP2, rt));
	mem_done(regs, addr, n, cycle, next);
	return rec_dirty | regs->stop;
}

/* MFHI or MFLO with a stall, as psxMFHI_stall() runs it. */
static u32 hilo_stall(psxRegisters *regs, int lo, u32 n)
{
	u32 cycle = regs->cycle, next = regs->next_interupt, v;

	add_insns(regs, n);
	if (regs->muldivBusyCycle - regs->cycle <= 37)
		regs->cycle = regs->muldivBusyCycle;
	v = lo ? regs->GPR.n.lo : regs->GPR.n.hi;
	add_insns(regs, -(s32)n);
	if (regs->cycle != cycle || regs->next_interupt != next)
		rec_budget = budget(regs);
	return v;
}

/* The handler gteDispatch() runs for a command; itself for commands
   without one */
static gte_handler *gte_select(u32 code)
{
	gte_handler *h = gteGetHandler(code);

	return h ? h : gteDispatch;
}

static u32 gte_handler_addr(u32 code)
{
	return (uintptr_t)gte_select(code);
}

static u32 md_mfhi(psxRegisters *regs, u32 unused, u32 n)
{
	return hilo_stall(regs, 0, n);
}

static u32 md_mflo(psxRegisters *regs, u32 unused, u32 n)
{
	return hilo_stall(regs, 1, n);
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

/* Runs generated code from body; returns the exit as rv32rec_enter does. */
static u64 enter(psxRegisters *regs, u8 *body, s32 budget)
{
	u64 r;

	rec_depth++;
	r = rec.enter(regs, body, budget);
	rec_depth--;
	return r;
}

/* Runs generated code from body, then the branch test and the BIOS jump
   hook as after a guest branch. Returns the exit. */
static int run_code(psxRegisters *regs, u8 *body)
{
	u64 r;
	int ret;

	rec_dirty = 0;
	rec_budget = budget(regs);
	r = enter(regs, body, rec_budget);
	ret = (int)r;
	add_insns(regs, r >> 32);
	STAT(enters, 1);
	STAT(reason[ret >> 1], 1);
	STAT(bare, ret >> 1 >= RV32REC_X_EXEC && !(r >> 32)
		&& regs->pc == block_pc(body));
	if ((ret & 1) && test_due(regs))
		branch_test(regs);
	/* As after JR in the interpreter. */
	if (ret >> 1 == RV32REC_X_JUMP && regs->biosFuncsHooked
	    && (regs->pc & 0x1fffff) <= 0xc0)
		psxBiosJumpTest(regs);
	return ret;
}

/* Runs what the exit ret leaves to the caller. */
static void run_exit(psxRegisters *regs, int ret)
{
	if (ret >> 1 >= RV32REC_X_EXEC)
		run_request(regs, ret >> 1);
	else if (ret >> 1 == RV32REC_X_OV || ret >> 1 == RV32REC_X_OVBD)
		raise_ov(regs, ret >> 1 == RV32REC_X_OVBD);
}

static void run_block(psxRegisters *regs, u8 *body)
{
	run_exit(regs, run_code(regs, body));
}

static u8 *compile_step(u32 pc, u32 word, int *keep);

/* Step blocks are kept in sets of two, indexed by a hash of the pc: they
   are mostly at page-end words, whose low pc bits are equal. */
static struct step *step_set(u32 pc)
{
	return &rec.steps[2 * ((pc >> 2 ^ pc >> 10) & (STEPS / 2 - 1))];
}

/* The step entry of pc, or NULL */
static struct step *step_find(u32 pc)
{
	struct step *set = step_set(pc);

	for (int k = 0; k < 2; k++)
		if (set[k].valid && set[k].pc == pc)
			return &set[k];
	return NULL;
}

/* Marks s as used after the other entry of its set. */
static void step_use(struct step *s)
{
	struct step *set = step_set(s->pc);

	set[0].recent = s == &set[0];
	set[1].recent = s == &set[1];
}

/* Runs the instruction at pc, entered with pending loads, and a branch's
   slot: its step block, or one interpreter instruction. Returns the exit
   as run_code() does, or -1 after the interpreter. */
static int run_step(psxRegisters *regs)
{
	u32 pc = regs->pc, word;
	u8 *body = NULL;

	if (!(pc & 3) && ram_word(pc, &word) && !rec.failed) {
		struct step *s = step_find(pc);

		if (!s) {
			int keep;

			body = compile_step(pc, word, &keep);
			/* An empty entry, else the one used least recently */
			s = step_set(pc);
			if (s[0].valid && (!s[1].valid || s[0].recent))
				s++;
			s->pc = pc;
			s->body = body;
			/* A failed publication tries again next time. */
			s->valid = keep && !rec.failed;
		} else
			body = s->body;
		step_use(s);
	}
	if (!body || rec.failed) {
		STAT(step_int, 1);
		assert(!rec_depth);
		execIOne(regs);
		irq_check(regs);
		return -1;
	}
	STAT(steps, 1);
	return run_code(regs, body);
}

static u8 *compile(u32 pc, u32 word);

/* Drops code built for another HLE vsync check or SR.CU2. */
static void env_check(psxRegisters *regs)
{
	if (regs->biosBranchCheck != rec.env.bios_check) {
		rec.env.bios_check = regs->biosBranchCheck;
		flush_all();
	}
	/* Translated COP2 transfers assume SR.CU2. COP0 writes end their
	   block, so the change is seen before more code runs. */
	if ((regs->CP0.n.SR >> 30 & 1) != rec.env.cu2) {
		rec.env.cu2 = regs->CP0.n.SR >> 30 & 1;
		flush_all();
	}
}

/* Returns the block for pc, built if needed, or NULL when the
   interpreter runs pc. */
static u8 *block_at(psxRegisters *regs)
{
	u32 word;
	u8 *code;

	if ((regs->pc & 3) || !ram_word(regs->pc, &word))
		return NULL;
	code = find_block(regs->pc);
	return code ? code : compile(regs->pc, word);
}

static void interpret_block(psxRegisters *regs)
{
	assert(!rec_depth);
	regs->branchSeen = 0;
	do
		execI(regs);
	while (!regs->branchSeen && !regs->stop);
	/* An HLE op may have unmasked a pending IRQ for generated code. */
	irq_check(regs);
}

static u8 *compile(u32 pc, u32 word)
{
	static struct rv32rec_exit exits[RV32REC_MAX_EXITS];
	u32 count = PAGE_WORDS - (word & (PAGE_WORDS - 1));
	unsigned words, covered, nexits, e;
	u8 *out, *body;
	size_t n;
	u32 w;
	int first;

	assert(!rec_depth);
	if (rec.code_end - rec.code_ptr < BLOCK_FIRST + 4 * RV32REC_INSN_ROOM) {
		SysPrintf("RV32 recompiler: code cache full, flushing\n");
		flush_all();
		rec.full_flushes++;
	}
	if (count > RV32REC_BLOCK_INSNS)
		count = RV32REC_BLOCK_INSNS;
	out = rec.code_ptr + BLOCK_FIRST;
	/* Loop analysis may read the whole page. */
	rv32rec_ff_page = (u32 *)psxRegs.ptrs.psxM + (word & ~(PAGE_WORDS - 1));
	rv32rec_ff_page_pc = pc & ~0xfffu;
	n = rv32rec_translate(out, rec.code_end - out, &rec.env, pc,
		(u32 *)psxRegs.ptrs.psxM + word, count, &words, &covered, exits, &nexits,
		&first);
	rv32rec_ff_page = NULL;
	if (!n) {
		SysPrintf("RV32 recompiler: block %08x out of branch range\n", pc);
		return NULL;
	}
	memcpy(rec.code_ptr, &first, BLOCK_FIRST);
	if (!rv32rec_exec_publish(rec.code_ptr, BLOCK_FIRST + n)) {
		SysPrintf("RV32 recompiler: code publication failed\n");
		return NULL;
	}
	/* The next block head stays 4-byte aligned. */
	rec.code_ptr = out + ((n + 3) & ~(size_t)3);
	body = out + RV32REC_BODY;

	for (w = word; w < word + covered; w++)
		rec.code_bits[w / 32] |= 1u << (w % 32);
	/* Words a skipped loop pass reads; they are in this page. */
	if (rv32rec_ff_hi)
		for (w = word + (s32)(rv32rec_ff_lo - pc) / 4;
		     w < word + (s32)(rv32rec_ff_hi - pc) / 4; w++)
			rec.code_bits[w / 32] |= 1u << (w % 32);
	rec.page_code[word / PAGE_WORDS] |= RV32REC_PAGE_CODE;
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
	rec.compiles++;
	STAT(compiles, 1);
	STAT(exits, nexits);
	return body;
}

/* Builds the step block for pc; see rv32rec_translate_step(). Returns
   NULL when pc needs the interpreter; *keep is 0 when that is only
   because the publication failed. */
static u8 *compile_step(u32 pc, u32 word, int *keep)
{
	u32 count = PAGE_WORDS - (word & (PAGE_WORDS - 1)), w;
	unsigned words, covered;
	u8 *out;
	size_t n;

	assert(!rec_depth);
	if (rec.code_end - rec.code_ptr < 4 * RV32REC_INSN_ROOM) {
		SysPrintf("RV32 recompiler: code cache full, flushing\n");
		flush_all();
		rec.full_flushes++;
	}
	if (count > 2)
		count = 2;
	out = rec.code_ptr;
	n = rv32rec_translate_step(out, rec.code_end - out, &rec.env, pc,
		(u32 *)psxRegs.ptrs.psxM + word, count, &words, &covered);
	*keep = 1;
	if (n && !rv32rec_exec_publish(out, n)) {
		*keep = 0;
		return NULL;
	}
	/* The instruction and its slot decided it: changing them drops the
	   entry. */
	if (!n)
		covered = count;
	for (w = word; w < word + covered; w++)
		rec.code_bits[w / 32] |= 1u << (w % 32);
	rec.page_code[word / PAGE_WORDS] |= RV32REC_PAGE_CODE;
	if (!n)
		return NULL;
	rec.code_ptr = out + ((n + 3) & ~(size_t)3);
	rec.compiles++;
	STAT(compiles, 1);
	return out + RV32REC_BODY;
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

	if (rec.blocks) {
		/* Kept by jit_clear() */
		memset(rec.blocks, 0, RAM_WORDS * sizeof(*rec.blocks));
		memset(rec.code_bits, 0, RAM_WORDS / 8);
	} else {
		rec.blocks = calloc(RAM_WORDS, sizeof(*rec.blocks));
		rec.code_bits = calloc(RAM_WORDS / 32, sizeof(*rec.code_bits));
		rec.links = malloc(LINKS * sizeof(*rec.links));
		if (!rec.blocks || !rec.code_bits || !rec.links) {
			tables_free();
			return 0;
		}
	}
	rec.code = code;
	rec.code_addr = addr;
	rec.code_end = code + size;
	n = rv32rec_stub(code);
	rec.code_start = rec.code_ptr = code + ((n + 3) & ~(size_t)3);
	rec.env.bios_check = psxRegs.biosBranchCheck;
	rec.env.page_code = (uintptr_t)rec.page_code;
	page_write();
	rec.env.blocks = (uintptr_t)rec.blocks;
	return rv32rec_exec_publish(code, n);
}

/* Builds the resident SYSCALL routine after the shared stub, before the
   code that flush_all() drops. Without it, env.resident stays 0. */
static attr_unused void resident_setup(void)
{
	static struct rv32rec_resident words;
	size_t n;

	memcpy(words.vector, vec_code, sizeof(words.vector));
	words.handler_pc = VEC_HANDLER;
	_Static_assert(sizeof(words.handler) == sizeof(handler_code), "handler size");
	memcpy(words.handler, handler_code, sizeof(words.handler));
	words.callback_op = 0xec000000 | hleop_exc0_2_2;
	words.events = PSXINT_COUNT;
	rec.env.resident = 0;
	n = rv32rec_resident(rec.code_start, rec.code_end - rec.code_start, &rec.env, &words);
	if (!n || !rv32rec_exec_publish(rec.code_start, n))
		return;
	rec.env.resident = code_addr(rec.code_start);
	rec.code_start = rec.code_ptr = rec.code_start + ((n + 3) & ~(size_t)3);
}

/* The stall routines for subCycleStep: 32-bit up to RV32REC_STEP32 */
static void stall_pick(void)
{
	int wide = psxRegs.subCycleStep > RV32REC_STEP32;

	rec.env.stall = rec.env.stall_at[wide];
	rec.env.stall_cmd = rec.env.stall_cmd_at[wide];
	rec.env.step1 = psxRegs.subCycleStep >= 0x10000;
}

/* Publishes shared routines after the resident code, outside the flushed
   region. Returns 0 on failure. */
static attr_unused int shared_setup(void)
{
	size_t n = rv32rec_shared(rec.code_start, code_addr(rec.code_start),
		rec.code_end - rec.code_start, &rec.env);

	if (!n || !rv32rec_exec_publish(rec.code_start, n))
		return 0;
	rec.code_start = rec.code_ptr = rec.code_start + ((n + 3) & ~(size_t)3);
	stall_pick();
	return 1;
}

/* Keeps the code buffer and tables across Init/Shutdown to avoid
   fragmenting PSRAM. They remain allocated while using the interpreter. */
static void jit_clear(void)
{
	u8 *code = rec.code;
	u32 *blocks = rec.blocks, *code_bits = rec.code_bits;
	struct link *links = rec.links;

	memset(&rec, 0, sizeof(rec));
	rec.code = code;
	rec.blocks = blocks;
	rec.code_bits = code_bits;
	rec.links = links;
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
			u64 r;

			if (n == 64 || a.pc - test_base >= 32 * 4)
				break;
			/* Exits stay unlinked. */
			out = rec.code_start;
			i = (a.pc - test_base) / 4;
			rv32rec_translate(out, RV32REC_INSN_ROOM * 32, &rec.env, a.pc,
				code + i, 32 - i, &words, &covered, exits, &nexits, NULL);
			if (!rv32rec_exec_publish(out, RV32REC_INSN_ROOM * 32))
				return 0;
			r = enter(&a, out + RV32REC_BODY, budget(&a));
			add_insns(&a, r >> 32);
			if ((int)r >> 1 >= RV32REC_X_EXEC)
				run_request(&a, (int)r >> 1);
			else if ((int)r >> 1 == RV32REC_X_OV || (int)r >> 1 == RV32REC_X_OVBD)
				raise_ov(&a, (int)r >> 1 == RV32REC_X_OVBD);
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
	if (!rec.code)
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
	resident_setup();
	if (!shared_setup()) {
		SysPrintf("RV32 recompiler: code publication failed, using the interpreter\n");
		jit_free();
		return;
	}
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

/* Host tests free the tables. */
static attr_unused void jit_free(void)
{
	tables_free();
	memset(&rec, 0, sizeof(rec));
}

#endif

void rv32rec_code_usage(uint32_t *used, uint32_t *size, uint32_t *flushes, uint32_t *compiles)
{
	*used = rec.enabled ? rec.code_ptr - rec.code_start : 0;
	*size = rec.enabled ? rec.code_end - rec.code_start : 0;
	*flushes = rec.full_flushes;
	*compiles = rec.compiles;
}

/* Loop fast-forward for generated code (env.ff): skips whole passes of the
   loop in struct rv32rec_ff up to the pass before the next event check
   that would fire, or before a pass that leaves the loop, with the result
   of running them. Returns s3 unchanged when it skips nothing. A site
   whose memory does not qualify stops calling. */

enum { FFM_NONE, FFM_RAM, FFM_COUNTER, FFM_GPU };

struct ff {
	psxRegisters *regs;
	const struct rv32rec_ff *d;
	u32 s3;
	/* The counter word in host memory, or NULL */
	const u8 *cp;
	/* Each word's memory, found in the first pass: addresses do not
	   change between passes */
	struct {
		u8 kind;
		const u8 *p;
	} m[RV32REC_FF_MAX];
	/* GPU loads: word index and address */
	u8 gat[RV32REC_FF_MAX];
	u32 ga[RV32REC_FF_MAX];
	unsigned ng;
};

/* The cycle after x instructions from the cycle count in regs */
static u32 ff_cycle(const psxRegisters *regs, u64 x)
{
	return regs->cycle + (u32)((regs->subCycle + x * regs->subCycleStep) >> 16);
}

/* The fewest instructions after which the cycle reaches c */
static u64 ff_insns(const psxRegisters *regs, u32 c)
{
	u64 need = ((u64)(c - regs->cycle) << 16) - regs->subCycle;

	return (need + regs->subCycleStep - 1) / regs->subCycleStep;
}

/* GPUSTAT as a load from addr reads it at cycle c */
static u32 ff_gpu(psxRegisters *regs, u32 addr, u32 c)
{
	u32 save = regs->cycle, v;

	regs->cycle = c;
	v = psxMemRead32(regs, addr);
	regs->cycle = save;
	return v;
}

/* Finds the memory of the load at word i from its address. */
static int ff_find(struct ff *f, unsigned i, u32 addr)
{
	u32 op = f->d->code[i] >> 26;
	u32 size = op == 0x20 || op == 0x24 ? 1 : op == 0x21 || op == 0x25 ? 2 : 4;
	u8 *p;

	if (!(addr & (size - 1)) && psxm_(&p, f->regs, addr, 0)) {
		/* Host bytes: an alias or mirror of the counter word counts */
		if (f->cp && (uintptr_t)p < (uintptr_t)f->cp + 4
		    && (uintptr_t)f->cp < (uintptr_t)p + size)
			return 0;
		f->m[i].kind = FFM_RAM;
		f->m[i].p = p;
		return 1;
	}
	if (op != 0x23 || (addr != 0x1f801814 && addr != 0x9f801814 && addr != 0xbf801814))
		return 0;
	f->m[i].kind = FFM_GPU;
	f->ga[f->ng] = addr;
	f->gat[f->ng++] = i;
	return 1;
}

/* Runs pass j (from 1) on r with the counter word *cw. GPU loads read
   gv, or, while finding the memory (pass 1), the value at their cycle.
   Returns 1 when the pass continues, 0 when it leaves, -1 when the loop
   does not qualify. */
static int ff_pass(struct ff *f, u64 j, u32 *r, u32 *cw, u32 *gv, int find)
{
	const struct rv32rec_ff *d = f->d;
	unsigned g = 0;

	for (unsigned i = 0; i < d->n; i++) {
		u32 c = d->code[i], op = c >> 26, rs = c >> 21 & 31, rt = c >> 16 & 31;
		u32 rd = c >> 11 & 31, sa = c >> 6 & 31, a = r[rs], b = r[rt], v;
		s32 imm = (s16)c;
		int taken;

		switch (op) {
		case 0x00:
			switch (c & 63) {
			case 0x00: v = b << sa; break;
			case 0x02: v = b >> sa; break;
			case 0x03: v = (u32)((s32)b >> sa); break;
			case 0x04: v = b << (a & 31); break;
			case 0x06: v = b >> (a & 31); break;
			case 0x07: v = (u32)((s32)b >> (a & 31)); break;
			case 0x21: v = a + b; break;
			case 0x23: v = a - b; break;
			case 0x24: v = a & b; break;
			case 0x25: v = a | b; break;
			case 0x26: v = a ^ b; break;
			case 0x27: v = ~(a | b); break;
			case 0x2a: v = (s32)a < (s32)b; break;
			case 0x2b: v = a < b; break;
			default: return -1;
			}
			if (rd)
				r[rd] = v;
			continue;
		case 0x01: taken = rt ? (s32)a >= 0 : (s32)a < 0; break;
		case 0x02: continue;
		case 0x04: taken = a == b; break;
		case 0x05: taken = a != b; break;
		case 0x06: taken = (s32)a <= 0; break;
		case 0x07: taken = (s32)a > 0; break;
		case 0x09: v = a + imm; goto write;
		case 0x0a: v = (s32)a < imm; goto write;
		case 0x0b: v = a < (u32)imm; goto write;
		case 0x0c: v = a & (c & 0xffff); goto write;
		case 0x0d: v = a | (c & 0xffff); goto write;
		case 0x0e: v = a ^ (c & 0xffff); goto write;
		case 0x0f: v = c << 16; goto write;
		case 0x2b: *cw = b; continue;
		default:
			if (find && f->m[i].kind == FFM_NONE && !ff_find(f, i, a + imm))
				return -1;
			if (f->m[i].kind == FFM_COUNTER)
				v = *cw;
			else if (f->m[i].kind == FFM_GPU) {
				if (find)
					gv[g] = ff_gpu(f->regs, a + imm, ff_cycle(f->regs,
						f->s3 + (j - 1) * d->n + i + 1));
				v = gv[g++];
			} else switch (op) {
			case 0x20: v = (s8)*f->m[i].p; break;
			case 0x21: v = (s16)SWAP16(*(const u16 *)f->m[i].p); break;
			case 0x23: v = SWAP32(*(const u32 *)f->m[i].p); break;
			case 0x24: v = *f->m[i].p; break;
			case 0x25: v = SWAP16(*(const u16 *)f->m[i].p); break;
			default: return -1;
			}
			goto write;
		}
		if (taken != (int)(d->taken >> i & 1))
			return 0;
		continue;
write:
		if (rt)
			r[rt] = v;
	}
	return 1;
}

/* The smallest j with (j - 1) * delta == t mod 2^32, or 0 */
static u64 ff_solve(u32 delta, u32 t)
{
	unsigned z = __builtin_ctz(delta);
	u32 x = delta >> z;

	if (z && t & ((1u << z) - 1))
		return 0;
	for (int k = 0; k < 5; k++)
		x *= 2 - (delta >> z) * x;
	x = (t >> z) * x;
	if (z)
		x &= 0xffffffffu >> z;
	return (u64)x + 1;
}

/* Reads the GPU loads of pass j. */
static void ff_gpus(struct ff *f, u64 j, u32 *gv)
{
	for (unsigned q = 0; q < f->ng; q++)
		gv[q] = ff_gpu(f->regs, f->ga[q], ff_cycle(f->regs,
			f->s3 + (j - 1) * f->d->n + f->gat[q] + 1));
}

/* The loop cannot be skipped at this site: no more calls from it */
static u32 ff_off(struct rv32rec_ff *d, u32 s3)
{
	if (!rv32rec_exec_publish(rv32rec_ff_off(d), 4))
		rec.failed = 1;
	return s3;
}

static u32 ff_run(psxRegisters *regs, u32 pass, u32 s3, u32 s4)
{
	static struct ff f;
	struct rv32rec_ff *d = (void *)(rec.code + (pass - rec.code_addr));
	u32 r[32], t[32], gv[RV32REC_FF_MAX], c0 = 0, cw, k, step;
	u8 *cp = NULL;
	u64 kdue, jexit = ~0ull, j;
	int pending, cont;

	if ((s32)(s4 - s3) <= (s32)d->n || rec_callback || regs->stop)
		return s3;
	kdue = (s4 - s3 - 1) / d->n;
	/* No event may be forced, as irq_check() would. */
	pending = !!(psxHu32_(regs, 0x1070) & psxHu32_(regs, 0x1074));
	if ((pending && (regs->CP0.n.SR & 0x401) == 0x401)
	    || pending != !!(regs->CP0.n.Cause & 0x400)
	    || regs->biosBranchCheck != rec.env.bios_check)
		return s3;
	memset(f.m, 0, sizeof(f.m[0]) * d->n);
	f.ng = 0;
	f.regs = regs;
	f.d = d;
	f.s3 = s3;
	f.cp = NULL;
	memcpy(r, regs->GPR.r, sizeof(r));
	step = (u32)d->delta;
	if (d->counter == RV32REC_FF_WORD) {
		u32 a = r[d->reg] + d->off, w;
		u8 *rp;

		/* The store's fast path: mapped, aligned, no page_code bit */
		if ((a & 3) || !ram_word(a, &w) || rec.page_code[w / PAGE_WORDS]
		    || !psxm_(&cp, regs, a, 1) || !psxm_(&rp, regs, a, 0) || rp != cp)
			return ff_off(d, s3);
		f.cp = cp;
		c0 = SWAP32(*(u32 *)cp);
		for (unsigned i = 0; i < d->n; i++) {
			u32 c = d->code[i];

			if (c >> 26 >= 0x20 && (c >> 21 & 31) == d->reg && (s16)c == d->off)
				f.m[i].kind = FFM_COUNTER;
		}
	} else if (d->counter == RV32REC_FF_REG)
		c0 = r[d->reg];
	/* The first pass that leaves through the counter */
	for (unsigned e = 0; e < d->nexit; e++) {
		u64 x = ff_solve(step, r[d->exit[e].reg] - (u32)d->exit[e].add - c0);

		if (x && x < jexit)
			jexit = x;
	}
	/* Pass 1 finds the memory. Then a GPUSTAT value is constant between
	   the cycles where the sign of gpuIdleAfter - cycle changes (nBUSY)
	   and where cycle bit 11 changes (LCF; psxHwReadGpuSR()); passes
	   between continue alike. */
	for (j = 1; j <= kdue && j < jexit; ) {
		u32 gi = regs->gpuIdleAfter;
		u64 next = ~0ull;

		cw = c0 + (u32)(j - 1) * step;
		memcpy(t, r, sizeof(t));
		if (d->counter == RV32REC_FF_REG)
			t[d->reg] = cw;
		if (j > 1)
			ff_gpus(&f, j, gv);
		cont = ff_pass(&f, j, t, &cw, gv, j == 1);
		if (cont < 0)
			return ff_off(d, s3);
		if (!cont) {
			jexit = j;
			break;
		}
		for (unsigned q = 0; q < f.ng; q++) {
			u64 x = s3 + (j - 1) * d->n + f.gat[q] + 1, y;
			u32 c = ff_cycle(regs, x);
			u32 at[2] = {
				(s32)(gi - c) >= 0 ? gi + 1 : gi + 0x80000001u,
				(c | 2047) + 1,
			};

			for (unsigned a = 0; a < 2; a++) {
				y = ff_insns(regs, at[a]);
				if (y <= x)
					continue;
				y = (y - f.gat[q] - 1 - s3 + d->n - 1) / d->n + 1;
				if (y < next)
					next = y;
			}
		}
		if (next == ~0ull)
			break;
		j = next > j ? next : j + 1;
	}
	k = (u32)(jexit - 1 < kdue ? jexit - 1 : kdue);
	if (!k)
		return s3;
	/* The state after pass k */
	cw = c0 + (k - 1) * step;
	if (d->counter == RV32REC_FF_REG)
		r[d->reg] = cw;
	ff_gpus(&f, k, gv);
	if (ff_pass(&f, k, r, &cw, gv, 0) != 1)
		return s3;
	memcpy(&regs->GPR.r[1], &r[1], sizeof(r) - 4);
	if (d->counter == RV32REC_FF_WORD)
		*(u32 *)cp = SWAP32(cw);
	return s3 + k * d->n;
}

static void env_setup(void)
{
	rec.env.dirty = (uintptr_t)&rec_dirty;
	rec.env.load[0] = (uintptr_t)load_lb;
	rec.env.load[1] = (uintptr_t)load_lbu;
	rec.env.load[2] = (uintptr_t)load_lh;
	rec.env.load[3] = (uintptr_t)load_lhu;
	rec.env.load[4] = (uintptr_t)load_lw;
	rec.env.store[0] = (uintptr_t)store_sb;
	rec.env.store[1] = (uintptr_t)store_sh;
	rec.env.store[2] = (uintptr_t)store_sw;
	rec.env.ff = (uintptr_t)ff_run;
	rec.env.cop2[0] = (uintptr_t)cop2_mfc2;
	rec.env.cop2[1] = (uintptr_t)cop2_cfc2;
	rec.env.cop2[2] = (uintptr_t)cop2_mtc2;
	rec.env.cop2[3] = (uintptr_t)cop2_ctc2;
	rec.env.gte = (uintptr_t)cop2_cmd;
	rec.env.gte_handler = gte_handler_addr;
	rec.env.gte_cycles = gte_cycletab;
#ifndef RV32REC_NO_RVC
	rec.env.rvc = 1;
#endif
	rec.env.store_partial[0] = (uintptr_t)store_swl;
	rec.env.store_partial[1] = (uintptr_t)store_swr;
	rec.env.cop2_mem[0] = (uintptr_t)cop2_lwc2;
	rec.env.cop2_mem[1] = (uintptr_t)cop2_swc2;
	rec.env.hilo[0] = (uintptr_t)md_mfhi;
	rec.env.hilo[1] = (uintptr_t)md_mflo;
	rec.env.stalls = !Config.DisableStalls;
	rec.env.budget = (uintptr_t)&rec_budget;
	rec.env.fault = (uintptr_t)&rec_fault;
	rec.env.pend = (uintptr_t)rec_pend;
	/* Guest RAM may move between Shutdown() and Init(). */
	rec.env.ram = (uintptr_t)psxRegs.ptrs.psxM;
	rec.env.hw = (uintptr_t)psxRegs.ptrs.psxH;
	rec.env.precise = Config.PreciseExceptions;
	rec.env.hle = !!Config.HLE;
}

static int rec_init(void)
{
	int ret = psxInt.Init();

	jit_clear();
	env_setup();
	if (ret == 0)
		jit_init();
	return ret;
}

static void rec_reset(void)
{
	flush_all();
	page_write();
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
		"%u link entries, %u bare requests, callbacks %u code %u interpreter "
		"%u request steps, "
		"pending entries %u: %u step, %u interpreter\n",
		rec.stats.frames, rec.stats.enters, rec.stats.compiles,
		rec.stats.exits, rec.stats.links, rec.stats.unlinks,
		rec.stats.link_full, rec.stats.publishes,
		(long long)rec.stats.publish_us, rec.stats.pages,
		rec.stats.flushes, (u32)(rec.code_ptr - rec.code_start) / 1024,
		rec.block_count, rec.guest_words, rec.covered_words, rec.link_used,
		rec.stats.bare, rec.stats.cb_code, rec.stats.cb_int, rec.stats.cb_req,
		rec.stats.steps + rec.stats.step_int, rec.stats.steps, rec.stats.step_int);
	SysPrintf("RV32 recompiler: exits branch %u due %u cut %u jump %u jumpl %u "
		"dirty %u ov %u ovbd %u exec %u hle %u syscall %u (vector %u) jr %u jalr %u "
		"slot %u cop0 %u end %u\n",
		rec.stats.reason[RV32REC_X_BRANCH], rec.stats.reason[RV32REC_X_DUE],
		rec.stats.reason[RV32REC_X_CUT], rec.stats.reason[RV32REC_X_JUMP],
		rec.stats.reason[RV32REC_X_JUMPL], rec.stats.reason[RV32REC_X_DIRTY],
		rec.stats.reason[RV32REC_X_OV], rec.stats.reason[RV32REC_X_OVBD],
		rec.stats.reason[RV32REC_X_EXEC],
		rec.stats.reason[RV32REC_X_HLE], rec.stats.reason[RV32REC_X_SYSCALL],
		rec.stats.vectors, rec.stats.reason[RV32REC_X_JR],
		rec.stats.reason[RV32REC_X_JALR], rec.stats.reason[RV32REC_X_SLOT],
		rec.stats.reason[RV32REC_X_COP0], rec.stats.reason[RV32REC_X_END]);
	SysPrintf("RV32 recompiler: direct exec %u hle %u syscall %u jr %u jalr %u "
		"slot %u cop0 %u end %u\n",
		rec.stats.direct[RV32REC_X_EXEC], rec.stats.direct[RV32REC_X_HLE],
		rec.stats.direct[RV32REC_X_SYSCALL], rec.stats.direct[RV32REC_X_JR],
		rec.stats.direct[RV32REC_X_JALR], rec.stats.direct[RV32REC_X_SLOT],
		rec.stats.direct[RV32REC_X_COP0], rec.stats.direct[RV32REC_X_END]);
#endif
	memset(&rec.stats, 0, sizeof(rec.stats));
}
#endif

static void rec_execute(psxRegisters *regs)
{
	u8 *code;
	int ret;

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
		env_check(regs);
		/* Generated code has no breakpoint checks; the interpreter checks
		   execution breakpoints in precise mode. */
		if (rec.env.precise
		    && (regs->CP0.n.DCIC & 0x01800000) == 0x01800000) {
			interpret_block(regs);
			continue;
		}
		/* Blocks start without a pending load; step blocks take it. */
		if (regs->dloadReg[0] | regs->dloadReg[1]) {
			int ret = run_step(regs);

			if (ret >= 0)
				run_exit(regs, ret);
			continue;
		}
		code = block_at(regs);
		/* The loop test drops the code after a failed publication. */
		if (rec.failed)
			continue;
		if (!code) {
			interpret_block(regs);
			continue;
		}
		/* A block that only makes a request: run it without entering. */
		if ((ret = block_first(code))) {
			STAT(direct[ret >> 1], 1);
			run_exit(regs, ret);
			continue;
		}
		run_block(regs, code);
	}
#ifdef RV32REC_STATS
	stats_frame();
#endif
}

/* Runs guest code up to the end of the first guest branch or HLE op, as
   intExecuteBlock() does, for HLE BIOS calls. Generated code leaves at the
   end of every guest branch. The interpreter runs a requested
   instruction, then generated code continues unless it ended the call.
   Code outside RAM or a failed publication finish the call in the
   interpreter. With pending loads, a step block or one interpreter
   instruction runs the next one.
   Other callers, precise mode and debug breakpoints use the interpreter:
   generated code has no breakpoint checks. */
static void rec_execute_block(psxRegisters *regs, enum blockExecCaller caller)
{
	u8 *code;
	int ret;

	assert(!rec_depth);
	if (!rec.enabled || rec.failed || caller != EXEC_CALLER_HLE
	    || rec.env.precise || (regs->CP0.n.DCIC & (1u << 23))) {
		psxInt.ExecuteBlock(regs, caller);
		/* The next call may run generated code. */
		if (rec.enabled)
			irq_check(regs);
		return;
	}
	regs->branchSeen = 0;
	rec_callback++;
	for (;;) {
		env_check(regs);
		if (regs->dloadReg[0] | regs->dloadReg[1]) {
			ret = run_step(regs);
			/* The interpreter ran one instruction. */
			if (ret < 0) {
				if (regs->branchSeen) {
					STAT(cb_int, 1);
					break;
				}
				continue;
			}
		} else {
			code = block_at(regs);
			/* Publication can fail while code is built or linked. */
			if (rec.failed)
				code = NULL;
			if (!code) {
				STAT(cb_int, 1);
				psxInt.ExecuteBlock(regs, caller);
				/* An HLE op may have unmasked a pending IRQ. */
				irq_check(regs);
				break;
			}
			/* A block that only makes a request: its exit, without
			   entering. */
			if ((ret = block_first(code)))
				STAT(direct[ret >> 1], 1);
			else
				ret = run_code(regs, code);
		}
		/* A guest branch ended. */
		if (ret & 1) {
			STAT(cb_code, 1);
			break;
		}
		/* An overflow in a delay slot ends the branch, as branchSeen is
		   set; one outside a slot continues at the vector. */
		if (ret >> 1 == RV32REC_X_OV || ret >> 1 == RV32REC_X_OVBD) {
			raise_ov(regs, ret >> 1 == RV32REC_X_OVBD);
			if (ret >> 1 == RV32REC_X_OVBD) {
				STAT(cb_code, 1);
				break;
			}
			continue;
		}
		/* A branch or an HLE op ends the call, as in intExecuteBlock(). */
		if (ret >> 1 >= RV32REC_X_EXEC) {
			STAT(cb_req, 1);
			exec_one(regs);
			if (regs->branchSeen) {
				STAT(cb_int, 1);
				break;
			}
		}
	}
	rec_callback--;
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
		if (rec.page_code[page] & RV32REC_PAGE_CODE) {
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
	/* The interpreter may run an instruction before a save. */
	assert(note != R3000ACPU_NOTIFY_BEFORE_SAVE || !rec_depth);
	switch (note) {
	case R3000ACPU_NOTIFY_CACHE_ISOLATED:
	case R3000ACPU_NOTIFY_CACHE_UNISOLATED:
		/* psxMemOnIsolate() changes the write LUT before this. */
		page_write();
		break;
	case R3000ACPU_NOTIFY_AFTER_LOAD:
		/* HLE calls pass data around their nested execution. */
		if (data == NULL)
			flush_all();
		/* Events may have changed; test at the next branch. */
		psxRegs.next_interupt = psxRegs.cycle;
		break;
	case R3000ACPU_NOTIFY_AFTER_LOAD_STATE:
		flush_all();
		page_write();
		psxRegs.next_interupt = psxRegs.cycle;
		break;
	default:
		break;
	}
	psxInt.Notify(note, data);
	/* Instructions that ran there may have unmasked a pending IRQ. */
	if (note == R3000ACPU_NOTIFY_BEFORE_SAVE && rec.enabled)
		irq_check(&psxRegs);
}

/* After a subCycleStep change: generated code holds the stall routines'
   addresses and relies on step1, so another choice drops blocks. */
static void stall_select(void)
{
	uintptr_t stall = rec.env.stall;
	uint8_t step1 = rec.env.step1;

	stall_pick();
	if (rec.env.stall != stall || rec.env.step1 != step1)
		flush_all();
}

static void rec_apply_config(void)
{
	/* Generated code reads subCycleStep, so only the memory path
	   choice drops blocks. */
	if (rec.env.precise != Config.PreciseExceptions) {
		flush_all();
		rec.env.precise = Config.PreciseExceptions;
	}
	if (rec.env.stalls != !Config.DisableStalls) {
		flush_all();
		rec.env.stalls = !Config.DisableStalls;
	}
	if (rec.env.hle != !!Config.HLE) {
		flush_all();
		rec.env.hle = !!Config.HLE;
	}
	psxInt.ApplyConfig();
	stall_select();
}

static void rec_shutdown(void)
{
	jit_clear();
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
