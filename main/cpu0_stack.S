/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* The emulator task's stack block and psxRegs inside it; see cpu0_stack.h. */

#include "cpu0_stack.h"

	.section .ext_ram.bss.cpu0_stack, "aw", @nobits
	.balign 16
	.global cpu0_stack
	.type cpu0_stack, @object
cpu0_stack:
	.skip CPU0_SLOTS_AT
	.global cpu0_jit_slots
	.type cpu0_jit_slots, @object
	.size cpu0_jit_slots, CPU0_SLOTS
cpu0_jit_slots:
	.skip CPU0_SLOTS
#if CONFIG_PCSX_RV32REC
	/* Without the recompiler the core defines psxRegs. */
	.global psxRegs
	.type psxRegs, @object
	.size psxRegs, CPU0_REGS
psxRegs:
	.skip CPU0_GTE_KNOWN
	.global rv32rec_gte_known
	.type rv32rec_gte_known, @object
	.size rv32rec_gte_known, 4
rv32rec_gte_known:
	.skip 4
	.global rv32rec_gte_unr
	.type rv32rec_gte_unr, @object
	.size rv32rec_gte_unr, 4
rv32rec_gte_unr:
	.skip CPU0_REGS - CPU0_GTE_KNOWN - 4 + CPU0_TOP
#else
	.skip CPU0_REGS + CPU0_TOP
#endif
	.size cpu0_stack, CPU0_STACK_BYTES

/* void cpu0_stack_entry(void *arg): FreeRTOS starts the task here with sp
   in the top area; calls cpu0_stack_main(arg, that sp) on the C stack. */
	.text
	.balign 4
	.global cpu0_stack_entry
	.type cpu0_stack_entry, @function
cpu0_stack_entry:
	mv	a1, sp
	/* la is two instructions; sp changes only in the last one, so an
	   interrupt never sees a partial address */
	la	t0, cpu0_stack + CPU0_C_TOP
	mv	sp, t0
	tail	cpu0_stack_main
	.size cpu0_stack_entry, . - cpu0_stack_entry
