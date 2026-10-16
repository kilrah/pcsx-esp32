/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MDEC_RUN_H
#define MDEC_RUN_H

#include <stdint.h>

/* Where MDEC output DMA decoding runs; see CONFIG_PCSX_MDEC_RUN.
   - The emulator task is the only caller. It keeps the guest events,
     cycles, registers and IRQs, and waits in mdec_run() until fn(arg) has
     returned, so the decoding still ends before the DMA call returns.
   - Between the emulator task and the worker: while the caller waits, fn
     owns the MDEC state and the DMA's guest RAM, and reads Config, which
     the caller does not change meanwhile. The semaphores order the
     accesses of the two tasks. Nothing else in the core becomes
     thread-safe.
   - The worker is created once and lives as long as the application; a
     task that uses PIE stays on its core (FreeRTOS lazy PIE save), so the
     core is chosen at build time only. */

/* Creates the worker if the configuration asks for one and it does not
   exist yet. Calling it again does nothing once it exists; after a failed
   attempt it tries again. Without a worker, decoding runs on the caller. */
void mdec_run_init(void);

/* Runs fn(arg) on the configured core and waits for it. Runs it directly
   for the caller and split policies, without a worker, or when called from
   the worker. */
void mdec_run(void (*fn)(void *), void *arg);

/* Split policy only (see mdec_split.h): true when the worker exists and
   runs on another core than the calling task. */
int mdec_run_can_fork(void);

/* After mdec_run_can_fork() returned true: starts fn(arg) on the worker and
   returns at once. mdec_run_join() waits until it has returned. Neither
   fails; the caller calls join before any other mdec_run call. */
void mdec_run_fork(void (*fn)(void *), void *arg);
void mdec_run_join(void);

/* Calls on the worker, calls run directly, and cycles the caller waited
   for the worker (measured on the worker path and in mdec_run_join()). */
void mdec_run_stats(uint32_t *worker, uint32_t *direct, uint64_t *wait_cycles);

/* The worker's smallest free stack so far in bytes, or 0 without a worker */
uint32_t mdec_run_stack_free(void);

/* Clears the counts, the wait and the checksum, for a new game. Only the
   caller calls it, when no job runs. */
void mdec_run_reset(void);

/* With CONFIG_PCSX_MDEC_CHECKSUM: adds the bytes of a DMA's output, and
   returns the sum and the bytes since the reset. */
void mdec_run_checksum(const void *output, uint32_t size);
uint32_t mdec_run_sum(uint64_t *bytes);

#endif
