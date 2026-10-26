/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_MEMCARD_H
#define PCSX_MEMCARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Memory card 1 on storage. The core's card RAM is loaded from path, then
   every card write (SaveMcd) is copied to a shadow; a CPU1 task stores the
   card 500 ms after the last write, or 10 s after the first unsaved one
   while writes go on (targets without measured ranges, earlier I/O or
   scheduling delays). Call after the game load, before a state load. */
esp_err_t pcsx_memcard_start(const char *path, void *ram, size_t size);
/* Stores the card now and waits for it. ESP_OK without a card file; an
   error after a failed start. Callers do not restart or switch the game on
   failure. */
esp_err_t pcsx_memcard_commit(void);
/* A state load stopped before the restore: the card could not be stored. */
#define PCSX_MEMCARD_NOT_SAVED ESP_ERR_INVALID_STATE
/* No capture or file step while suspended (files may change on storage).
   Resume with changed set: the card file was replaced, so nothing is
   stored until a restart and commits return ESP_OK. */
void pcsx_memcard_suspend(void);
void pcsx_memcard_resume(bool changed);
/* Before a card file is replaced, deleted or renamed away on storage:
   removes its markers, the primary's last, so a cut leaves it loadable
   and no older version comes back. On failure the change must not go on.
   Any game's card. */
esp_err_t pcsx_memcard_forget(const char *path);
/* The card files may be in the middle of a change (an interrupted
   transfer): the card is not loaded, and commits fail. */
void pcsx_memcard_refuse(void);
/* Commits and stops card writes reaching the shadow. */
esp_err_t pcsx_memcard_stop(void);
/* Stops new card writes for a measured range and waits up to timeout_ms
   for a running one; false when it still runs. Forced commits still run;
   unpause, after the range's end values are taken, returns true if one
   ran during the pause. */
bool pcsx_memcard_pause(uint32_t timeout_ms);
bool pcsx_memcard_unpause(void);

/* SaveMcd() hook (SIO_MCD_SAVE_HOOK): data is the card RAM. */
void pcsx_memcard_written(const char *data, uint32_t adr, int size);

#endif
