/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Core exception and branch handling, called through the test hooks. */
#define psxCpu test_core_cpu
#define psxException test_core_exception
#define psxBranchTest test_core_branch
#define psxBiosJumpTest test_core_bios_jump
#define irq10Interrupt test_core_irq10
#include "../../components/pcsx/core/libpcsxcore/r3000a.c"
