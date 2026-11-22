/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef CPU0_STACK_H
#define CPU0_STACK_H

/* Stack of the emulator task, one static block in PSRAM. Low to high:
   C stack (coprocessor contexts are taken from its bottom), a gap for an
   interrupt or exception frame below sp, slots, psxRegs, and the area
   FreeRTOS fills at the top (coprocessor save area, TLS, first frame).
   The task starts in cpu0_stack_entry, which moves sp to the top of the C
   stack. With sp anywhere in the block the hardware stack guard holds. */

#include "sdkconfig.h"

/* CD loading nests several large directory and sector buffers, a state
   load or save a 49 KB buffer (LoadState(), SaveState()). Without the RV32
   recompiler the core's ndrc_freeze() adds 16 KB of block addresses. */
#if CONFIG_PCSX_RV32REC
#define CPU0_C_STACK (64 * 1024)
#else
#define CPU0_C_STACK (80 * 1024)
#endif
/* An exception frame is 160 bytes, an interrupt frame 128; generated code
   also pushes below its sp. */
#define CPU0_ISR_GAP 512
/* Generated code's slots, below psxRegs (cpu0_jit_slots) */
#define CPU0_SLOTS 64
/* At least sizeof(psxRegisters), checked in rv32rec.c */
#define CPU0_REGS 896
/* rv32rec_gte_known and rv32rec_gte_unr, after psxRegisters in
   CPU0_REGS (rv32rec.h RV32REC_KNOWN_BOARD, checked in app_main.c) */
#define CPU0_GTE_KNOWN 880
/* At least what pxPortInitialiseStack() takes, checked at start */
#define CPU0_TOP 1024

#define CPU0_C_TOP CPU0_C_STACK
#define CPU0_SLOTS_AT (CPU0_C_TOP + CPU0_ISR_GAP)
#define CPU0_REGS_AT (CPU0_SLOTS_AT + CPU0_SLOTS)
#define CPU0_TOP_AT (CPU0_REGS_AT + CPU0_REGS)
#define CPU0_STACK_BYTES (CPU0_TOP_AT + CPU0_TOP)

#endif
